#!/usr/bin/env python3
"""Train the Tickguard direction model offline and export it as a fixed-point C++ model.

Research/production split, as in a trading firm: the model is fitted in Python with
numpy (float), then quantized to integers so that live inference in C++ is fast,
allocation-free, and bit-for-bit reproducible on every OS and CPU.

Inputs are CSV files written by tg_features (features + label per depth event).
Outputs:
  * a C++ header with the integer weights (include/tickguard/model/model_weights.hpp)
  * golden vectors: test rows with the integer logits the C++ code must reproduce
  * a plain-text report with out-of-sample accuracy against simple baselines

Model: inputs -> Dense(hidden) -> ReLU -> Dense(3) -> argmax {down, flat, up}.
Quantization: the feature standardization is folded into layer 1, weights become
int16 with power-of-two scales, accumulation is in 64-bit integers, and the hidden
layer is requantized with a right shift. Python's integer emulation below is the
reference the C++ implementation is tested against.
"""

import argparse
import math
import pathlib
import sys

import numpy as np

FEATURES = [
    "imbalance_l1", "imbalance_l3", "imbalance_l5", "spread_ticks",
    "microprice_offset", "momentum_10", "momentum_50",
]
CLASSES = ["down", "flat", "up"]
INT16_TARGET = 16384  # leave headroom below 32767


def load(path):
    with open(path) as handle:
        header = handle.readline().strip().split(",")
    if header[: len(FEATURES)] != FEATURES or header[len(FEATURES)] != "label":
        sys.exit(f"{path}: unexpected columns {header}")
    data = np.loadtxt(path, delimiter=",", skiprows=1, dtype=np.int64)
    return data[:, : len(FEATURES)], data[:, len(FEATURES)]


def accuracy(predicted, actual):
    return float(np.mean(predicted == actual))


def confusion(predicted, actual):
    matrix = np.zeros((3, 3), dtype=np.int64)
    for p, a in zip(predicted, actual):
        matrix[a, p] += 1
    return matrix


def imbalance_rule(x, threshold):
    """Hand-written baseline: follow the top-3 imbalance."""
    imbalance = x[:, FEATURES.index("imbalance_l3")]
    return np.where(imbalance > threshold, 2, np.where(imbalance < -threshold, 0, 1))


def fit_imbalance_rule(x, y):
    best = max(range(0, 801, 25), key=lambda t: accuracy(imbalance_rule(x, t), y))
    return best


def train_float(x, y, hidden, seed, epochs, batch, learning_rate):
    rng = np.random.default_rng(seed)
    mean = x.mean(axis=0)
    std = x.std(axis=0)
    std[std == 0] = 1.0
    xs = (x - mean) / std
    n_in = x.shape[1]

    params = {
        "w1": rng.normal(0.0, math.sqrt(2.0 / n_in), (hidden, n_in)),
        "b1": np.zeros(hidden),
        "w2": rng.normal(0.0, math.sqrt(1.0 / hidden), (3, hidden)),
        "b2": np.zeros(3),
    }
    moment1 = {k: np.zeros_like(v) for k, v in params.items()}
    moment2 = {k: np.zeros_like(v) for k, v in params.items()}
    beta1, beta2, eps = 0.9, 0.999, 1e-8
    step = 0
    onehot = np.eye(3)[y]

    for epoch in range(epochs):
        order = rng.permutation(len(xs))
        total_loss = 0.0
        for start in range(0, len(xs), batch):
            idx = order[start:start + batch]
            xb, tb = xs[idx], onehot[idx]
            z1 = xb @ params["w1"].T + params["b1"]
            h = np.maximum(z1, 0.0)
            logits = h @ params["w2"].T + params["b2"]
            logits -= logits.max(axis=1, keepdims=True)
            probs = np.exp(logits)
            probs /= probs.sum(axis=1, keepdims=True)
            total_loss += -np.sum(tb * np.log(probs + 1e-12))

            d_logits = (probs - tb) / len(idx)
            grads = {
                "w2": d_logits.T @ h,
                "b2": d_logits.sum(axis=0),
            }
            d_h = d_logits @ params["w2"]
            d_z1 = d_h * (z1 > 0)
            grads["w1"] = d_z1.T @ xb
            grads["b1"] = d_z1.sum(axis=0)

            step += 1
            for key in params:
                moment1[key] = beta1 * moment1[key] + (1 - beta1) * grads[key]
                moment2[key] = beta2 * moment2[key] + (1 - beta2) * grads[key] ** 2
                m_hat = moment1[key] / (1 - beta1 ** step)
                v_hat = moment2[key] / (1 - beta2 ** step)
                params[key] -= learning_rate * m_hat / (np.sqrt(v_hat) + eps)
        print(f"  epoch {epoch + 1:2d}/{epochs}  mean loss {total_loss / len(xs):.4f}")

    params["mean"] = mean
    params["std"] = std
    return params


