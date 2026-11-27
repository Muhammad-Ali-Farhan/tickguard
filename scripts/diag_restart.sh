#!/bin/sh
# Runs ON THE QNX TARGET from /tmp/tickguard: can the model be restarted and reconnected to?
# Part 1 without trading load, part 2 with the feed and strategy running.
cd "$(dirname "$0")" || exit 1
STOP=work/stop_model
supervise() {
    rm -f "$STOP"
    ( while [ ! -f "$STOP" ]; do ./tg_model --priority 20 --cpu 1 --spill >>work/diag_model.txt 2>&1 || [ $? -ne 1 ] || sleep 1; done ) &
    sup=$!
    sleep 1
}
unsupervise() {
    touch "$STOP"; slay -f -Q tg_model >/dev/null 2>&1; sleep 1; slay -f -Q tg_model >/dev/null 2>&1
    wait "$sup"; rm -f "$STOP"
}
slay -f -Q tg_gate >/dev/null 2>&1; slay -f -Q tg_model >/dev/null 2>&1
rm -f work/diag_model.txt
echo "== part 1: no load (faults every 300 ms, one crash at 0.9 s)"
supervise
./tg_inject --duration-ms 1800 --interval-ms 300 --crash-at-ms 900 --start-delay-ms 0 --cpu 2
unsupervise
cat work/diag_model.txt; rm -f work/diag_model.txt
echo "== part 2: with the feed and strategy running"
./tg_gate --priority 10 --cpu 1 >/dev/null 2>&1 &
gate=$!
supervise
./tg_feed --recording work/seed42.l2bin --rate 20000 --priority 30 --cpu 0 >/dev/null 2>&1 &
feed=$!
./tg_inject --duration-ms 3000 --interval-ms 100 --crash-at-ms 1500 --priority 40 --cpu 2 &
inject=$!
./tg_strategy --gate qnx --model remote --budget-ns 20000 --priority 30 --cpu 1 --timer-tolerance-ns 1000 | grep -E '^remote model|late decisions|gate verdicts'
wait "$feed"; wait "$inject"
unsupervise
kill "$gate"; wait "$gate"
cat work/diag_model.txt
