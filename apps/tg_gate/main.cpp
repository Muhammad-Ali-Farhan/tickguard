// tg_gate: the trusted pre-trade risk gate, as its own QNX process.
// Clients send OrderRequest with MsgSend(); the gate checks it with RiskEngine and
// answers with MsgReply(). A kill-switch pulse (MsgSendPulse) engages the kill
// switch; a resume pulse releases it. QNX message passing gives the gate thread
// the sender's priority while it serves a request (priority inheritance).
// --fixed-priority creates the channel with _NTO_CHF_FIXED_PRIORITY, which turns
// that inheritance off; it is the "B" side of the priority-inversion experiment.

#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <signal.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <string_view>

#include "tickguard/ipc/gate_protocol.hpp"
#include "tickguard/risk/risk_engine.hpp"
#include "tickguard/rt/realtime.hpp"
#include "tickguard/time/clock.hpp"

namespace {

std::atomic<bool> stop_requested{false};

void on_signal(int) { stop_requested.store(true); }

union ReceiveBuffer {
    std::uint16_t type;
    struct _pulse pulse;
    tg::ipc::OrderRequest order;
};

std::uint64_t parse_u64(const char* text) {
    char* end = nullptr;
    const auto value = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0') {
        throw std::invalid_argument(std::string("not a number: ") + text);
    }
    return value;
}

void usage() {
    std::fprintf(stderr,
                 "usage: tg_gate [--priority N] [--cpu N] [--fixed-priority] [--report-priority]\n"
                 "               [--max-orders-per-sec N] [--max-position-btc N] [--max-order-btc N]\n"
                 "               [--lock-memory]\n");
}

}  // namespace

