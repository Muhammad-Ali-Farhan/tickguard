# Tickguard

**Run-time assurance for machine learning on QNX 8.0: a model that may be wrong, stall or crash can never make the loop unsafe, and a kernel timeout cuts it off within a clock tick or two. Demonstrated on a tick-to-trade loop.**

Neural networks are moving into real-time control loops: perception in cars, planning
in robots, decisions in medical devices. They are hard to verify and their run time is
hard to bound. The established answer is run-time assurance, also called the Simplex
architecture: an untrusted, high-performance component is wrapped by a simple,
trusted one that checks every output and can always take over.

That wrapper is only as good as the operating system underneath it. If the monitor
can be starved of CPU, delayed behind other work, or crashed along with the model, the
guarantee is gone. Tickguard builds the pattern on QNX 8.0 and measures exactly that:

- **A deadline guard.** Every event has a deadline. In the strategy, the model is checked
  against it before each layer; in its own process, every request to it carries a kernel
  timeout. If time runs out, a simple rule decides instead.
- **A model that is allowed to fail.** The model can run in its own process, and one
  experiment makes it crash, stall, run slow and answer nonsense while trading goes on.
  A model that misses a deadline is benched until it answers in time again.
- **A safety monitor in its own process.** Every output passes through a gate reached by
  QNX message passing. An operator's kill switch is a QNX pulse that outranks everything else.
- **Proof that the monitor can't be starved.** The headline experiment runs the same gate
  twice, differing by one channel flag. With QNX's priority inheritance the gate keeps
  serving under CPU load. Without it, a medium-priority job blocks the gate completely:
  a textbook priority inversion.

### Why a trading loop

The demo domain is a market-data replay, because it has everything the pattern needs
and can be checked exactly:

- hard per-event deadlines
- a natural safety monitor (risk limits and a kill switch)
- input that replays deterministically, so every run can be verified bit for bit

The mapping to other real-time systems is direct:

| In Tickguard | In a robot or vehicle |
|---|---|
| market-data feed | sensor stream |
| int16 neural network under a deadline | perception or planning network |
| fallback rule (microprice sign) | baseline controller |
| risk gate in its own process | safety monitor, envelope check |
| kill-switch pulse | emergency stop |

## Architecture

```mermaid
flowchart LR
    F["tg_feed<br/>fixed-rate replay"] -->|"POSIX shared memory<br/>lock-free SPSC ring"| S
    subgraph S["tg_strategy (FIFO priority)"]
        direction TB
        B["order book"] --> X["7 integer features"] --> M["int16 MLP<br/>deadline checked before each layer"]
        M -->|late| R["fallback: microprice rule"]
    end
    S -->|"MsgSend: order"| G["tg_gate<br/>risk checks, own process"]
    G -->|"MsgReply: verdict"| S
    K["operator / tg_kill"] -->|"pulse: kill / resume"| G
    S -.->|"MsgSend + TimerTimeout<br/>(model in its own process)"| D["tg_model<br/>untrusted, restarted on exit"]
    I["tg_inject"] -.->|"pulses: crash, stall,<br/>slow, nonsense"| D
```

| Component | What it does |
|---|---|
| `tg_feed` | Publishes each event at its *intended* time (start + i × period) into a shared-memory ring. Latency is measured from that intended time, so a stall anywhere is counted instead of silently delaying everything after it (no coordinated omission). |
| `tg_strategy` | Decodes events in place, updates a flat order book, computes features, runs the fixed-point MLP under a per-event deadline, and sends orders to the gate. |
| `tg_gate` | Per-order, position, notional and rate limits plus a kill switch. It answers `MsgSend` requests with `MsgReply` and takes kill and resume as pulses. |
| `tg_inversion` | The priority-inversion A/B experiment. |
| `tg_model`, `tg_inject` | The model in its own process, and the injector that makes it fail. |
| `tg_gate_bench` | Measures the cost of putting the gate in its own process, and checks the kill switch over 1,000 trials. |
| `tg_gen`, `tg_replay`, `tg_features` | Synthetic market generator, replay verifier and feature exporter. |

## QNX features used

- **Native message passing:** `MsgSend` / `MsgReceive` / `MsgReply` / `MsgError` for orders.
  The gate is found by name with `name_attach` / `name_open`.
- **Pulses** (`MsgSendPulse`) for the kill switch and resume. A pulse carries the
  sender's priority, so the operator's kill outranks the strategy's orders in the
  gate's queue.
- **Message-driven priority inheritance.** The gate runs at priority 10 and inherits
  the priority of whoever it is serving. `ChannelCreate` with and without
  `_NTO_CHF_FIXED_PRIORITY`, registered through `dispatch_create_channel` + `name_attach`,
  gives an A/B that differs by exactly one flag. The gate reports the priority it
  actually ran at (`sched_curpriority`) in every reply.
- **`ClockCycles()`** with `SYSPAGE_ENTRY(qtime)->cycles_per_sec` for timestamps that are
  comparable across processes.
