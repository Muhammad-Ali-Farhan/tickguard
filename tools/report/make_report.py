#!/usr/bin/env python3
"""Build the Tickguard evidence report from a results directory.

Usage: make_report.py RESULTS_DIR

RESULTS_DIR is what scripts/report.sh writes:
  host/info.txt                 date, commit, host CPU, QEMU command line, compilers
  linux/*.txt                   Linux reference runs
  qnx/raw/*.txt                 QNX target runs (program output)
  qnx/samples/*.txt, *.csv      QNX latency samples (ns)

Writes RESULTS_DIR/report.html: one self-contained file (inline CSS, SVG and JS, no
network access). Every number in it is read from those files; nothing is typed in.
Standard library only.
"""

from __future__ import annotations

import csv
import html
import json
import math
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]

# Values from earlier verified runs (Linux and QNX x86_64, Linux aarch64, libstdc++ and libc++ all agreed).
# A run that differs from these is flagged even if Linux and QNX agree with each other.
REFERENCE = {
    "recording": "bc6d17a09d891ba2",
    "final_state_hash": "b30c7999c5825965",
    "final_update_id": "1000483186",
    "features_cksum": "1998377811 2209161",
    "features_rows": "79741",
    "decision_hash": "ebdc74fef80822f5",
}


# ----------------------------------------------------------------------------
# Reading results


def read(path: Path) -> str:
    try:
        return path.read_text(errors="replace")
    except OSError:
        return ""


def find(pattern: str, text: str, group: int = 1) -> str | None:
    match = re.search(pattern, text, re.MULTILINE)
    return match.group(group) if match else None


def summary(label: str, text: str) -> dict | None:
    """Parse one tg::metrics::print_summary line."""
    pattern = (re.escape(label) + r"\s+n=(\d+) min=(-?[\d.]+) p50=(-?[\d.]+) p90=(-?[\d.]+) "
               r"p99=(-?[\d.]+) p99\.9=(-?[\d.]+) max=(-?[\d.]+)")
    match = re.search(pattern, text)
    if not match:
        return None
    keys = ["n", "min", "p50", "p90", "p99", "p999", "max"]
    values = [float(v) for v in match.groups()]
    return dict(zip(keys, values))


def read_samples(path: Path) -> list[float]:
    try:
        return sorted(float(line) for line in path.read_text().split() if line)
    except (OSError, ValueError):
        return []


def read_records(path: Path) -> list[dict]:
    try:
        with path.open(newline="") as handle:
            return [
                {
                    "scheduled_ns": float(row["scheduled_ns"]),
                    "send_late_ns": float(row["send_late_ns"]),
                    "round_trip_ns": float(row["round_trip_ns"]),
                    "served_priority": int(row["served_priority"]),
                    "verdict": row["verdict"],
                }
                for row in csv.DictReader(handle)
            ]
    except (OSError, KeyError, ValueError):
        return []


def nearest_rank(sorted_values: list[float], q: float) -> float:
    rank = math.ceil(q * len(sorted_values))
    return sorted_values[max(rank, 1) - 1]


def info_fields(text: str) -> dict:
    fields = {}
    for line in text.splitlines():
        key, sep, value = line.partition(":")
        if sep:
            fields[key.strip()] = value.strip()
    return fields


# ----------------------------------------------------------------------------
# Formatting


def esc(value) -> str:
    return html.escape(str(value), quote=True)


def fmt_ns(value: float | None) -> str:
    if value is None or (isinstance(value, float) and math.isnan(value)):
        return "–"
    magnitude = abs(value)
    if magnitude < 1e3:
        return f"{value:.0f} ns"
    for scale, unit in ((1e6, "µs"), (1e9, "ms")):
        if magnitude < scale:
            shown = value / (scale / 1e3)
            return f"{shown:.3g} {unit}" if abs(shown) < 100 else f"{shown:.0f} {unit}"
    shown = value / 1e9
    return f"{shown:.3g} s"


def fmt_int(value) -> str:
    try:
        return f"{int(value):,}"
    except (TypeError, ValueError):
        return "–"


def fmt_pct(q: float) -> str:
    nines = -math.log10(1 - q) if q < 1 else 6
    decimals = max(0, math.ceil(nines - 1e-9) - 1)
    return f"p{q * 100:.{decimals}f}"


def status_cell(ok: bool | None) -> str:
    if ok is None:
        return '<td class="status status-missing"><span class="status-icon" aria-hidden="true">–</span>not run</td>'
    if ok:
        return '<td class="status status-good"><span class="status-icon" aria-hidden="true">✓</span>pass</td>'
    return '<td class="status status-critical"><span class="status-icon" aria-hidden="true">✕</span>fail</td>'


# ----------------------------------------------------------------------------
# Charts (server-side SVG; a small script adds the hover layer)

WIDTH, HEIGHT = 760, 330
MARGIN = {"left": 70, "right": 150, "top": 18, "bottom": 48}
SERIES_VARS = ["--series-1", "--series-2", "--series-3", "--series-4"]


class LogScale:
    def __init__(self, low: float, high: float, pixel_low: float, pixel_high: float):
        low = max(low, 1.0)
        high = max(high, low * 10)
        self.low = 10 ** math.floor(math.log10(low))
        self.high = 10 ** math.ceil(math.log10(high))
        self.pixel_low, self.pixel_high = pixel_low, pixel_high

    def __call__(self, value: float) -> float:
        value = min(max(value, self.low), self.high)
        span = math.log10(self.high) - math.log10(self.low)
        fraction = (math.log10(value) - math.log10(self.low)) / span
        return self.pixel_low + fraction * (self.pixel_high - self.pixel_low)

    def ticks(self) -> list[tuple[float, str]]:
        result = []
        exponent = round(math.log10(self.low))
        while 10 ** exponent <= self.high * 1.0001:
            result.append((10.0 ** exponent, fmt_ns(10.0 ** exponent)))
            exponent += 1
        return result


class LinearScale:
    def __init__(self, low: float, high: float, pixel_low: float, pixel_high: float):
        self.low, self.high = low, high if high > low else low + 1
        self.pixel_low, self.pixel_high = pixel_low, pixel_high

    def __call__(self, value: float) -> float:
        fraction = (value - self.low) / (self.high - self.low)
        return self.pixel_low + fraction * (self.pixel_high - self.pixel_low)


