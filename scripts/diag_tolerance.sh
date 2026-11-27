#!/bin/sh
# Runs ON THE QNX TARGET from /tmp/tickguard: the model call's kernel timeout with
# different timer tolerances (QNX 8.0 cannot change the clock period; a timer's own
# tolerance is the way to a finer timeout). For each: one run without faults (what the
# timeout costs) and one with stalls, slow periods and nonsense answers (how far past
# its deadline a stalled model can push a decision).
cd "$(dirname "$0")" || exit 1
REC=${REC:-work/seed42.l2bin}

run() {
    name=$1 faults=$2 tolerance=$3
    slay -f -Q tg_gate tg_model tg_feed tg_strategy tg_inject >/dev/null 2>&1
    ./tg_gate --priority 10 --cpu 1 >/dev/null 2>&1 &
    gate=$!
    ./tg_model --priority 20 --cpu 1 --spill >/dev/null 2>&1 &
    modelpid=$!
    sleep 1
    ./tg_feed --recording "$REC" --rate 20000 --priority 30 --cpu 0 >/dev/null 2>&1 &
    feed=$!
    if [ "$faults" = yes ]; then
        ./tg_inject --duration-ms 3000 --interval-ms 100 --priority 40 --cpu 2 >work/tol_inject.txt 2>&1 &
        inject=$!
    fi
    flags=""
    [ "$tolerance" -gt 0 ] && flags="--timer-tolerance-ns $tolerance"
    echo "  -- $name"
    # shellcheck disable=SC2086
    ./tg_strategy --gate qnx --model remote --budget-ns 20000 --priority 30 --cpu 1 $flags \
        | grep -E '^remote model|^late decisions|^intended -> decision' | sed 's/^/     /'
    wait "$feed"
    if [ "$faults" = yes ]; then wait "$inject"; fi
    kill "$modelpid"; wait "$modelpid"
    kill "$gate"; wait "$gate"
}

for tolerance in 500000 100000 25000 5000; do
    echo "== timer tolerance $tolerance ns"
    run "no faults" no "$tolerance"
    run "faults" yes "$tolerance"
done