- **Kernel timeouts** (`TimerTimeout` with `_NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY`) on every
  call to the model process. The model's channel uses `_NTO_CHF_FIXED_PRIORITY`, because the
  untrusted model must not inherit the strategy's priority, and leaves `_NTO_CHF_UNBLOCK` off:
  with it on, a stalled model holds the caller past its timeout (one experiment shows this).
- **`ThreadCtl(_NTO_TCTL_RUNMASK)`** for CPU pinning, `SCHED_FIFO` priorities, and
  `mlockall`. A model process widens its runmask before it exits, so its teardown is not
  starved on the busy trading CPU.
- **POSIX shared memory** (`shm_open` + `mmap`) with a lock-free single-producer ring
  between feed and strategy.

## What is verified

Everything on the decision path is integer or fixed-point: prices, features, the
model and the random generator. The same input therefore gives bit-identical
output on Linux and QNX, with libstdc++ or libc++, and on Linux aarch64 as well as x86_64:

| Check (seed-42 market, 100,000 events) | Linux | QNX 8.0 x86_64 |
|---|---|---|
| Recording hash (FNV-1a) | `bc6d17a09d891ba2` | `bc6d17a09d891ba2` |
| Replay: book matches all 100 checkpoints, final state hash | `b30c7999c5825965` | `b30c7999c5825965` |
| Feature table checksum (79,741 rows) | `1998377811 2209161` | `1998377811 2209161` |
| Strategy decisions with no deadline: inline gate; gate over `MsgSend`; gate and model each in their own process | `ebdc74fef80822f5` | `ebdc74fef80822f5` (all three) |

Other checks:
- The C++ model matches the Python integer reference bit for bit on 1,000 golden
  vectors.
- The unit tests (39 on QNX) include two that check priority inheritance directly,
  with no timing involved. A receiver on a default channel runs at the sender's
  priority (30). On a `_NTO_CHF_FIXED_PRIORITY` channel it keeps its own (10).

## Experiments

Each experiment runs on the QNX target. `scripts/report.sh` runs all of them and
builds one self-contained HTML report with the charts and raw data.

1. **Priority inversion, A/B.**
   - Setup: the strategy (priority 30), a CPU-bound job (20) and the gate (10) share
     one CPU. An operator thread (40) fires the kill switch halfway through a 2 s
     load phase.
   - With inheritance, the gate ran at 30 for orders and 40 for the kill pulse, and
     the load made no difference.
   - With `_NTO_CHF_FIXED_PRIORITY`, the gate stayed at 10. It did not run again
     until the CPU-bound job stopped: no order sent during the load was answered
     before the load ended, and the kill switch waited too. The same result held
     in every repeat. Details: [docs/priority_inversion.md](docs/priority_inversion.md).
2. **Tick-to-trade under a 20 µs budget.**
   - Feed at 20,000 events/s; latency from each event's intended time to the event
     being received, the decision, and the gate's acknowledgement.
   - Pinned (feed on CPU 0, strategy and gate on CPU 1) vs unpinned.
   - Also counts how often the model met the deadline and how often the fallback
     was used, and at which layer.
3. **Fault injection: the model fails, the system does not.**
   - The model runs in its own process (`tg_model`), restarted by a supervisor whenever it dies.
   - `tg_inject` makes it crash, stall, run slow or answer nonsense every 50 ms while the strategy trades.
   - Every request carries a kernel timeout (`TimerTimeout`) that ends at the event's deadline,
     rounded up to the 1 ms clock tick. Impossible answers are caught by the strategy; oversized
     orders the model asks for are stopped by the gate.
   - A model that misses a deadline is benched: the fallback decides without asking it for 1 ms,
     doubling up to 16 ms while it keeps missing, and an answer in time restores it. A stall then
     costs one timeout per probation, not one per event.
   - The model's channel uses `_NTO_CHF_FIXED_PRIORITY`: the untrusted model must never run at the
     strategy's priority. This is the opposite of the gate, which must inherit.
   - Three contrast runs: the model asked on every event (no benching); a 1 µs timer tolerance
     (timeouts end on time, but in the virtual machine each call became so slow that it used up
     the whole budget); and a model channel with `_NTO_CHF_UNBLOCK`, which lets a stalled model hold the
     strategy past its deadline despite the timeout.
4. **Cost of isolating the gate.**
   - The same risk check called in-process, and through `MsgSend` with the client on
     the same CPU, unpinned, or on the other CPU.
   - Reported as *added* latency at each percentile.

All measurements so far come from a QEMU/KVM virtual machine. They show
behaviour and relative effects, not real-hardware performance, and the report says
so on its first screen. Measured timings are left out of this README until
publication is approved under the QNX non-commercial license.

## The model

- **Features:** seven integers per depth event: top-of-book imbalance at 1, 3 and 5
  levels; spread in ticks; microprice offset; and 10- and 50-event momentum.