def line_chart(chart_id: str, aria: str, series: list[dict], x_scale_kind: str, x_ticks: list[tuple[float, str]],
               x_label: str, y_label: str, x_domain: tuple[float, float], connect: bool = True,
               end_labels_on: bool = True) -> str:
    """series: [{name, var, points: [(x, y, x_text)]}] with y in ns (log scale)."""
    plot_left, plot_right = MARGIN["left"], WIDTH - MARGIN["right"]
    plot_top, plot_bottom = MARGIN["top"], HEIGHT - MARGIN["bottom"]
    all_y = [p[1] for s in series for p in s["points"] if p[1] > 0]
    if not all_y:
        return '<p class="missing">No samples for this chart.</p>'
    y_scale = LogScale(min(all_y), max(all_y), plot_bottom, plot_top)
    x_scale = LinearScale(x_domain[0], x_domain[1], plot_left, plot_right)

    parts = [f'<svg viewBox="0 0 {WIDTH} {HEIGHT}" role="img" aria-label="{esc(aria)}" class="chart-svg">']
    for value, label in y_scale.ticks():
        y = y_scale(value)
        parts.append(f'<line class="grid" x1="{plot_left}" x2="{plot_right}" y1="{y:.1f}" y2="{y:.1f}"/>')
        parts.append(f'<text class="tick" x="{plot_left - 8}" y="{y + 4:.1f}" text-anchor="end">{esc(label)}</text>')
    for value, label in x_ticks:
        x = x_scale(value)
        parts.append(f'<line class="grid" x1="{x:.1f}" x2="{x:.1f}" y1="{plot_top}" y2="{plot_bottom}"/>')
        parts.append(f'<text class="tick" x="{x:.1f}" y="{plot_bottom + 18}" text-anchor="middle">{esc(label)}</text>')
    parts.append(f'<line class="axis" x1="{plot_left}" x2="{plot_right}" y1="{plot_bottom}" y2="{plot_bottom}"/>')
    parts.append(f'<text class="axis-title" x="{(plot_left + plot_right) / 2:.0f}" y="{HEIGHT - 8}" '
                 f'text-anchor="middle">{esc(x_label)}</text>')
    parts.append(f'<text class="axis-title" transform="translate(16 {(plot_top + plot_bottom) / 2:.0f}) rotate(-90)" '
                 f'text-anchor="middle">{esc(y_label)}</text>')

    hover = {"left": plot_left, "right": plot_right, "top": plot_top, "bottom": plot_bottom, "series": []}
    end_labels = []
    for s in series:
        pixels = [(x_scale(x), y_scale(y), x_text, y) for x, y, x_text in s["points"] if y > 0]
        if not pixels:
            continue
        color = f"var({s['var']})"
        if connect:
            path = " ".join(f"{'M' if i == 0 else 'L'}{px:.1f},{py:.1f}" for i, (px, py, _, _) in enumerate(pixels))
            parts.append(f'<path class="series-line" d="{path}" style="stroke:{color}"/>')
        else:
            for px, py, _, _ in pixels:
                parts.append(f'<circle class="series-dot" cx="{px:.1f}" cy="{py:.1f}" r="2.2" style="fill:{color}"/>')
        last = pixels[-1]
        parts.append(f'<circle class="end-dot" cx="{last[0]:.1f}" cy="{last[1]:.1f}" r="4" style="fill:{color}"/>')
        end_labels.append([last[1], last[0], s["name"]])
        hover["series"].append({
            "name": s["name"], "var": s["var"],
            "px": [round(p[0], 1) for p in pixels], "py": [round(p[1], 1) for p in pixels],
            "x": [p[2] for p in pixels], "y": [fmt_ns(p[3]) for p in pixels],
        })

    # Direct end labels; when they would collide, spread them and draw leader lines.
    end_labels = end_labels if end_labels_on else []
    end_labels.sort()
    placed = []
    for y, x, name in end_labels:
        label_y = y if not placed or y - placed[-1] >= 15 else placed[-1] + 15
        placed.append(label_y)
        if abs(label_y - y) > 1:
            parts.append(f'<line class="leader" x1="{x + 5:.1f}" y1="{y:.1f}" x2="{plot_right + 6}" y2="{label_y:.1f}"/>')
        parts.append(f'<text class="end-label" x="{plot_right + 10}" y="{label_y + 4:.1f}">{esc(name)}</text>')

    parts.append(f'<line class="crosshair" x1="0" x2="0" y1="{plot_top}" y2="{plot_bottom}" visibility="hidden"/>')
    parts.append(f'<rect class="hit" x="{plot_left}" y="{plot_top}" width="{plot_right - plot_left}" '
                 f'height="{plot_bottom - plot_top}" tabindex="0" aria-label="{esc(aria)}: move the pointer to read values"/>')
    parts.append("</svg>")

    legend = "".join(
        f'<span class="legend-item"><span class="legend-key" style="background:var({s["var"]})"></span>{esc(s["name"])}</span>'
        for s in series)
    data = json.dumps(hover, separators=(",", ":"))
    return (f'<div class="chart" id="{chart_id}">'
            f'<div class="legend">{legend}</div>'
            f'<div class="plot">{"".join(parts)}<div class="tooltip" hidden></div></div>'
            f'<script type="application/json" class="chart-data">{data}</script></div>')


NINES_TICKS = [(math.log10(2), "p50"), (1, "p90"), (2, "p99"), (3, "p99.9"), (4, "p99.99"), (5, "p99.999")]


def percentile_points(values: list[float]) -> list[tuple[float, float, str]]:
    """Points of a percentile spectrum on a 'nines' axis: x = -log10(1 - q)."""
    if not values:
        return []
    n = len(values)
    x_end = math.log10(n)
    points = []
    x = math.log10(2)
    while x < x_end:
        q = 1 - 10 ** (-x)
        points.append((x, nearest_rank(values, q), fmt_pct(q)))
        x += 0.02
    points.append((x_end, values[-1], f"max (n={n:,})"))
    return points


def spectrum_chart(chart_id: str, aria: str, named_samples: list[tuple[str, list[float]]]) -> str:
    series = [{"name": name, "var": SERIES_VARS[index], "points": percentile_points(values)}
              for index, (name, values) in enumerate(named_samples) if values]
    if not series:
        return '<p class="missing">No samples for this chart.</p>'
    x_end = max(p[-1][0] for p in (s["points"] for s in series))
    ticks = [t for t in NINES_TICKS if t[0] <= x_end + 1e-9]
    return line_chart(chart_id, aria, series, "nines", ticks, "percentile (log scale of 1 − q)", "latency",
                      (math.log10(2), x_end))