int main(int argc, char** argv) {
    try {
        tg::risk::Limits limits;
        int priority = 0;
        bool lock_memory = false;
        bool fixed_priority = false;
        bool report_priority = false;
        int cpu = -1;
        for (int index = 1; index < argc; ++index) {
            const std::string_view arg = argv[index];
            const bool has_value = index + 1 < argc;
            if (arg == "--priority" && has_value) {
                priority = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--max-orders-per-sec" && has_value) {
                limits.max_orders_per_second = parse_u64(argv[++index]);
            } else if (arg == "--max-position-btc" && has_value) {
                limits.max_abs_position = parse_u64(argv[++index]) * tg::l2::QuantityScale;
            } else if (arg == "--max-order-btc" && has_value) {
                limits.max_order_quantity = parse_u64(argv[++index]) * tg::l2::QuantityScale;
            } else if (arg == "--cpu" && has_value) {
                cpu = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--fixed-priority") {
                fixed_priority = true;
            } else if (arg == "--report-priority") {
                report_priority = true;
            } else if (arg == "--lock-memory") {
                lock_memory = true;
            } else {
                usage();
                return 2;
            }
        }
        if (priority > 0) {
            tg::rt::set_fifo_priority(priority);
        }
        if (cpu >= 0) {
            tg::rt::pin_to_cpu(static_cast<unsigned>(cpu));
        }
        if (lock_memory) {
            tg::rt::lock_memory();
        }

        // Install handlers without SA_RESTART so a signal interrupts MsgReceive().
        struct sigaction action {};
        action.sa_handler = on_signal;
        sigemptyset(&action.sa_mask);
        sigaction(SIGINT, &action, nullptr);
        sigaction(SIGTERM, &action, nullptr);

        // Create the channel here instead of letting name_attach() do it, so the two
        // experiment modes differ by exactly one flag. The other three are the flags
        // name_attach() sets on a channel it creates itself.
        unsigned channel_flags = _NTO_CHF_DISCONNECT | _NTO_CHF_COID_DISCONNECT | _NTO_CHF_UNBLOCK;
        if (fixed_priority) {
            channel_flags |= _NTO_CHF_FIXED_PRIORITY;
        }
        const int chid = ChannelCreate(channel_flags);
        if (chid == -1) {
            std::fprintf(stderr, "tg_gate: ChannelCreate failed: %s\n", std::strerror(errno));
            return 1;
        }
        dispatch_t* dispatch = dispatch_create_channel(chid, 0);
        if (dispatch == nullptr) {
            std::fprintf(stderr, "tg_gate: dispatch_create_channel failed: %s\n", std::strerror(errno));
            return 1;
        }
        name_attach_t* attach = name_attach(dispatch, tg::ipc::GateName, 0);
        if (attach == nullptr) {
            std::fprintf(stderr, "tg_gate: name_attach failed: %s\n", std::strerror(errno));
            return 1;
        }
        if (attach->chid != chid) {
            std::fprintf(stderr, "tg_gate: name_attach used channel %d, expected %d\n", attach->chid, chid);
            return 1;
        }
        std::uint16_t gate_flags = 0;
        gate_flags |= fixed_priority ? tg::ipc::GateFlagFixedPriority : 0;
        gate_flags |= report_priority ? tg::ipc::GateFlagReportsPriority : 0;
        std::printf("tg_gate: listening as /dev/name/local/%s (chid=%d, priority=%d, cpu=%d, "
                    "priority inheritance %s)\n",
                    tg::ipc::GateName, chid, priority, cpu, fixed_priority ? "OFF" : "ON");
        std::fflush(stdout);

        tg::risk::RiskEngine engine(limits);
        std::uint64_t kill_engaged_ticks = 0;
        std::uint64_t kills = 0;
        ReceiveBuffer message{};

        while (!stop_requested.load()) {
            const auto rcvid = MsgReceive(attach->chid, &message, sizeof(message), nullptr);
            const auto received_ticks = tg::clock::now();
            if (rcvid == -1) {
                if (errno == EINTR) {
                    continue;
                }
                std::fprintf(stderr, "tg_gate: MsgReceive failed: %s\n", std::strerror(errno));
                break;
            }

            if (rcvid == 0) {  // pulse
                const int code = message.pulse.code;
                if (code == _PULSE_CODE_MINAVAIL + tg::ipc::KillPulseOffset) {
                    if (!engine.killed()) {
                        engine.engage_kill_switch();
                        kill_engaged_ticks = received_ticks;
                        ++kills;
                    }
                } else if (code == _PULSE_CODE_MINAVAIL + tg::ipc::ResumePulseOffset) {
                    engine.release_kill_switch();
                    kill_engaged_ticks = 0;
                } else if (code == _PULSE_CODE_DISCONNECT) {
                    ConnectDetach(message.pulse.scoid);  // a client went away
                }
                // _PULSE_CODE_UNBLOCK and others: nothing to do, every request is answered at once.
                continue;
            }

            if (message.type == _IO_CONNECT) {  // name_open() may send a connect message
                MsgReply(rcvid, EOK, nullptr, 0);
                continue;
            }
            if (message.type <= _IO_MAX) {      // any other system message
                MsgError(rcvid, ENOSYS);
                continue;
            }
            if (message.type != tg::ipc::OrderMessageType) {
                MsgError(rcvid, EINVAL);
                continue;
            }

            const auto& request = message.order;
            const tg::risk::Order order{static_cast<tg::risk::Side>(request.side), request.price, request.quantity};
            const auto verdict =
                engine.check(order, static_cast<std::uint64_t>(tg::clock::to_ns(received_ticks)));

            tg::ipc::OrderReply reply;
            reply.client_order_id = request.client_order_id;
            reply.verdict = static_cast<std::uint32_t>(verdict);
            reply.gate_received_ticks = received_ticks;
            reply.kill_engaged_ticks = kill_engaged_ticks;
            reply.position_after = engine.position();
            reply.gate_flags = gate_flags;
            if (report_priority) {
                reply.served_priority = static_cast<std::uint16_t>(tg::rt::current_priority());
            }
            MsgReply(rcvid, EOK, &reply, sizeof(reply));
        }

        name_detach(attach, 0);
        std::printf("tg_gate: stopped. kills=%llu position=%lld\n", static_cast<unsigned long long>(kills),
                    static_cast<long long>(engine.position()));
        for (std::size_t index = 0; index < tg::risk::VerdictCount; ++index) {
            const auto verdict = static_cast<tg::risk::Verdict>(index);
            std::printf("  %-24s %llu\n", tg::risk::to_string(verdict),
                        static_cast<unsigned long long>(engine.count(verdict)));
        }
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "tg_gate: %s\n", error.what());
        return 1;
    }
}
