#!/bin/sh
# Runs ON THE QNX TARGET, from the directory scripts/report.sh copied the programs to.
# Writes raw program output to raw/ and latency samples to samples/; the host then
# copies both back and builds the HTML report from them.

cd "$(dirname "$0")" || exit 1
rm -rf raw samples work
mkdir -p raw samples work
REC=work/seed42.l2bin

stop_gate() {
    slay -f -Q tg_gate >/dev/null 2>&1
    sleep 1
}

# feed + strategy as one pipeline run: run_pipeline NAME FEED_OPTIONS STRATEGY_OPTIONS
run_pipeline() {
    # shellcheck disable=SC2086
    ./tg_feed --recording "$REC" --rate 20000 $2 >"raw/feed_$1.txt" 2>&1 &
    feed=$!
    # shellcheck disable=SC2086
    ./tg_strategy $3 >"raw/strategy_$1.txt" 2>&1
    wait "$feed"
}

step() { echo "[target] $*"; }

uname -a >raw/target_uname.txt 2>&1
stop_gate

step "unit tests"
TG_DATA_DIR="$PWD/data" ./tg_tests >raw/tests.txt 2>&1

step "recording, replay and features (seed 42)"
./tg_gen --output "$REC" --seed 42 >raw/gen.txt 2>&1
./tg_replay "$REC" >raw/replay.txt 2>&1
./tg_features --input "$REC" --output work/features.csv --horizon 10 >raw/features.txt 2>&1
cksum work/features.csv >raw/features_cksum.txt 2>&1

step "logic mode (no deadline): inline gate, tg_gate over MsgSend, then the model in its own process too"
run_pipeline logic_inline "" "--gate inline --budget-ns 0"
./tg_gate >raw/gate_logic.txt 2>&1 &
sleep 1
run_pipeline logic_qnx "" "--gate qnx --budget-ns 0"
./tg_model >raw/model_logic.txt 2>&1 &
sleep 1
run_pipeline logic_remote "" "--gate qnx --model remote --budget-ns 0"
slay -f -Q tg_model >/dev/null 2>&1
stop_gate

step "timed tick-to-trade, 20 us budget: unpinned, then pinned"
./tg_gate --priority 10 >raw/gate_t2t_unpinned.txt 2>&1 &
sleep 1
run_pipeline t2t_unpinned "--priority 30" "--gate qnx --budget-ns 20000 --priority 30 --samples samples/t2t_unpinned"
stop_gate
./tg_gate --priority 10 --cpu 1 >raw/gate_t2t_pinned.txt 2>&1 &
sleep 1
run_pipeline t2t_pinned "--priority 30 --cpu 0" \
    "--gate qnx --budget-ns 20000 --priority 30 --cpu 1 --samples samples/t2t_pinned"
stop_gate

step "gate cost: in-process vs MsgSend (client unpinned, same CPU, other CPU)"
./tg_gate --priority 10 --cpu 1 >raw/gate_bench.txt 2>&1 &
sleep 1
./tg_gate_bench --priority 30 --samples samples/gate_unpinned >raw/bench_unpinned.txt 2>&1
./tg_gate_bench --priority 30 --cpu 1 --samples samples/gate_samecpu >raw/bench_samecpu.txt 2>&1
./tg_gate_bench --priority 30 --cpu 0 --samples samples/gate_crosscpu >raw/bench_crosscpu.txt 2>&1
stop_gate

step "priority-inversion A/B"
SAMPLES=samples sh ./inversion_ab.sh >raw/inversion.txt 2>&1

step "fault injection: model crashes, stalls, runs slow and answers nonsense"
REC="$REC" sh ./faults.sh >raw/faults.txt 2>&1

step "done"