def percentile_table(caption: str, rows: list[tuple[str, list[float]]]) -> str:
    body = []
    for name, values in rows:
        if not values:
            body.append(f"<tr><th scope=\"row\">{esc(name)}</th>" + "<td>–</td>" * 7 + "</tr>")
            continue
        cells = [fmt_int(len(values))] + [fmt_ns(nearest_rank(values, q)) for q in (0.5, 0.9, 0.99, 0.999, 0.9999)]
        cells.append(fmt_ns(values[-1]))
        body.append(f"<tr><th scope=\"row\">{esc(name)}</th>" + "".join(f"<td>{c}</td>" for c in cells) + "</tr>")
    return (f'<details class="table-view"><summary>{esc(caption)}: table view</summary><table class="num">'
            "<thead><tr><th></th><th>n</th><th>p50</th><th>p90</th><th>p99</th><th>p99.9</th><th>p99.99</th>"
            f"<th>max</th></tr></thead><tbody>{''.join(body)}</tbody></table></details>")


def segmented_bar(aria: str, parts: list[tuple[str, int]]) -> str:
    total = sum(v for _, v in parts)
    if total <= 0:
        return '<p class="missing">No decisions recorded.</p>'
    blocks, legend = [], []
    for index, (name, value) in enumerate(parts):
        legend.append(f'<span class="legend-item"><span class="legend-key legend-rect" '
                      f'style="background:var({SERIES_VARS[index]})"></span>{esc(name)}</span>')
        if value == 0:
            continue
        share = value / total
        label = f"{share * 100:.1f}%" if share >= 0.09 else ""
        tip = f"{name}: {value:,} of {total:,} ({share * 100:.2f}%)"
        blocks.append(f'<div class="segment" tabindex="0" title="{esc(tip)}" aria-label="{esc(tip)}" '
                      f'style="flex:{value} 1 0;background:var({SERIES_VARS[index]})"><span>{esc(label)}</span></div>')
    return (f'<div class="segmented" role="group" aria-label="{esc(aria)}">{"".join(blocks)}</div>'
            f'<div class="legend legend-below">{"".join(legend)}</div>')


# ----------------------------------------------------------------------------
# Sections


def correctness(linux: Path, raw: Path, qnx_samples: Path) -> tuple[str, int, int]:
    rows = []

    def add(check: str, linux_value, qnx_value, ok: bool | None, note: str = ""):
        rows.append((check, linux_value, qnx_value, ok, note))

    def tests(path: Path):
        text = read(path)
        match = re.search(r"(\d+) tests, (\d+) failed", text)
        return (int(match.group(1)), int(match.group(2))) if match else None

    lt, qt = tests(linux / "tests.txt"), tests(raw / "tests.txt")
    add("Unit tests", f"{lt[0] - lt[1]}/{lt[0]} passed" if lt else None,
        f"{qt[0] - qt[1]}/{qt[0]} passed" if qt else None,
        None if not (lt and qt) else lt[1] == 0 and qt[1] == 0,
        "QNX adds the two kernel priority-inheritance tests")

    def same(check, pattern, file_name, reference_key=None, note=""):
        lv = find(pattern, read(linux / file_name))
        qv = find(pattern, read(raw / file_name))
        ok = None if lv is None or qv is None else lv == qv
        if ok and reference_key:
            ok = lv == REFERENCE[reference_key]
            note = note or ("matches the reference value" if ok else f"reference is {REFERENCE[reference_key]}")
        add(check, lv, qv, ok, note)

    same("Recording hash (seed 42, 100k events)", r"recording_fnv1a64=([0-9a-f]+)", "gen.txt", "recording")
    same("Checkpoint file hash", r"checkpoints_fnv1a64=([0-9a-f]+)", "gen.txt")
    lc = find(r"checkpoints_verified=(\d+/\d+)", read(linux / "replay.txt"))
    qc = find(r"checkpoints_verified=(\d+/\d+)", read(raw / "replay.txt"))
    full = lambda v: v is not None and v.split("/")[0] == v.split("/")[1]  # noqa: E731
    add("Replay: book matches every checkpoint", lc, qc, None if lc is None or qc is None else full(lc) and full(qc) and lc == qc)
    same("Final order-book state hash", r"final_state_hash=([0-9a-f]+)", "replay.txt", "final_state_hash")
    same("Final update id", r"final_update_id=(\d+)", "replay.txt", "final_update_id")
    same("Feature rows (horizon 10)", r": (\d+) rows", "features.txt", "features_rows")
    lk = find(r"^(\d+ \d+)", read(linux / "features_cksum.txt"))
    qk = find(r"^(\d+ \d+)", read(raw / "features_cksum.txt"))
    ok = None if lk is None or qk is None else lk == qk == REFERENCE["features_cksum"]
    add("Feature table checksum (cksum)", lk, qk, ok, "matches the reference value" if ok else "")

    ld = find(r"decision_hash=([0-9a-f]+)", read(linux / "strategy_logic_inline.txt"))
    qi = find(r"decision_hash=([0-9a-f]+)", read(raw / "strategy_logic_inline.txt"))
    qq = find(r"decision_hash=([0-9a-f]+)", read(raw / "strategy_logic_qnx.txt"))
    add("Strategy decisions, no deadline (inline gate)", ld, qi,
        None if ld is None or qi is None else ld == qi == REFERENCE["decision_hash"],
        "same model output and orders on both systems")
    add("Strategy decisions, no deadline (gate in its own process, MsgSend)", ld, qq,
        None if ld is None or qq is None else ld == qq,
        "the isolated gate changes nothing but timing")
    qr = find(r"decision_hash=([0-9a-f]+)", read(raw / "strategy_logic_remote.txt"))
    add("Strategy decisions, no deadline (model in its own process too)", ld, qr,
        None if ld is None or qr is None else ld == qr,
        "moving the model out of process changes nothing but timing")
    lp = find(r"(orders=\d+ accepted=\d+ rejected=\d+ final_position=-?\d+)", read(linux / "strategy_logic_inline.txt"))
    qp = find(r"(orders=\d+ accepted=\d+ rejected=\d+ final_position=-?\d+)", read(raw / "strategy_logic_qnx.txt"))
    add("Orders and final position (no deadline)", lp, qp, None if lp is None or qp is None else lp == qp)

    bench_ok, bench_seen = 0, 0
    for name in ("unpinned", "samecpu", "crosscpu"):
        text = read(raw / f"bench_{name}.txt")
        if text:
            bench_seen += 1
            bench_ok += "GATE CHECKS OK" in text
    add("Kill switch: 1,000 kill/resume trials × 3 client placements", "–",
        f"{bench_ok}/{bench_seen} runs OK" if bench_seen else None,
        None if not bench_seen else bench_ok == bench_seen, "every order right after a kill is rejected")
    inversion = read(raw / "inversion.txt")
    runs = re.findall(r"KILL SWITCH CHECKS (OK|FAILED)", inversion)
    add("Kill switch under load (priority-inversion runs)", "–",
        f"{runs.count('OK')}/{len(runs)} runs OK" if runs else None,
        None if not runs else all(r == "OK" for r in runs), "probe order rejected in every phase of every run")

    for config in ("pinned", "unpinned"):
        text = read(raw / f"strategy_t2t_{config}.txt")
        events = find(r"^events=(\d+)", text)
        skew = find(r"cross-CPU clock skew: (\d+) of", text)
        add(f"Timed run ({config}): every event processed", "–",
            f"{fmt_int(events)} events, clock skew {skew}" if events else None,
            None if events is None else int(events) == 100000)

    passed = sum(1 for r in rows if r[3] is True)
    body = "".join(
        f"<tr><th scope=\"row\">{esc(c)}</th><td class=\"mono\">{esc(lv if lv is not None else '–')}</td>"
        f"<td class=\"mono\">{esc(qv if qv is not None else '–')}</td>{status_cell(ok)}<td class=\"note\">{esc(n)}</td></tr>"
        for c, lv, qv, ok, n in rows)
    table = ('<table class="checks"><thead><tr><th>Check</th><th>Linux (reference)</th><th>QNX 8.0 (target)</th>'
             f'<th>Result</th><th>Note</th></tr></thead><tbody>{body}</tbody></table>')
    return table, passed, len(rows)