def predict_float(params, x):
    xs = (x - params["mean"]) / params["std"]
    h = np.maximum(xs @ params["w1"].T + params["b1"], 0.0)
    return np.argmax(h @ params["w2"].T + params["b2"], axis=1)


def power_of_two_scale(max_abs):
    return 2 ** int(math.floor(math.log2(INT16_TARGET / max_abs)))


def quantize(params, x_train):
    # Fold standardization into layer 1: w1 . ((x - mean) / std) + b1 = w1f . x + b1f
    w1f = params["w1"] / params["std"]
    b1f = params["b1"] - w1f @ params["mean"]
    s1 = power_of_two_scale(np.abs(w1f).max())
    w1q = np.round(w1f * s1).astype(np.int64)
    b1q = np.round(b1f * s1).astype(np.int64)

    # Requantize the hidden layer so typical activations fit in int16.
    hidden = np.maximum(x_train @ w1q.T + b1q, 0)
    peak = int(hidden.max())
    shift = max(0, math.ceil(math.log2((peak + 1) / INT16_TARGET)))
    hidden_scale = s1 / 2 ** shift

    s2 = power_of_two_scale(np.abs(params["w2"]).max())
    w2q = np.round(params["w2"] * s2).astype(np.int64)
    b2q = np.round(params["b2"] * s2 * hidden_scale).astype(np.int64)

    assert np.abs(w1q).max() <= 32767 and np.abs(w2q).max() <= 32767
    return {"w1": w1q, "b1": b1q, "shift": shift, "w2": w2q, "b2": b2q,
            "s1": s1, "s2": s2}


def logits_int(q, x):
    """Reference integer inference. The C++ implementation must match this exactly."""
    acc1 = x.astype(np.int64) @ q["w1"].T + q["b1"]
    hidden = np.maximum(acc1, 0) >> q["shift"]
    return hidden @ q["w2"].T + q["b2"]


def predict_int(q, x):
    return np.argmax(logits_int(q, x), axis=1)  # ties -> lowest index, same as C++


def c_array(name, ctype, values):
    flat = [str(int(v)) for v in np.asarray(values).ravel()]
    lines = []
    for start in range(0, len(flat), 12):
        lines.append("    " + ", ".join(flat[start:start + 12]) + ",")
    return (f"inline constexpr std::array<{ctype}, {len(flat)}> {name}{{\n" + "\n".join(lines) + "\n};\n")


def write_header(path, q, hidden, meta):
    text = f"""// Generated by tools/train/train_model.py. Do not edit by hand.
// {meta}
// Layer 1: acc = W1 . x + B1 (int64); hidden = max(acc, 0) >> HiddenShift
// Layer 2: logits = W2 . hidden + B2 (int64); class = argmax (ties -> lowest index)

#pragma once

#include <array>
#include <cstdint>

namespace tg::model::weights {{

inline constexpr int Inputs = {len(FEATURES)};
inline constexpr int Hidden = {hidden};
inline constexpr int Outputs = 3;
inline constexpr int HiddenShift = {q["shift"]};

{c_array("W1", "std::int16_t", q["w1"])}
{c_array("B1", "std::int64_t", q["b1"])}
{c_array("W2", "std::int16_t", q["w2"])}
{c_array("B2", "std::int64_t", q["b2"])}
}}  // namespace tg::model::weights
"""
    pathlib.Path(path).write_text(text)


