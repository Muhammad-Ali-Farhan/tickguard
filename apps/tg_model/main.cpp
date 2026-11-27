// tg_model: the direction model in its own process (QNX only).
//
// The model is the untrusted part of the system, so it lives apart from the
// strategy and the risk gate, and it can be made to fail on purpose: tg_inject
// sends pulses that make it crash, stall, run slow or answer nonsense.
//
// Two channel flags matter, and both are chosen for the untrusted side:
//   _NTO_CHF_FIXED_PRIORITY  The model does NOT inherit the strategy's priority.
//                            A stalled or slow model then runs below the strategy,
//                            which can always preempt it to fall back. (The risk
//                            gate makes the opposite choice: it must inherit.)
//   _NTO_CHF_UNBLOCK (off)   When the strategy's kernel timeout expires, it is
//                            unblocked at once. With this flag set, a client whose
//                            message the server has already received stays blocked
//                            until the server replies: a stalled model would hold
//                            the strategy past its deadline. --unblock-flag sets it
//                            to show exactly that.
//
// --spill: the model is pinned to its home CPU (the strategy's) so every request is a
// direct same-CPU switch. The strategy busy-polls that CPU at a higher priority, so a
// model that dies there cannot finish exiting: its teardown waits for CPU time that
// never comes (measured: 4 s before a restarted model could be reached). With --spill
// the model widens its runmask on the way out - on a crash request, a fatal signal
// or a normal stop - so the teardown runs on any free CPU (QNX 8.0 runmasks must match
// a CPU cluster, so "any CPU" is the mask the process started with). Changing the
// runmask on every request instead was measured too: each change costs tens of
// microseconds in the virtual machine, more than the whole decision budget.

#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>

#include "tickguard/ipc/model_protocol.hpp"
#include "tickguard/model/mlp.hpp"
#include "tickguard/rt/realtime.hpp"
#include "tickguard/time/clock.hpp"

namespace {

std::atomic<bool> stop_requested{false};

void on_signal(int) { stop_requested.store(true); }

// Runmask to move to before dying (0: stay pinned). Read by the fatal-signal handler.
std::atomic<std::uint32_t> exit_mask{0};

// Called on the way out, also from a signal handler: a bare kernel call, nothing that
// allocates or throws. If it fails the process still exits, only more slowly.
void leave_home_cpu() noexcept {
    const std::uint32_t mask = exit_mask.load();
    if (mask != 0) {
        ThreadCtl(_NTO_TCTL_RUNMASK, reinterpret_cast<void*>(static_cast<std::uintptr_t>(mask)));
    }
}

// A real crash (bad pointer, abort, ...): move off the home CPU, then die of the same signal.
void on_fatal_signal(int signal_number) {
    leave_home_cpu();
    raise(signal_number);  // the handler was reset (SA_RESETHAND), so this kills the process
}

union ReceiveBuffer {
    ReceiveBuffer() : type(0) {}
    std::uint16_t type;
    struct _pulse pulse;
    tg::ipc::ModelRequest request;
};

std::uint64_t parse_u64(const char* text) {
    char* end = nullptr;
    const auto value = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0') {
        throw std::invalid_argument(std::string("not a number: ") + text);
    }
    return value;
}

void busy_wait_ns(double ns) {
    const auto start = tg::clock::now();
    while (tg::clock::interval_ns(start, tg::clock::now()) < ns) {
    }
}

void sleep_ms(std::uint64_t ms) {
    timespec request{static_cast<time_t>(ms / 1000), static_cast<long>((ms % 1000) * 1'000'000)};
    while (nanosleep(&request, &request) == -1 && errno == EINTR && !stop_requested.load()) {
    }
}

}  // namespace

