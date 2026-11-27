#!/bin/sh
# Runs ON THE QNX TARGET, from the directory with the programs (called by target_suite.sh).
# Fault-injection campaign: the model runs in its own process (tg_model, restarted by a
# supervisor loop after every crash) while tg_inject makes it crash, stall, run slow and
# answer nonsense. Four setups:
#   default  the design: kernel timeout with the default tolerance (rounded up to the
#            1 ms tick; in the virtual machine any explicit tolerance cost about 20 us
#            per call, the whole budget, and QNX 8.0 cannot shorten the tick), and a
#            model that misses a deadline is benched (1 ms, doubling up to 16 ms)
#   nobench  as default, but the model is asked on every event, even while it stalls
#   hires    as default with a 1 us timer tolerance (tighter, but costly here)
#   pitfall  as default, but the model's channel sets _NTO_CHF_UNBLOCK
# CPU layout: 0 feed, 1 strategy + gate + model, HK (default 2) housekeeping (the
# supervisor, model start-up and the injector), plus a spare CPU where a dying model
# finishes its exit (tg_model --spill). Needs a target with 4 CPUs.
# Environment: REC (recording), BUDGET_NS (default 20000), OUT (default raw), HK.

cd "$(dirname "$0")" || exit 1
REC=${REC:-work/seed42.l2bin}
BUDGET_NS=${BUDGET_NS:-20000}
OUT=${OUT:-raw}
STOP=work/stop_model
HK=${HK:-2}

run_setup() {
    name=$1
    model_flags=$2
    strategy_flags=$3
    slay -f -Q tg_gate >/dev/null 2>&1
    slay -f -Q tg_model >/dev/null 2>&1
    rm -f "$STOP"
    ./tg_gate --priority 10 --cpu 1 >"$OUT/gate_faults_$name.txt" 2>&1 &
    gate=$!
    # Supervisor: restart the model whenever it exits, until told to stop. Exit status 1 is
    # a start-up failure (bad option, name still registered): wait a second before retrying.
    # Any other status (an injected crash exits with 3) restarts it at once.
    # The supervisor is not pinned: with CPUs 0 and 1 busy it runs on the idle housekeeping CPU.
    # shellcheck disable=SC2086
    ( while [ ! -f "$STOP" ]; do ./tg_model --priority 20 --cpu 1 --spill $model_flags >>"$OUT/model_faults_$name.txt" 2>&1 || [ $? -ne 1 ] || sleep 1; done ) &
    supervisor=$!
    sleep 1
    ./tg_feed --recording "$REC" --rate 20000 --priority 30 --cpu 0 >"$OUT/feed_faults_$name.txt" 2>&1 &
    feed=$!
    ./tg_inject --duration-ms 4500 --interval-ms 50 --crash-at-ms 2000 --priority 40 --cpu "$HK" >"$OUT/inject_$name.txt" 2>&1 &
    inject=$!
    # shellcheck disable=SC2086
    ./tg_strategy --gate qnx --model remote --budget-ns "$BUDGET_NS" --priority 30 --cpu 1 $strategy_flags \
        >"$OUT/strategy_faults_$name.txt" 2>&1
    wait "$feed"
    wait "$inject"
    touch "$STOP"
    slay -f -Q tg_model >/dev/null 2>&1
    sleep 1
    slay -f -Q tg_model >/dev/null 2>&1  # in case the supervisor restarted it just before the stop
    wait "$supervisor"
    kill "$gate"
    wait "$gate"
    rm -f "$STOP"
    echo "== $name"
    grep -E '^remote model|^gate verdicts|^late decisions' "$OUT/strategy_faults_$name.txt"
    grep -h -E 'listening|crashing' "$OUT/model_faults_$name.txt"
    cat "$OUT/inject_$name.txt"
}

run_setup default "" "--probation-us 1000"
run_setup nobench "" ""
run_setup hires "" "--probation-us 1000 --timer-tolerance-ns 1000"
run_setup pitfall "--unblock-flag" "--probation-us 1000"