def write_golden(path, q, x, count):
    logits = logits_int(q, x[:count])
    classes = np.argmax(logits, axis=1)
    with open(path, "w") as handle:
        handle.write(",".join(FEATURES) + ",logit_down,logit_flat,logit_up,class\n")
        for row, row_logits, cls in zip(x[:count], logits, classes):
            handle.write(",".join(str(int(v)) for v in row) + ","
                         + ",".join(str(int(v)) for v in row_logits) + f",{int(cls)}\n")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--train", required=True)
    parser.add_argument("--test", required=True, help="out-of-sample data (different seed)")
    parser.add_argument("--noise", help="data generated with --signal-strength 0 (control)")
    parser.add_argument("--hidden", type=int, default=16)
    parser.add_argument("--seed", type=int, default=0)
    parser.add_argument("--epochs", type=int, default=15)
    parser.add_argument("--batch", type=int, default=512)
    parser.add_argument("--learning-rate", type=float, default=1e-3)
    parser.add_argument("--header", required=True)
    parser.add_argument("--golden", required=True)
    parser.add_argument("--golden-rows", type=int, default=1000)
    parser.add_argument("--report", required=True)
    args = parser.parse_args()

    x_train, y_train = load(args.train)
    x_test, y_test = load(args.test)
    print(f"train: {len(y_train)} rows; test: {len(y_test)} rows")

    params = train_float(x_train, y_train, args.hidden, args.seed, args.epochs, args.batch, args.learning_rate)
    q = quantize(params, x_train)

    majority = int(np.bincount(y_train, minlength=3).argmax())
    threshold = fit_imbalance_rule(x_train, y_train)

    def evaluate(x, y):
        return {
            "majority class": accuracy(np.full(len(y), majority), y),
            f"imbalance rule (|imb3| > {threshold})": accuracy(imbalance_rule(x, threshold), y),
            "MLP float": accuracy(predict_float(params, x), y),
            "MLP fixed-point": accuracy(predict_int(q, x), y),
        }

    lines = [
        "Tickguard direction model: out-of-sample evaluation",
        f"model: {len(FEATURES)} -> {args.hidden} (ReLU) -> 3; seed {args.seed}; epochs {args.epochs}",
        f"train: {pathlib.Path(args.train).name} ({len(y_train)} rows)",
        f"test:  {pathlib.Path(args.test).name} ({len(y_test)} rows)",
        f"class balance (test): " + ", ".join(
            f"{name} {np.mean(y_test == i):.3f}" for i, name in enumerate(CLASSES)),
        "",
        "accuracy on test (different seed, never seen in training):",
    ]
    for name, value in evaluate(x_test, y_test).items():
        lines.append(f"  {name:32s} {value:.4f}")
    agreement = float(np.mean(predict_int(q, x_test) == predict_float(params, x_test)))
    lines.append(f"  fixed-point vs float agreement   {agreement:.4f}")
    lines.append("")
    lines.append("confusion matrix, fixed-point MLP on test (rows = actual, cols = predicted; down/flat/up):")
    for name, row in zip(CLASSES, confusion(predict_int(q, x_test), y_test)):
        lines.append(f"  {name:5s} " + " ".join(f"{v:8d}" for v in row))
    if args.noise:
        x_noise, y_noise = load(args.noise)
        lines.append("")
        lines.append(f"control: {pathlib.Path(args.noise).name} (no injected signal, {len(y_noise)} rows)")
        for name, value in evaluate(x_noise, y_noise).items():
            lines.append(f"  {name:32s} {value:.4f}")
    lines.append("")
    lines.append(f"quantization: layer-1 scale 2^{int(math.log2(q['s1']))}, hidden shift {q['shift']}, "
                 f"layer-2 scale 2^{int(math.log2(q['s2']))}")
    report = "\n".join(lines) + "\n"
    pathlib.Path(args.report).write_text(report)
    print(report)

    meta = (f"{len(FEATURES)}->{args.hidden}->3, seed {args.seed}, {args.epochs} epochs, "
            f"trained on {pathlib.Path(args.train).name}")
    write_header(args.header, q, args.hidden, meta)
    write_golden(args.golden, q, x_test, args.golden_rows)
    print(f"wrote {args.header}, {args.golden}, {args.report}")


if __name__ == "__main__":
    main()
