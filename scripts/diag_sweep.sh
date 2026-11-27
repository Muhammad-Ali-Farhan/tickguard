#!/bin/sh
# Runs ON THE QNX TARGET from /tmp/tickguard: no faults, remote model (exits off-core),
# event rate x decision budget x timer mode. Which settings can the loop sustain here?
cd "$(dirname "$0")" || exit 1
REC=${REC:-work/seed42.l2bin}

run() {
    name=$1 rate=$2 budget=$3 tolerance=$4
    slay -f -Q tg_gate tg_model tg_feed tg_strategy >/dev/null 2>&1
    ./tg_gate --priority 10 --cpu 1 >/dev/null 2>&1 &
    gate=$!
    ./tg_model --priority 20 --cpu 1 --spill >/dev/null 2>&1 &
    modelpid=$!
    sleep 1
    ./tg_feed --recording "$REC" --rate "$rate" --priority 30 --cpu 0 >/dev/null 2>&1 &
    feed=$!
    flags="--budget-ns $budget"
    [ "$tolerance" -gt 0 ] && flags="$flags --timer-tolerance-ns $tolerance"
    echo "== $name: $rate events/s, budget $budget ns, timer tolerance $tolerance ns (0 = default)"
    # shellcheck disable=SC2086
    ./tg_strategy --gate qnx --model remote --priority 30 --cpu 1 $flags \
        | grep -E '^remote model|^late decisions|^intended -> (received|decision)'
    wait "$feed"
    kill "$modelpid"; wait "$modelpid"
    kill "$gate"; wait "$gate"
}

run S1 10000 20000 1000
run S2 10000 50000 1000
run S3 5000 20000 1000
run S4 10000 20000 0
run S5 20000 20000 0
