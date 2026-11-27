#!/bin/sh
# Runs ON THE QNX TARGET from /tmp/tickguard: the trading loop with NO faults injected,
# to find what a remote model call costs and which part of it.
#   A   model inline (no model process), the reference
#   B0  model in its own process, no deadline (no kernel timeout armed)
#   B1  as B0 with the deadline, default timer tolerance (rounded to the 1 ms tick)
#   B2  as B0 with the deadline, high-resolution timer (1 us tolerance)
#   E   as B2, model started with --spill (leaves CPU 1 only when it exits)
cd "$(dirname "$0")" || exit 1
REC=${REC:-work/seed42.l2bin}

run() {
    name=$1 model=$2 model_flags=$3 strategy_flags=$4
    slay -f -Q tg_gate tg_model tg_feed tg_strategy >/dev/null 2>&1
    ./tg_gate --priority 10 --cpu 1 >/dev/null 2>&1 &
    gate=$!
    if [ "$model" = remote ]; then
        # shellcheck disable=SC2086
        ./tg_model --priority 20 --cpu 1 $model_flags >/dev/null 2>&1 &
        modelpid=$!
    fi
    sleep 1
    ./tg_feed --recording "$REC" --rate 20000 --priority 30 --cpu 0 >/dev/null 2>&1 &
    feed=$!
    echo "== $name"
    # shellcheck disable=SC2086
    ./tg_strategy --gate qnx --model "$model" --priority 30 --cpu 1 $strategy_flags \
        | grep -E '^events=|^remote model|^late decisions|^intended'
    wait "$feed"
    if [ "$model" = remote ]; then kill "$modelpid"; wait "$modelpid"; fi
    kill "$gate"; wait "$gate"
}

run "A   inline model" inline "" "--budget-ns 20000"
run "B0  remote model, no deadline" remote "" "--budget-ns 0"
run "B1  remote model, deadline, default timer" remote "" "--budget-ns 20000"
run "B2  remote model, deadline, high-resolution timer" remote "" "--budget-ns 20000 --timer-tolerance-ns 1000"
run "E   as B2 with --spill" remote "--spill" "--budget-ns 20000 --timer-tolerance-ns 1000"