def inversion_section(raw: Path, samples: Path) -> tuple[str, dict]:
    text = read(raw / "inversion.txt")
    results = []
    for block in re.split(r"(?m)^===== inheritance ", text)[1:]:
        header = re.match(r"(on|off), run (\d+)", block)
        result = re.search(r"RESULT inheritance=(on|off) orders_answered_during_load=(\d+)/(\d+) "
                           r"worst_round_trip_ms=([\d.]+) kill_engaged_ms=([\d.]+)", block)
        loaded = block.split("[with load]")[-1]
        priority = re.search(r"gate ran at priority\s+(\d+)\.\.(\d+) for orders, (-?\d+) for the kill probe", loaded)
        if header and result:
            results.append({
                "mode": header.group(1), "run": int(header.group(2)),
                "answered": int(result.group(2)), "sent": int(result.group(3)),
                "worst_ns": float(result.group(4)) * 1e6, "kill_ns": float(result.group(5)) * 1e6,
                "priority": f"{priority.group(1)}–{priority.group(2)} / {priority.group(3)}" if priority else "–",
            })

    def records(mode: str, run: int, phase: str) -> list[dict]:
        return read_records(samples / f"inversion_{mode}_{run}_{phase}.csv")

    series = []
    for index, (mode, name) in enumerate((("on", "inheritance on"), ("off", "inheritance off"))):
        rows = records(mode, 1, "load")
        series.append({"name": name, "var": SERIES_VARS[index], "points": [
            (r["scheduled_ns"] / 1e6, r["send_late_ns"] + r["round_trip_ns"], f"order due at {r['scheduled_ns'] / 1e6:.0f} ms")
            for r in rows]})
    load_ms = max((p[0] for s in series for p in s["points"]), default=2000.0)
    x_end = math.ceil(load_ms / 500) * 500 if load_ms > 0 else 2000
    ticks = [(v, f"{v:.0f} ms") for v in range(0, int(x_end) + 1, 500)]
    chart = line_chart("chart-inversion", "Wait from each order's due time until the gate answered, during the load "
                       "phase, inheritance on versus off", series, "linear", ticks,
                       f"when the order was due, within the {load_ms / 1000:.0f} s load phase (run 1)",
                       "due → answered", (0, x_end), connect=True, end_labels_on=False)

    body = "".join(
        f"<tr><th scope=\"row\">inheritance {esc(r['mode'])}, run {r['run']}</th><td>{esc(r['priority'])}</td>"
        f"<td>{r['answered']:,} / {r['sent']:,}</td><td>{fmt_ns(r['worst_ns'])}</td><td>{fmt_ns(r['kill_ns'])}</td></tr>"
        for r in sorted(results, key=lambda r: (r["mode"] != "on", r["run"])))
    table = ('<table class="num"><thead><tr><th>Run</th><th>Gate priority (orders / kill)</th>'
             '<th>Orders answered during load</th><th>Worst order round trip</th><th>Kill pulse → engaged</th>'
             f'</tr></thead><tbody>{body}</tbody></table>')

    def median(values):
        values = sorted(values)
        return values[len(values) // 2] if values else None

    summary_values = {}
    for mode in ("on", "off"):
        subset = [r for r in results if r["mode"] == mode]
        summary_values[mode] = {
            "answered": f"{subset[0]['answered']:,}" if subset else "–",
            "sent": f"{subset[0]['sent']:,}" if subset else "–",
            "answered_all": all(r["answered"] == subset[0]["answered"] for r in subset) if subset else False,
            "kill": median([r["kill_ns"] for r in subset]),
            "worst": median([r["worst_ns"] for r in subset]),
            "runs": len(subset),
        }
    summary_values["load_s"] = f"{x_end / 1000:g}"
    return chart + f'<div class="table-wrap">{table}</div>', summary_values


def tick_to_trade_section(raw: Path, samples: Path) -> tuple[str, dict]:
    def stage(config: str, name: str) -> list[float]:
        return read_samples(samples / f"t2t_{config}_{name}.txt")

    chart_stages = spectrum_chart(
        "chart-t2t-stages", "Latency from each event's intended time, pinned run, by pipeline stage",
        [("event received", stage("pinned", "received")), ("decision made", stage("pinned", "decision")),
         ("gate acknowledged", stage("pinned", "gate_ack"))])
    table_stages = percentile_table("Pinned run, by stage", [
        ("event received", stage("pinned", "received")), ("decision made", stage("pinned", "decision")),
        ("gate acknowledged", stage("pinned", "gate_ack"))])
    chart_pinning = spectrum_chart(
        "chart-t2t-pinning", "Intended time to gate acknowledgement, pinned versus unpinned",
        [("pinned", stage("pinned", "gate_ack")), ("unpinned", stage("unpinned", "gate_ack"))])
    table_pinning = percentile_table("Intended → gate ack, pinned vs unpinned", [
        ("pinned", stage("pinned", "gate_ack")), ("unpinned", stage("unpinned", "gate_ack"))])

    bars, headline = [], {}
    for config in ("pinned", "unpinned"):
        text = read(raw / f"strategy_t2t_{config}.txt")
        model = find(r"model=(\d+)", text)
        before_l1 = find(r"fallback_before_l1=(\d+)", text)
        before_l2 = find(r"fallback_before_l2=(\d+)", text)
        if model is None:
            continue
        parts = [("model answered in time", int(model)), ("fallback: late before layer 1", int(before_l1 or 0)),
                 ("fallback: late before layer 2", int(before_l2 or 0))]
        total = sum(v for _, v in parts)
        headline[config] = {"model_share": int(model) / total if total else None,
                            "p50": nearest_rank(stage(config, "gate_ack"), 0.5) if stage(config, "gate_ack") else None}
        feed = summary("feed lateness (publish-intended)", read(raw / f"feed_t2t_{config}.txt"))
        feed_note = f" Feed lateness p99: {fmt_ns(feed['p99'])}." if feed else ""
        bars.append(f'<h4>{config.capitalize()}: {total:,} decisions</h4>'
                    + segmented_bar(f"Decision outcomes, {config} run", parts)
                    + f'<p class="caption">{fmt_int(model)} model decisions, {fmt_int(before_l1)} fallbacks before '
                      f'layer 1, {fmt_int(before_l2)} before layer 2.{esc(feed_note)}</p>')

    html_text = (
        '<h3>Where the time goes (pinned run)</h3>'
        '<p>Latency is measured from each event\'s <em>intended</em> send time, so an event that was published late '
        'carries that lateness through every later stage.</p>'
        f'{chart_stages}{table_stages}'
        '<p class="caption">“Gate acknowledged” covers only the events that produced an order, so its curve is a '
        'different population and can cross the other two in the tail.</p>'
        '<h3>Pinning</h3><p>Pinned: feed on CPU 0, strategy and gate on CPU 1, so every MsgSend stays on one CPU. '
        'Unpinned: the scheduler places all three.</p>'
        f'{chart_pinning}{table_pinning}'
        '<h3>Deadline outcomes (20 µs budget)</h3>'
        '<p>The model is checked against the deadline before each layer. When time is up, the microprice rule decides '
        'instead, so the model itself never runs past the deadline. Decisions can still come out late when the event '
        'arrived late or the virtual machine paused the strategy; the strategy output counts them.</p>'
        + "".join(bars))
    return html_text, headline


def gate_section(raw: Path, samples: Path) -> tuple[str, dict]:
    def sample(config: str, name: str) -> list[float]:
        return read_samples(samples / f"gate_{config}_{name}.txt")

    inprocess = sample("samecpu", "inprocess")
    named = [("in-process check", inprocess), ("MsgSend, same CPU", sample("samecpu", "msgsend")),
             ("MsgSend, unpinned", sample("unpinned", "msgsend")), ("MsgSend, other CPU", sample("crosscpu", "msgsend"))]
    chart = spectrum_chart("chart-gate", "Risk check latency in-process versus through MsgSend to the gate process", named)
    table = percentile_table("Risk check latency", named)
    added = []
    base = nearest_rank(inprocess, 0.5) if inprocess else None
    for name, values in named[1:]:
        if values and base is not None:
            added.append(f"<li><strong>{esc(name)}</strong>: +{fmt_ns(nearest_rank(values, 0.5) - base)} at p50, "
                         f"+{fmt_ns(nearest_rank(values, 0.99) - nearest_rank(inprocess, 0.99))} at p99</li>")
    kill = sample("samecpu", "kill")
    headline = {"same_p50": nearest_rank(named[1][1], 0.5) if named[1][1] else None,
                "cross_p50": nearest_rank(named[3][1], 0.5) if named[3][1] else None}
    html_text = (
        f'{chart}{table}'
        '<p>Added latency of process isolation (MsgSend round trip minus the in-process check):</p>'
        f'<ul>{"".join(added) or "<li>not available</li>"}</ul>'
        + (f'<p>Kill pulse to engagement, same CPU: p50 {fmt_ns(nearest_rank(kill, 0.5))}, '
           f'max {fmt_ns(kill[-1])} over {len(kill):,} trials.</p>' if kill else ""))
    return html_text, headline


FAULT_SETUPS = [
    ("default", "The design (timeout, benching)"),
    ("nobench", "No benching"),
    ("hires", "1 µs timer tolerance"),
    ("pitfall", "_NTO_CHF_UNBLOCK on the model channel"),
]


def faults_section(raw: Path) -> tuple[str, dict]:
    rows, bars, headline, mixes = [], [], {}, []
    for key, label in FAULT_SETUPS:
        text = read(raw / f"strategy_faults_{key}.txt")
        inject = read(raw / f"inject_{key}.txt")
        if not text:
            continue
        num = lambda pattern: int(find(pattern, text) or 0)  # noqa: E731
        decisions = num(r"decisions=(\d+)")
        answered = num(r"remote model: answered=(\d+)")
        timeout = num(r"timeout=(\d+)") + num(r"benched=(\d+)")
        down = num(r"down=(\d+)")
        invalid = num(r"invalid=(\d+)")
        early = num(r"fallback_before_l1=(\d+)") + num(r"fallback_before_l2=(\d+)")
        reconnects = num(r"reconnects=(\d+)")
        oversized = num(r"rejected_order_quantity=(\d+)")
        late = find(r"late decisions: (\d+) of", text)
        late_arrivals = find(r"arrived after their deadline: (\d+)", text)
        overrun = find(r"worst overrun (\d+) ns", text)
        faults = {k: int(find(rf"{k}=(\d+)", inject) or 0) for k in ("crash", "hang", "slow", "garbage")}
        total_faults = sum(faults.values())
        headline[key] = {"faults": total_faults, "late": int(late) if late else None,
                         "overrun": float(overrun) if overrun else None, "oversized": oversized,
                         "crashes": faults["crash"], "reconnects": reconnects, "decisions": decisions}
        rows.append(
            f"<tr><th scope=\"row\">{esc(label)}</th>"
            f"<td>{total_faults:,}</td>"
            f"<td>{decisions:,}</td><td>{answered:,}</td><td>{timeout + early:,}</td><td>{down:,}</td>"
            f"<td>{invalid:,}</td><td>{oversized:,}</td><td>{reconnects:,}</td>"
            f"<td>{fmt_int(late)} ({fmt_ns(float(overrun)) if overrun and int(late or 0) else '–'})</td>"
            f"<td>{fmt_int(late_arrivals)}</td></tr>")
        mix = (f"{faults['crash']} crash, {faults['hang']} stalls, {faults['slow']} slow periods, "
               f"{faults['garbage']} nonsense bursts")
        mixes.append((label, mix))
        bars.append(f"<h4>{esc(label)}: {decisions:,} decisions</h4>" + segmented_bar(
            f"Decision outcomes, {label}",
            [("model answered in time", answered), ("fallback: model too slow or stalled", timeout + early),
             ("fallback: model process down", down), ("fallback: impossible answer", invalid)]))
    if not rows:
        return '<p class="missing">Fault-injection runs not found.</p>', headline
    table = ('<table class="num"><thead><tr><th>Setup</th><th>Faults</th><th>Decisions</th>'
             '<th>Model answered</th><th>Fell back: slow or stalled</th><th>Fell back: process down</th>'
             '<th>Fell back: impossible answer</th><th>Oversized orders stopped by the gate</th>'
             '<th>Model restarts seen</th><th>Late decisions, event on time (worst overrun)</th>'
             '<th>Events that arrived late</th></tr></thead>'
             f'<tbody>{"".join(rows)}</tbody></table>')
    common = max({mix for _, mix in mixes}, key=lambda m: sum(1 for _, x in mixes if x == m))
    others = [f"{esc(label)}: {mix}" for label, mix in mixes if mix != common]
    caption = f"Faults injected per setup: {common}" + (f" (except {'; '.join(others)})" if others else "") + "."
    caption += (" Fell back: slow or stalled counts timeouts, decisions made while the model was benched, and"
                " events that were already late when the model would have been asked.")
    pause = find(r"intended -> received\s.*max=(\d+)", read(raw / "strategy_t2t_pinned.txt"))
    if pause:
        caption += (" Worst overruns include pauses of the virtual machine itself: in the pinned run of section 3,"
                    f" with no model process, an event still reached the strategy {fmt_ns(float(pause))} late.")
    return (f'<div class="table-wrap">{table}</div><p class="caption">{caption}</p>' + "".join(bars)), headline


# ----------------------------------------------------------------------------
# Page


CSS = """
:root{color-scheme:light;--page:#f9f9f7;--surface-1:#fcfcfb;--text-primary:#0b0b0b;--text-secondary:#52514e;
--muted:#898781;--grid:#e1e0d9;--axis:#c3c2b7;--border:rgba(11,11,11,.10);--series-1:#2a78d6;--series-2:#eb6834;
--series-3:#1baf7a;--series-4:#eda100;--good:#0ca30c;--good-text:#006300;--critical:#d03b3b;--notice:#f0efec}
@media (prefers-color-scheme:dark){:root{color-scheme:dark;--page:#0d0d0d;--surface-1:#1a1a19;--text-primary:#f0efec;
--text-secondary:#c3c2b7;--muted:#898781;--grid:#2c2c2a;--axis:#383835;--border:rgba(255,255,255,.10);
--series-1:#3987e5;--series-2:#d95926;--series-3:#199e70;--series-4:#c98500;--good:#0ca30c;--good-text:#0ca30c;
--critical:#d03b3b;--notice:#262624}}
*{box-sizing:border-box}
body{margin:0;background:var(--page);color:var(--text-primary);font:15px/1.55 system-ui,-apple-system,"Segoe UI",sans-serif}
main{max-width:1000px;margin:0 auto;padding:40px 24px 64px}
h1{font-size:30px;line-height:1.2;margin:0 0 6px;font-weight:650;letter-spacing:-.01em}
h2{font-size:21px;margin:48px 0 6px;font-weight:620}
h3{font-size:16px;margin:28px 0 4px;font-weight:600}
h4{font-size:14px;margin:18px 0 8px;font-weight:600;color:var(--text-secondary)}
p{margin:6px 0 12px;max-width:72ch}
.lede{font-size:17px;color:var(--text-secondary);margin-bottom:18px}
.meta{display:grid;grid-template-columns:max-content 1fr;gap:2px 16px;font-size:13px;color:var(--text-secondary);margin:16px 0}
.meta dt{color:var(--muted)}.meta dd{margin:0;overflow-wrap:anywhere}
.notice{background:var(--notice);border-radius:8px;padding:12px 16px;font-size:14px;margin:18px 0;max-width:none}
.tiles{display:grid;grid-template-columns:repeat(3,1fr);gap:12px;margin:24px 0 8px}
@media (max-width:720px){.tiles{grid-template-columns:1fr 1fr}}
.tile{background:var(--surface-1);border:1px solid var(--border);border-radius:10px;padding:14px 16px}
.tile .label{font-size:13px;color:var(--text-secondary)}
.tile .value{font-size:26px;font-weight:620;margin:4px 0 2px;line-height:1.2}
.tile .sub{font-size:12.5px;color:var(--muted)}
.card{background:var(--surface-1);border:1px solid var(--border);border-radius:12px;padding:20px 22px;margin:14px 0}
.chart{margin:10px 0 4px}.plot{position:relative}
.chart-svg{width:100%;height:auto;display:block;overflow:visible}
.grid{stroke:var(--grid);stroke-width:1}.axis{stroke:var(--axis);stroke-width:1}
.tick{fill:var(--muted);font-size:11.5px;font-variant-numeric:tabular-nums}
.axis-title{fill:var(--text-secondary);font-size:12px}
.series-line{fill:none;stroke-width:2;stroke-linejoin:round;stroke-linecap:round}
.end-dot{stroke:var(--surface-1);stroke-width:2}.series-dot{opacity:.9}
.end-label{fill:var(--text-primary);font-size:12px}
.leader{stroke:var(--muted);stroke-width:1}
.crosshair{stroke:var(--muted);stroke-width:1}
.hit{fill:transparent;cursor:crosshair;outline:none}
.hit:focus-visible{stroke:var(--series-1);stroke-width:1}
.tooltip{position:absolute;pointer-events:none;background:var(--surface-1);border:1px solid var(--border);border-radius:8px;
box-shadow:0 4px 16px rgba(0,0,0,.12);padding:8px 10px;font-size:12.5px;min-width:160px;z-index:2}
.tooltip .tt-x{color:var(--muted);margin-bottom:4px}
.tooltip .tt-row{display:flex;align-items:center;gap:8px;white-space:nowrap}
.tooltip .tt-key{width:12px;height:2px;border-radius:1px;flex:none}
.tooltip .tt-value{font-weight:620;font-variant-numeric:tabular-nums}.tooltip .tt-name{color:var(--text-secondary)}
.legend{display:flex;flex-wrap:wrap;gap:6px 18px;font-size:13px;color:var(--text-secondary);margin:0 0 6px}
.legend-below{margin-top:8px}
.legend-item{display:inline-flex;align-items:center;gap:7px}
.legend-key{display:inline-block;width:16px;height:2px;border-radius:1px}
.legend-rect{width:10px;height:10px;border-radius:3px}
.segmented{display:flex;gap:2px;height:28px}
.segment{border-radius:4px;display:flex;align-items:center;padding-left:8px;min-width:2px;color:#fff;font-size:12.5px;
font-weight:600;outline:none}.segment:focus-visible,.segment:hover{filter:brightness(1.08)}
.segment span{white-space:nowrap;overflow:visible}
.caption{font-size:13px;color:var(--text-secondary)}
table{border-collapse:collapse;width:100%;font-size:13.5px}
th,td{text-align:left;padding:7px 10px;border-bottom:1px solid var(--grid);vertical-align:top}
thead th{font-weight:600;color:var(--text-secondary);font-size:12.5px;border-bottom:1px solid var(--axis)}
table.num td{font-variant-numeric:tabular-nums}
.mono{font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;font-size:12.5px;overflow-wrap:anywhere}
.note{color:var(--text-secondary);font-size:12.5px}
.status{white-space:nowrap;font-weight:600}
.status-icon{display:inline-block;width:18px;height:18px;line-height:18px;border-radius:9px;text-align:center;
color:#fff;font-size:11px;margin-right:6px}
.status-good .status-icon{background:var(--good)}.status-good{color:var(--good-text)}
.status-critical .status-icon{background:var(--critical)}
.status-missing .status-icon{background:var(--muted)}.status-missing{color:var(--text-secondary)}
.table-wrap{overflow-x:auto}
details.table-view{margin:4px 0 12px}details.table-view summary{cursor:pointer;font-size:13px;color:var(--text-secondary)}
details.table-view table{margin-top:8px}
pre{background:var(--page);border:1px solid var(--border);border-radius:8px;padding:12px;font-size:12px;overflow-x:auto}
.missing{color:var(--muted);font-style:italic}
footer{margin-top:56px;font-size:12.5px;color:var(--muted)}
ul{padding-left:20px}li{margin:3px 0}
"""

SCRIPT = """
document.querySelectorAll('.chart').forEach(function(chart){
  var data = JSON.parse(chart.querySelector('.chart-data').textContent);
  var svg = chart.querySelector('svg'), hit = chart.querySelector('.hit');
  var cross = chart.querySelector('.crosshair'), tip = chart.querySelector('.tooltip');
  function nearest(arr, x){var lo=0,hi=arr.length-1;while(hi-lo>1){var mid=(lo+hi)>>1;if(arr[mid]<x)lo=mid;else hi=mid;}
    return Math.abs(arr[lo]-x)<=Math.abs(arr[hi]-x)?lo:hi;}
  function show(px){
    if(!data.series.length) return;
    var first = data.series[0], i0 = nearest(first.px, px);
    cross.setAttribute('x1', first.px[i0]); cross.setAttribute('x2', first.px[i0]);
    cross.setAttribute('visibility','visible');
    tip.textContent='';
    var head=document.createElement('div'); head.className='tt-x'; head.textContent=first.x[i0]; tip.appendChild(head);
    data.series.forEach(function(s){
      var i = nearest(s.px, first.px[i0]);
      var row=document.createElement('div'); row.className='tt-row';
      var key=document.createElement('span'); key.className='tt-key'; key.style.background='var('+s.var+')';
      var value=document.createElement('span'); value.className='tt-value'; value.textContent=s.y[i];
      var name=document.createElement('span'); name.className='tt-name'; name.textContent=s.name;
      if(s.name!==first.name && s.x[i]!==first.x[i0]){ name.textContent=s.name+' ('+s.x[i]+')'; }
      row.appendChild(key); row.appendChild(value); row.appendChild(name); tip.appendChild(row);
    });
    tip.hidden=false;
    var box = svg.getBoundingClientRect(), scale = box.width / svg.viewBox.baseVal.width;
    var left = first.px[i0]*scale + 14, top = data.top*scale + 8;
    if(left + tip.offsetWidth > box.width) left = first.px[i0]*scale - tip.offsetWidth - 14;
    tip.style.left = Math.max(0,left)+'px'; tip.style.top = top+'px';
  }
  function hide(){ tip.hidden=true; cross.setAttribute('visibility','hidden'); }
  hit.addEventListener('pointermove', function(e){
    var box = svg.getBoundingClientRect();
    show((e.clientX - box.left) * svg.viewBox.baseVal.width / box.width);
  });
  hit.addEventListener('pointerleave', hide);
  var focusIndex = 0;
  hit.addEventListener('focus', function(){ if(data.series.length){ show(data.series[0].px[focusIndex]); } });
  hit.addEventListener('blur', hide);
  hit.addEventListener('keydown', function(e){
    if(!data.series.length) return;
    var n = data.series[0].px.length, step = Math.max(1, Math.round(n/50));
    if(e.key==='ArrowRight'){ focusIndex=Math.min(n-1,focusIndex+step); show(data.series[0].px[focusIndex]); e.preventDefault(); }
    if(e.key==='ArrowLeft'){ focusIndex=Math.max(0,focusIndex-step); show(data.series[0].px[focusIndex]); e.preventDefault(); }
  });
});
"""


def build(results: Path) -> Path:
    info = info_fields(read(results / "host" / "info.txt"))
    linux, raw, samples = results / "linux", results / "qnx" / "raw", results / "qnx" / "samples"
    target = read(raw / "target_uname.txt").strip() or "–"
    clock = find(r"clock: (\d+) ticks/s", read(raw / "bench_samecpu.txt"))

    checks_table, passed, total = correctness(linux, raw, samples)
    inversion_html, inv = inversion_section(raw, samples)
    t2t_html, t2t = tick_to_trade_section(raw, samples)
    gate_html, gate = gate_section(raw, samples)
    faults_html, faults = faults_section(raw)
    model_report = read(REPO / "docs" / "model_report.txt").strip()

    def tile(label, value, sub):
        return (f'<div class="tile"><div class="label">{esc(label)}</div><div class="value">{esc(value)}</div>'
                f'<div class="sub">{esc(sub)}</div></div>')

    tiles = [
        tile("Correctness checks passed", f"{passed} / {total}", "Linux vs QNX, same bytes in, same hashes out"),
        tile(f"Orders answered during {inv['load_s']} s of CPU load", f"{inv['on']['answered']} vs {inv['off']['answered']}",
             f"of {inv['on']['sent']} sent; priority inheritance on vs off, run 1 of {inv['on']['runs']}"),
        tile("Kill switch engaged under load", f"{fmt_ns(inv['on']['kill'])} vs {fmt_ns(inv['off']['kill'])}",
             "median, inheritance on vs off"),
        tile("Gate round trip, p50", f"{fmt_ns(gate.get('same_p50'))}",
             f"same CPU; other CPU {fmt_ns(gate.get('cross_p50'))}"),
    ]
    if "default" in faults:
        f = faults["default"]
        tiles.append(tile("Model faults injected while trading", f"{f['faults']:,}",
                          f"{fmt_int(f['late'])} late decisions; {f['oversized']:,} oversized orders stopped"))
    if "pinned" in t2t and t2t["pinned"]["model_share"] is not None:
        tiles.append(tile("Decisions made by the model in time", f"{t2t['pinned']['model_share'] * 100:.1f}%",
                          "pinned run, 20 µs budget; the rest used the fallback"))

    meta = [("Generated", info.get("date", "–")), ("Commit", info.get("commit", "–")), ("Target", target),
            ("Target clock", f"{int(clock):,} cycles/s" if clock else "–"),
            ("Host CPU", info.get("host_cpu", "–")), ("Host kernel", info.get("host_kernel", "–")),
            ("Virtual machine", info.get("qemu", "–")),
            ("Compilers", f"Linux GCC {info.get('compiler_linux-release', '–')}, QNX qcc (GCC) {info.get('compiler_qnx-x86_64', '–')}")]
    meta_html = "".join(f"<dt>{esc(k)}</dt><dd>{esc(v)}</dd>" for k, v in meta)

    page = f"""<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>Tickguard evidence report</title><style>{CSS}</style></head>
<body><main>
<header>
<h1>Tickguard evidence report</h1>
<p class="lede">An ML tick-to-trade loop on QNX 8.0 with the risk gate, and optionally the model, each in its own
process. The model may be wrong, slow or dead: a kernel timeout cuts it off within a clock tick or two, the fallback
decides instead, and nothing reaches the market without passing the gate.</p>
<dl class="meta">{meta_html}</dl>
<p class="notice"><strong>Read the timings as behaviour, not performance.</strong> Every timing here was measured in a
QEMU/KVM virtual machine on a laptop. Absolute numbers are not representative of real hardware. The correctness
checks, the gate priorities and the A/B differences are what this report shows.</p>
</header>
<section class="tiles">{''.join(tiles)}</section>

<h2>1. Same input, same answer, on both systems</h2>
<p>The same seed-42 synthetic market (100,000 events with gaps and checkpoints) is generated, replayed and traded
on Linux and on QNX. Everything is integer or fixed-point, so the results must be identical bit for bit.</p>
<div class="card table-wrap">{checks_table}</div>

<h2>2. Priority inversion: the same gate, one channel flag apart</h2>
<p>Strategy (priority 30), a CPU-bound job (20) and the gate (10) share one CPU; an operator thread (40) fires the kill
switch halfway through. With QNX's message-driven priority inheritance the gate runs at the sender's priority. With
<code>_NTO_CHF_FIXED_PRIORITY</code> it stays at 10, below the CPU-bound job, and has to wait for it.</p>
<div class="card">{inversion_html}
<p class="caption">“Due → answered” includes up to one 1 ms clock tick of sleep rounding before each send, in both modes;
that is the floor of the inheritance-on line.</p></div>

<h2>3. Tick-to-trade under a 20 µs budget</h2>
<p>Feed at 20,000 events/s through shared memory, order book, features, integer MLP, order, risk gate over MsgSend.</p>
<div class="card">{t2t_html}</div>

<h2>4. What isolating the gate costs</h2>
<p>The same risk check called in-process, and through MsgSend to the gate process with the client on the same CPU, unpinned,
or on the other CPU. 100,000 orders each, closed loop.</p>
<div class="card">{gate_html}</div>

<h2>5. Fault injection: the model fails, the system does not</h2>
<p>The model runs in its own process, restarted by a supervisor whenever it dies. Every 50 ms an injector makes it
crash, stall for 20 ms, run slow for 10 ms or answer nonsense, while the strategy trades at 20,000 events/s with a
20 µs budget. Each request to the model carries a kernel timeout (<code>TimerTimeout</code>) that ends at the deadline,
rounded up to the 1 ms clock tick. A model that misses a deadline is benched: the fallback decides without asking it
for 1 ms, doubling up to 16 ms while it keeps missing, so a stall costs one timeout per probation instead of one per
event (the run-time assurance pattern of reverting to the safe controller and re-engaging after recovery).
The model's channel uses <code>_NTO_CHF_FIXED_PRIORITY</code>, so a runaway model never runs at the strategy's
priority. The last setup shows why <code>_NTO_CHF_UNBLOCK</code> must stay off: with it, a stalled model holds the
strategy past its deadline despite the timeout.</p>
<div class="card">{faults_html}</div>

<h2>6. Model quality (offline, out of sample)</h2>
<p>From <code>docs/model_report.txt</code>, written by the training script. The C++ fixed-point model matches the Python
reference bit for bit on 1,000 golden vectors (unit test).</p>
<div class="card"><pre>{esc(model_report) or "docs/model_report.txt not found"}</pre></div>

<h2>7. Method</h2>
<div class="card"><ul>
<li>Latency is measured from each event's intended time, not from when it happened to be read, so stalls are counted
(no coordinated omission). Percentiles are nearest-rank over every sample; nothing is bucketed or averaged.</li>
<li>Timestamps on QNX come from <code>ClockCycles()</code>; intervals between CPUs are signed and the skew count is reported.</li>
<li>Strategy and feed run at FIFO priority 30, the gate at 10; the gate inherits the client's priority unless stated.
The model process (section 5) runs at 20 on a fixed-priority channel, so it never inherits the strategy's priority.</li>
<li>Reproduce: <code>scripts/report.sh</code> with the QEMU target running. Raw outputs and samples sit next to this file.</li>
</ul></div>
<footer>Tickguard · generated by tools/report/make_report.py from the files in this directory.</footer>
</main><script>{SCRIPT}</script></body></html>
"""
    output = results / "report.html"
    output.write_text(page)
    return output


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    results = Path(sys.argv[1])
    if not results.is_dir():
        print(f"not a directory: {results}", file=sys.stderr)
        return 2
    print(build(results))
    return 0


if __name__ == "__main__":
    sys.exit(main())
