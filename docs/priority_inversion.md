# Priority-inversion experiment

## Question

The risk gate is a separate, low-priority process. The strategy that sends it
orders is high priority. If a medium-priority job is running on the same CPU,
does a high-priority order wait for the medium-priority job?

## Setup

All four actors are pinned to the same CPU (default CPU 1):

| Actor    | Process        | Priority (FIFO) | Role                                            |
|----------|----------------|-----------------|-------------------------------------------------|
| operator | `tg_inversion` | 40              | sends the kill-switch pulse halfway through each phase |
| client   | `tg_inversion` | 30              | the strategy: one order every 1 ms              |
| load     | `tg_inversion` | 20              | CPU-bound job (stands in for logging, compression, ...) |
| gate     | `tg_gate`      | 10              | risk checks and the kill switch                 |

Each run has two phases: 1 s with no load, then 2 s with the load thread
spinning for the whole phase.

The gate is run twice, and only one channel flag differs between the runs:

- **A, inheritance on:** the gate's channel uses the default flags. QNX runs a
  receiving thread at the priority of the message or pulse it received.
- **B, inheritance off:** the channel is created with `_NTO_CHF_FIXED_PRIORITY`,
  so the gate stays at priority 10.

The gate creates its channel itself with `ChannelCreate()` and registers the
name with `dispatch_create_channel()` and `name_attach()`. That way both modes
use the same three flags `name_attach()` would set
(`_NTO_CHF_DISCONNECT | _NTO_CHF_COID_DISCONNECT | _NTO_CHF_UNBLOCK`), and B
adds only `_NTO_CHF_FIXED_PRIORITY`.

## What is recorded

- **Gate priority:** the priority the gate thread actually ran at
  (`sched_curpriority`), reported in every reply. This is a direct check of the
  mechanism, not an inference from the timings.
- **Order round trip:** `MsgSend()` until the reply, for every order.
- **Orders answered inside the load phase.**
- **Send lateness:** how late each order left compared with its 1 ms schedule.
  Orders that fall due during a stall are still sent, just late, so the stall
  shows up in the numbers instead of being skipped.
- **Kill latency:** from the kill pulse being sent until the gate engaged the
  switch, plus whether the operator's probe order was rejected.

## Expected behaviour (to be confirmed by the runs)

- **A:** the gate runs at 30 for orders and 40 for the kill pulse, preempts the
  load thread, and the load phase looks like the no-load phase.
- **B:** the gate stays at 10, below the load. The first order of the load phase
  waits until the load thread stops, about 2 s. The kill pulse waits about 1 s.
  This is a textbook priority inversion: the strategy is blocked by a job it has
  nothing to do with.

The unit tests `qnx_receiver_inherits_the_sender_priority` and
`qnx_fixed_priority_channel_keeps_the_receiver_priority` check the same
mechanism without any timing, on every test run on QNX.

## Caveats

- Everything is pinned to one CPU on purpose. With a free CPU the gate would
  just migrate there, and no inversion would show. Real low-latency systems pin
  their threads to cores, so this is the case that matters.
- The load thread runs flat out for the whole phase, which is the worst case.
  `--load-busy-us` and `--load-idle-us` switch it to bursts.
- Sleeps are rounded up to the system clock period, so send lateness has a
  floor of up to one clock tick in both modes.
- In a virtual machine (QEMU) the absolute numbers are not representative. The
  A/B difference and the measured gate priorities are what the experiment shows.

## Running it

On the host (WSL), after building the `qnx-x86_64` preset and starting the VM:

```
scripts/qemu_inversion.sh
```

The script copies `tg_gate`, `tg_inversion` and `scripts/inversion_ab.sh` to the
target, runs both modes `REPEAT` times (default 3), and saves the output under
`results/inversion/<timestamp>/output.txt`.