- **Label:** the mid-price direction 10 depth events ahead.
- **Architecture:** 7 → 16 (ReLU) → 3, trained offline in numpy.
  `tools/train/train_model.py` folds the standardization into layer 1 and quantizes
  to int16 with power-of-two scales, int64 accumulation and a right shift.
- **Accuracy** (out of sample, from [docs/model_report.txt](docs/model_report.txt)):
  - MLP: 48.6%.
  - Simple imbalance rule: 44.7%. Always predicting the most common class: 40.9%.
  - On a control market with no injected signal: 46.6%. The generator's prices tend
    to revert after a move, and the momentum features pick that up.
- **Limits:** the model never predicts "flat". This is a latency and safety
  experiment, not a trading strategy.

Rebuild it with `tools/train/build_model.sh` (needs numpy; see
`tools/train/requirements.txt`).

## Building and running

**Tested with:**

| | |
|---|---|
| QNX version | QNX SDP 8.0, QNX OS 8.0.0 |
| Target | QEMU/KVM, x86_64, 4 vCPUs (at least 3), 1 GB, image built with `mkqnximage` (below) |
| QNX toolchain | `q++` (GCC 12.2.0) with LLVM libc++, target `gcc_ntox86_64_cxx` (`cmake/qnx.cmake`) |
| Host | Ubuntu on WSL2, CMake ≥ 3.25, Ninja, Python 3 |
| Linux reference | GCC 13.3, preset `linux-release` |

The `qnx-aarch64le` preset cross-compiles for `gcc_ntoaarch64le_cxx`; it has not been run
on an aarch64 QNX target.

```bash
# Linux reference build and tests
cmake --preset linux-release && cmake --build --preset linux-release
build/linux-release/tg_tests

# QNX cross build (after sourcing qnxsdp-env.sh)
cmake --preset qnx-x86_64 && cmake --build --preset qnx-x86_64
```

Presets: `linux-debug`, `linux-asan` (ASan + UBSan), `linux-release`, `qnx-x86_64`,
`qnx-aarch64le`.

### QEMU target

**1. Build the image.** Use `mkqnximage --type=qemu --arch=x86_64` from SDP 8.0, with
`--ssh-ident` pointing at your public key so `root` can log in with it.

**2. Start the VM.** Use at least 3 vCPUs: CPU 0 runs the feed, CPU 1 the strategy,
gate and model, and CPU 2 is the housekeeping core for the model's supervisor and the
fault injector. The command below forwards port 2222 to the VM's ssh. It uses user-mode
networking, which avoids bridge/DHCP conflicts under WSL2:

```bash
qemu-system-x86_64 -smp 4 -enable-kvm -cpu host -m 1G \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -netdev user,id=net0,hostfwd=tcp::2222-:22 -device virtio-net-pci,netdev=net0 \
  -kernel output/ifs.bin \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
  -display none -serial file:output/qemu.out -daemonize
```

**3. Run the full suite and the report:**

```bash
scripts/report.sh          # writes results/report/<timestamp>/report.html
```

It builds both presets, runs the Linux reference, copies the QNX programs into the
VM over ssh (`TG_SSH`, `TG_SSH_PORT`), runs `scripts/target_suite.sh` there, and
collects raw outputs and latency samples next to the report. To run only the
inversion A/B, use `scripts/qemu_inversion.sh`.

## Repository layout

```
apps/        tg_feed, tg_strategy, tg_gate, tg_model, tg_gate_bench, tg_inversion, tg_replay, tg_hello
tools/       tg_gen, tg_features, tg_kill, tg_inject, train/ (model training), report/ (HTML report)
include/     header-only core: book, replay format, sim, model, strategy, risk, ipc, rt, time, metrics
tests/       self-contained test runner (no third-party dependencies; same binary on Linux and QNX)
scripts/     report.sh, target_suite.sh, inversion_ab.sh, faults.sh, qemu_inversion.sh,
             demo.sh (the guided tour from the demo video: counts and hashes, no timings),
             diag_*.sh (the measurements behind the timer and CPU choices for the model process)
docs/        priority_inversion.md, model_report.txt
```

## Credits

The order book, the binary recording format and the SPSC ring are ported from my
earlier project,
[Market Systems Workstation](https://github.com/Muhammad-Ali-Farhan/market-systems-workstation),
and the replayer follows its rules for gaps, snapshots and stale updates. The ported
files say so in their headers.

No QNX software is included in this repository. QNX is a trademark of BlackBerry Limited.

## References

- L. Sha, "Using simplicity to control complexity," *IEEE Software*, vol. 18, no. 4, pp. 20–28, 2001.
  The Simplex architecture.
- K. L. Hobbs, M. L. Mote, M. C. L. Abate, S. D. Coogan and E. M. Feron, "Run Time Assurance for
  Safety-Critical Systems: An Introduction to Safety Filtering Approaches for Complex Control
  Systems," *IEEE Control Systems Magazine*, vol. 43, no. 2, pp. 28–65, 2023.

## License

MIT. See [LICENSE](LICENSE).
