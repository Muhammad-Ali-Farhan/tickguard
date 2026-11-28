#!/usr/bin/env bash
# One command for the whole evidence set:
#   1. build the Linux reference (linux-release) and the QNX target (qnx-x86_64),
#   2. run the Linux reference checks,
#   3. copy the QNX programs into the QEMU target and run scripts/target_suite.sh,
#   4. copy the results back and build results/report/<timestamp>/report.html.
# Needs: the QNX SDP environment (QNX_HOST set, or QNX_ENV=path/to/qnxsdp-env.sh),
#        the QEMU target running and reachable over ssh.
# Environment: TG_SSH (root@localhost), TG_SSH_PORT (2222), TG_REMOTE_DIR (/tmp/tickguard),
#              REPEAT (inversion repeats, default 3), SKIP_BUILD=1 to reuse existing builds.
set -euo pipefail

repo="$(cd "$(dirname "$0")/.." && pwd)"
cd "$repo"
target="${TG_SSH:-root@localhost}"
port="${TG_SSH_PORT:-2222}"
remote="${TG_REMOTE_DIR:-/tmp/tickguard}"
out="$repo/results/report/$(date +%Y%m%d-%H%M%S)"
linux="$repo/build/linux-release"
qnx="$repo/build/qnx-x86_64"

run_ssh() { ssh -p "$port" -o BatchMode=yes -o ConnectTimeout=10 "$target" "$@"; }
step() { echo "[host] $*"; }

if [ -z "${QNX_HOST:-}" ]; then
    if [ -n "${QNX_ENV:-}" ]; then
        # shellcheck disable=SC1090
        source "$QNX_ENV"
    elif [ -f "$HOME/qnx800/qnxsdp-env.sh" ]; then
        # shellcheck disable=SC1091
        source "$HOME/qnx800/qnxsdp-env.sh"
    else
        echo "QNX SDP environment not found: source qnxsdp-env.sh or set QNX_ENV" >&2
        exit 1
    fi
fi
run_ssh true || { echo "cannot reach $target on port $port: is the QEMU target running?" >&2; exit 1; }

mkdir -p "$out/linux" "$out/qnx/raw" "$out/qnx/samples" "$out/host"
if [ "${SKIP_BUILD:-0}" != "1" ]; then
    step "building linux-release and qnx-x86_64 (logs in $out/host/)"
    for preset in linux-release qnx-x86_64; do
        if ! { cmake --preset "$preset" && cmake --build --preset "$preset"; } >"$out/host/build_$preset.log" 2>&1; then
            tail -30 "$out/host/build_$preset.log" >&2
            exit 1
        fi
    done
fi
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

step "host and build information"
{
    echo "date: $(date -Iseconds)"
    echo "commit: $(git rev-parse --short HEAD)$(git diff --quiet HEAD -- . ':!results' || echo ' (uncommitted changes)')"
    echo "host_cpu: $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2- | sed 's/^ //')"
    echo "host_kernel: $(uname -sr)"
    echo "qemu: $(pgrep -a qemu-system | head -1 | cut -d' ' -f2- || echo unknown)"
    for preset in linux-release qnx-x86_64; do
        version="$(grep -h "set(CMAKE_CXX_COMPILER_VERSION" "$repo/build/$preset"/CMakeFiles/*/CMakeCXXCompiler.cmake 2>/dev/null |
            head -1 | sed 's/.*"\(.*\)".*/\1/' || true)"
        echo "compiler_$preset: ${version:-unknown}"
    done
} >"$out/host/info.txt"

step "Linux reference: tests, recording, replay, features, logic-mode pipeline"
TG_DATA_DIR="$repo/tests/data" "$linux/tg_tests" >"$out/linux/tests.txt" 2>&1 || true
"$linux/tg_gen" --output "$work/seed42.l2bin" --seed 42 >"$out/linux/gen.txt" 2>&1
"$linux/tg_replay" "$work/seed42.l2bin" >"$out/linux/replay.txt" 2>&1 || true
"$linux/tg_features" --input "$work/seed42.l2bin" --output "$work/features.csv" --horizon 10 >"$out/linux/features.txt" 2>&1
(cd "$work" && cksum features.csv) >"$out/linux/features_cksum.txt"
"$linux/tg_feed" --recording "$work/seed42.l2bin" --rate 20000 >"$out/linux/feed_logic_inline.txt" 2>&1 &
feed=$!
"$linux/tg_strategy" --gate inline --budget-ns 0 >"$out/linux/strategy_logic_inline.txt" 2>&1 || true
wait "$feed" || true

step "copying programs to $target:$remote"
run_ssh "rm -rf $remote && mkdir -p $remote/data"
for name in tg_tests tg_gen tg_replay tg_features tg_feed tg_strategy tg_gate tg_gate_bench tg_inversion tg_model tg_inject; do
    run_ssh "cat > $remote/$name && chmod +x $remote/$name" <"$qnx/$name"
done
for script in target_suite.sh inversion_ab.sh faults.sh demo.sh; do
    run_ssh "cat > $remote/$script" <"$repo/scripts/$script"
done
run_ssh "cat > $remote/data/model_golden.csv" <"$repo/tests/data/model_golden.csv"

step "running the target suite (about 3 minutes)"
run_ssh "REPEAT=${REPEAT:-3} sh $remote/target_suite.sh"

step "copying results back"
for dir in raw samples; do
    for name in $(run_ssh "ls $remote/$dir"); do
        run_ssh "cat $remote/$dir/$name" >"$out/qnx/$dir/$name"
    done
done
# The target's /tmp is small: drop the copied samples and the work files (recordings,
# features, logs), and keep the programs and scripts for demo.sh.
run_ssh "rm -rf $remote/samples $remote/work $remote/*.log $remote/inversion_*.txt && sync"

step "building the report"
python3 "$repo/tools/report/make_report.py" "$out"
echo "report: $out/report.html"
