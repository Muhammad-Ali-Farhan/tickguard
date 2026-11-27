#!/bin/sh
# Runs ON THE QNX TARGET, from the directory that holds tg_gate and tg_inversion.
# Priority-inversion A/B: the same experiment against a gate with priority
# inheritance ON (default channel) and OFF (_NTO_CHF_FIXED_PRIORITY), REPEAT times each.
# Environment: CPU (default 1), REPEAT (default 3), EXTRA (extra tg_inversion options),
#              SAMPLES (directory for per-order CSV files; none if unset).

cd "$(dirname "$0")" || exit 1
CPU=${CPU:-1}
REPEAT=${REPEAT:-3}
EXTRA=${EXTRA:-}
SAMPLES=${SAMPLES:-}
status=0

slay -f -Q tg_gate >/dev/null 2>&1   # a gate left over from an earlier run would hold the name
sleep 1

run_once() {
    mode=$1
    flag=$2
    run=$3
    # shellcheck disable=SC2086
    ./tg_gate --priority 10 --cpu "$CPU" --report-priority $flag >"gate_${mode}_${run}.log" 2>&1 &
    gate=$!
    sleep 1
    samples=""
    [ -n "$SAMPLES" ] && samples="--samples $SAMPLES/inversion_${mode}_${run}"
    # shellcheck disable=SC2086
    ./tg_inversion --cpu "$CPU" $EXTRA $samples >"inversion_${mode}_${run}.txt" 2>&1
    rc=$?
    kill "$gate"
    wait "$gate"
    echo "===== inheritance $mode, run $run (exit $rc) ====="
    cat "inversion_${mode}_${run}.txt"
    echo "----- gate log -----"
    cat "gate_${mode}_${run}.log"
    [ "$rc" -eq 0 ] || status=1
}

run=1
while [ "$run" -le "$REPEAT" ]; do
    run_once on "" "$run"
    run_once off "--fixed-priority" "$run"
    run=$((run + 1))
done

echo "===== summary ====="
grep -h '^RESULT' inversion_on_*.txt inversion_off_*.txt
exit $status
