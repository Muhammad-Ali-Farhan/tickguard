#!/bin/sh
# Runs ON THE QNX TARGET, from the directory scripts/report.sh copied the programs to:
#   ssh -t -p 2222 root@localhost 'sh /tmp/tickguard/demo.sh'
# A guided tour for the demo video: it pauses before each part (press Enter) and prints
# counts and hashes only, no latency numbers. Needs 4 CPUs, like faults.sh.
cd "$(dirname "$0")" || exit 1
STOP=work/demo.stop
mkdir -p work
rm -f work/demo_*.l2bin work/demo_*.l2bin.l2chk 2>/dev/null
sync  # the target's file system frees deleted space only at its next sync
REC=work/demo_$$.l2bin  # a fresh name each run, so an old file can never be in the way
GATE=""

say() { printf '\n\033[1m%s\033[0m\n' "$*"; }
next() {
    printf '\n\033[2m[press Enter]\033[0m '
    read -r _
    printf '\033[2J\033[H'
}
cleanup() {
    touch "$STOP"
    slay -f -Q tg_model tg_gate tg_feed tg_strategy tg_inject >/dev/null 2>&1
    sleep 1
    slay -f -Q tg_model >/dev/null 2>&1
}
start_gate() {
    # shellcheck disable=SC2086
    ./tg_gate --priority 10 --cpu 1 $1 >/dev/null 2>&1 &
    GATE=$!
    sleep 1
}
stop_gate() {
    kill "$GATE" 2>/dev/null
    wait "$GATE" 2>/dev/null
}

cleanup
rm -f "$STOP"
printf '\033[2J\033[H'

# 0. What runs where -------------------------------------------------------------------
say "Tickguard: an ML model that may be wrong, freeze or crash, kept safe by QNX 8.0"
cat <<'ART'

   tg_feed  --- shared-memory ring --->  tg_strategy  --- MsgSend: order ----->  tg_gate
   (CPU 0)       market data             (CPU 1)       <-- MsgReply: verdict --  risk limits, own process
                                           |    ^                                   ^
                        MsgSend + timeout  |    |  answer, checked                  | pulse: kill switch
                                           v    |                                operator
                                         tg_model  <--- pulses: crash, freeze, slow, garbage --- tg_inject
                                         untrusted, own process, restarted when it dies

   If the model is late, frozen, dead or wrong, a one-line rule decides instead.
   Every order passes the gate, whatever the model said.
ART
next

# 1. The target --------------------------------------------------------------------
say "1. This is QNX 8.0, running in QEMU"
uname -a
say "The unit tests, run on QNX:"
TG_DATA_DIR="$PWD/data" ./tg_tests | tail -3
next

# 2. Same answer on Linux and QNX ----------------------------------------------------
say "2. Same input, same answer on Linux and QNX"
echo "Expected, from the Linux reference build:"
echo "  recording_fnv1a64=bc6d17a09d891ba2  final_state_hash=b30c7999c5825965  decision_hash=ebdc74fef80822f5"
echo
echo "On QNX:"
if ! ./tg_gen --output "$REC" --seed 42 >work/demo_gen.txt 2>&1; then
    cat work/demo_gen.txt
    df -k "$PWD"
    echo "Could not write the recording; stopping here."
    cleanup
    exit 1
fi
grep -o 'recording_fnv1a64=[0-9a-f]*' work/demo_gen.txt | sed 's/^/  /'
./tg_replay "$REC" | grep -E 'final_state_hash|REPLAY' | sed 's/^/  /'
start_gate ""
./tg_model >/dev/null 2>&1 &
model=$!
sleep 1
./tg_feed --recording "$REC" --rate 20000 >/dev/null 2>&1 &
feed=$!
./tg_strategy --gate qnx --model remote --budget-ns 0 | grep -o 'decision_hash=[0-9a-f]*' |
    sed 's/^/  /; s/$/   (gate and model each in their own process)/'
wait "$feed"
kill "$model" 2>/dev/null
wait "$model" 2>/dev/null
stop_gate
next

# 3. The model fails, trading goes on ----------------------------------------------------
say "3. The model runs in its own process. Now we break it, while the loop trades."
echo "CPU 0: feed   CPU 1: strategy, gate and model   CPU 2: supervisor and fault injector"
echo
rm -f "$STOP"
start_gate ""
( while [ ! -f "$STOP" ]; do
      ./tg_model --priority 20 --cpu 1 --spill || [ $? -ne 1 ] || sleep 1
  done ) &
sleep 1
./tg_feed --recording "$REC" --rate 5000 --priority 30 --cpu 0 >/dev/null 2>&1 &
./tg_inject --duration-ms 17000 --interval-ms 1500 --crash-at-ms 7000 --start-delay-ms 1000 \
    --priority 40 --cpu 2 --verbose | grep -v 'fault parameters' &
inject=$!
./tg_strategy --gate qnx --model remote --budget-ns 20000 --probation-us 1000 --priority 30 --cpu 1 \
    --progress-ms 2000 | grep -E '^\[|^remote model:|^gate verdicts'
wait "$inject"
touch "$STOP"
slay -f -Q tg_model >/dev/null 2>&1
sleep 1
slay -f -Q tg_model >/dev/null 2>&1
stop_gate
next

# 4. Priority inversion, caused and fixed by one flag ----------------------------------------
say "4. Priority inversion: the same gate, with and without priority inheritance"
echo "Strategy at priority 30, a CPU-hungry job at 20, the risk gate at 10, all on CPU 1."
start_gate "--report-priority"
./tg_inversion --cpu 1 | grep -E 'gate channel|^\[|orders |gate ran at|KILL SWITCH'
stop_gate
next
say "4b. Same experiment, gate channel created with _NTO_CHF_FIXED_PRIORITY"
start_gate "--report-priority --fixed-priority"
./tg_inversion --cpu 1 | grep -E 'gate channel|^\[|orders |gate ran at|KILL SWITCH'
stop_gate

cleanup
say "Everything here, and the full evidence report: scripts/report.sh"
