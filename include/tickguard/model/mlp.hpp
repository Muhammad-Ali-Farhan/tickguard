// Fixed-point MLP inference: integer-only, allocation-free, deterministic.
// Bit-exact with the reference integer emulation in tools/train/train_model.py.
// The two layers are separate calls so a caller can check a deadline between
// them and abandon the inference (anytime-style) if the budget is exhausted.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "tickguard/model/features.hpp"
#include "tickguard/model/model_weights.hpp"

namespace tg::model {

static_assert(weights::Inputs == static_cast<int>(FeatureCount),
              "model_weights.hpp was trained on a different feature set; retrain");

struct Logits {
    std::array<std::int64_t, weights::Outputs> values{};

    [[nodiscard]] Label argmax() const noexcept {
        std::size_t best = 0;
        for (std::size_t index = 1; index < values.size(); ++index) {
            if (values[index] > values[best]) {  // strict: ties keep the lowest index
                best = index;
            }
        }
        return static_cast<Label>(best);
    }
};

class Mlp {
public:
    using Hidden = std::array<std::int64_t, weights::Hidden>;

    // Layer 1: hidden = max(W1 . x + B1, 0) >> HiddenShift
    static void layer1(const FeatureVector& x, Hidden& hidden) noexcept {
        for (int unit = 0; unit < weights::Hidden; ++unit) {
            std::int64_t acc = weights::B1[static_cast<std::size_t>(unit)];
            const auto row = static_cast<std::size_t>(unit) * weights::Inputs;
            for (int input = 0; input < weights::Inputs; ++input) {
                acc += static_cast<std::int64_t>(weights::W1[row + static_cast<std::size_t>(input)]) *
                       x[static_cast<std::size_t>(input)];
            }
            // acc >= 0 after the ReLU, so the shift is an exact floor division.
            hidden[static_cast<std::size_t>(unit)] = acc > 0 ? (acc >> weights::HiddenShift) : 0;
        }
    }

    // Layer 2: logits = W2 . hidden + B2
    static void layer2(const Hidden& hidden, Logits& logits) noexcept {
        for (int output = 0; output < weights::Outputs; ++output) {
            std::int64_t acc = weights::B2[static_cast<std::size_t>(output)];
            const auto row = static_cast<std::size_t>(output) * weights::Hidden;
            for (int unit = 0; unit < weights::Hidden; ++unit) {
                acc += static_cast<std::int64_t>(weights::W2[row + static_cast<std::size_t>(unit)]) *
                       hidden[static_cast<std::size_t>(unit)];
            }
            logits.values[static_cast<std::size_t>(output)] = acc;
        }
    }

    static Logits infer(const FeatureVector& x) noexcept {
        Hidden hidden;
        Logits logits;
        layer1(x, hidden);
        layer2(hidden, logits);
        return logits;
    }
};

}  // namespace tg::model