int main(int argc, char** argv) {
    try {
        int priority = 20;
        int cpu = -1;
        bool spill = false;
        bool inherit = false;
        bool unblock_flag = false;
        for (int index = 1; index < argc; ++index) {
            const std::string_view arg = argv[index];
            const bool has_value = index + 1 < argc;
            if (arg == "--priority" && has_value) {
                priority = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--cpu" && has_value) {
                cpu = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--spill") {
                spill = true;
            } else if (arg == "--inherit") {
                inherit = true;
            } else if (arg == "--unblock-flag") {
                unblock_flag = true;
            } else {
                std::fprintf(stderr, "usage: tg_model [--priority N] [--cpu N] [--spill] [--inherit] [--unblock-flag]\n");
                return 2;
            }
        }
        struct sigaction action {};
        action.sa_handler = on_signal;
        sigemptyset(&action.sa_mask);
        sigaction(SIGINT, &action, nullptr);
        sigaction(SIGTERM, &action, nullptr);
        struct sigaction fatal {};
        fatal.sa_handler = on_fatal_signal;
        fatal.sa_flags = SA_RESETHAND;
        sigemptyset(&fatal.sa_mask);
        for (const int signal_number : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT}) {
            sigaction(signal_number, &fatal, nullptr);
        }

        unsigned flags = _NTO_CHF_DISCONNECT | _NTO_CHF_COID_DISCONNECT;
        flags |= inherit ? 0U : static_cast<unsigned>(_NTO_CHF_FIXED_PRIORITY);
        flags |= unblock_flag ? static_cast<unsigned>(_NTO_CHF_UNBLOCK) : 0U;
        const int chid = ChannelCreate(flags);
        if (chid == -1) {
            std::fprintf(stderr, "tg_model: ChannelCreate failed: %s\n", std::strerror(errno));
            return 1;
        }
        dispatch_t* dispatch = dispatch_create_channel(chid, 0);
        if (dispatch == nullptr) {
            std::fprintf(stderr, "tg_model: dispatch_create_channel failed: %s\n", std::strerror(errno));
            return 1;
        }
        name_attach_t* attach = name_attach(dispatch, tg::ipc::ModelName, 0);
        if (attach == nullptr) {
            std::fprintf(stderr, "tg_model: name_attach failed: %s\n", std::strerror(errno));
            return 1;
        }
        // Only now move to the trading CPU and drop to the model's priority. Starting up
        // (loading, attaching the name) happens wherever the supervisor runs, normally a
        // housekeeping CPU, so a restart never needs the trading CPU's time.
        if (spill && cpu >= 0) {
            exit_mask.store(tg::rt::current_runmask());  // every CPU the process may use
        }
        if (cpu >= 0) {
            tg::rt::pin_to_cpu(static_cast<unsigned>(cpu));
        }
        if (priority > 0) {
            tg::rt::set_fifo_priority(priority);
        }

        timespec up{};
        clock_gettime(CLOCK_MONOTONIC, &up);
        std::printf("tg_model: [t=%lld.%03ld s] listening as /dev/name/local/%s (pid=%d, priority=%d%s, cpu=%d%s%s)\n",
                    static_cast<long long>(up.tv_sec), up.tv_nsec / 1'000'000, tg::ipc::ModelName, getpid(), priority, inherit ? " inherited" : " fixed", cpu, exit_mask.load() != 0 ? ", exits off-core" : "",
                    unblock_flag ? ", _NTO_CHF_UNBLOCK set" : "");
        std::fflush(stdout);

        long hang_ms = -1;           // >= 0: stall the next request for this long
        std::uint64_t slow_until = 0;  // clock ticks: answer slowly until then
        std::uint64_t garbage_left = 0;
        std::uint64_t answered = 0;
        ReceiveBuffer message;
        while (!stop_requested.load()) {
            const auto rcvid = MsgReceive(chid, &message, sizeof(message), nullptr);
            if (rcvid == -1) {
                if (errno == EINTR) {
                    continue;
                }
                std::fprintf(stderr, "tg_model: MsgReceive failed: %s\n", std::strerror(errno));
                break;
            }
            if (rcvid == 0) {
                const int code = message.pulse.code;
                const int value = message.pulse.value.sival_int;
                if (code == _PULSE_CODE_DISCONNECT) {
                    ConnectDetach(message.pulse.scoid);
                } else if (code == _PULSE_CODE_MINAVAIL + static_cast<int>(tg::ipc::Fault::crash)) {
                    timespec now{};
                    clock_gettime(CLOCK_MONOTONIC, &now);
                    std::printf("tg_model: [t=%lld.%03ld s] crashing on request\n", static_cast<long long>(now.tv_sec),
                                now.tv_nsec / 1'000'000);
                    std::fflush(stdout);
                    leave_home_cpu();
                    std::_Exit(3);  // a crash: no cleanup, no goodbye
                } else if (code == _PULSE_CODE_MINAVAIL + static_cast<int>(tg::ipc::Fault::hang)) {
                    hang_ms = value;
                } else if (code == _PULSE_CODE_MINAVAIL + static_cast<int>(tg::ipc::Fault::slow)) {
                    slow_until = tg::clock::now() + static_cast<std::uint64_t>(
                        static_cast<double>(value) * 1e6 * (static_cast<double>(tg::clock::ticks_per_second()) / 1e9));
                } else if (code == _PULSE_CODE_MINAVAIL + static_cast<int>(tg::ipc::Fault::garbage)) {
                    garbage_left = static_cast<std::uint64_t>(value);
                } else if (code == _PULSE_CODE_MINAVAIL + static_cast<int>(tg::ipc::Fault::heal)) {
                    hang_ms = -1;
                    slow_until = 0;
                    garbage_left = 0;
                }
                // _PULSE_CODE_UNBLOCK (only with --unblock-flag) is ignored on purpose.
                continue;
            }
            if (message.type == _IO_CONNECT) {
                MsgReply(rcvid, EOK, nullptr, 0);
                continue;
            }
            if (message.type <= _IO_MAX) {
                MsgError(rcvid, ENOSYS);
                continue;
            }
            if (message.type != tg::ipc::ModelMessageType) {
                MsgError(rcvid, EINVAL);
                continue;
            }

            if (hang_ms >= 0) {  // stall, then answer late
                sleep_ms(static_cast<std::uint64_t>(hang_ms));
                hang_ms = -1;
            }
            tg::model::FeatureVector features;
            for (std::size_t index = 0; index < features.size(); ++index) {
                features[index] = message.request.features[index];
            }
            tg::model::Mlp::Hidden hidden{};
            tg::model::Logits logits{};
            tg::model::Mlp::layer1(features, hidden);
            tg::model::Mlp::layer2(hidden, logits);

            tg::ipc::ModelReply reply;
            reply.sequence = message.request.sequence;
            reply.label = static_cast<std::uint32_t>(logits.argmax());
            reply.lots = 1;
            if (slow_until != 0 && tg::clock::now() < slow_until) {
                busy_wait_ns(50'000.0);
            }
            if (garbage_left > 0) {
                if (garbage_left % 2 == 1) {
                    reply.label = 9;  // impossible label: the strategy must notice
                } else {
                    reply.lots = 100'000;  // 1,000 BTC: only the gate can stop this
                }
                --garbage_left;
            }
            if (MsgReply(rcvid, EOK, &reply, sizeof(reply)) != -1) {  // fails if the client gave up
                ++answered;
            }
        }
        leave_home_cpu();  // the stop is a process exit too
        name_detach(attach, 0);
        std::printf("tg_model: stopped after %llu answers\n", static_cast<unsigned long long>(answered));
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "tg_model: %s\n", error.what());
        return 1;
    }
}
