// tg_gate_bench: measures what process isolation of the risk gate costs, and
// verifies the kill switch.
//   1. in-process: RiskEngine::check() called directly          (baseline)
//   2. isolated:   MsgSend() to tg_gate and wait for MsgReply()  (round trip)
//   3. kill trials: kill pulse -> next order must be rejected -> resume pulse ->
//      next order must be accepted; records pulse-send-to-engagement time.
// Closed-loop timing on whatever machine runs it: virtual-machine numbers are
// not representative of real hardware.

#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <string_view>
#include <vector>

#include "tickguard/ipc/gate_protocol.hpp"
#include "tickguard/metrics/percentiles.hpp"
#include "tickguard/metrics/sample_file.hpp"
#include "tickguard/risk/risk_engine.hpp"
#include "tickguard/rt/realtime.hpp"
#include "tickguard/time/clock.hpp"

namespace {

using tg::risk::Side;
using tg::risk::Verdict;

constexpr std::int64_t Price = 60'000 * tg::l2::PriceScale;
constexpr std::uint64_t Quantity = tg::l2::QuantityScale / 1'000;  // 0.001 BTC

std::uint64_t parse_u64(const char* text) {
    char* end = nullptr;
    const auto value = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0') {
        throw std::invalid_argument(std::string("not a number: ") + text);
    }
    return value;
}

tg::ipc::OrderRequest make_request(std::uint64_t id) {
    tg::ipc::OrderRequest request;
    request.client_order_id = id;
    request.side = static_cast<std::uint16_t>(id % 2 == 0 ? Side::buy : Side::sell);  // position stays near 0
    request.price = Price;
    request.quantity = Quantity;
    return request;
}

tg::ipc::OrderReply send(int coid, tg::ipc::OrderRequest& request) {
    tg::ipc::OrderReply reply;
    request.sent_ticks = tg::clock::now();
    if (MsgSend(coid, &request, sizeof(request), &reply, sizeof(reply)) == -1) {
        throw std::runtime_error(std::string("MsgSend failed: ") + std::strerror(errno));
    }
    if (reply.client_order_id != request.client_order_id) {
        throw std::runtime_error("Reply does not match request.");
    }
    return reply;
}

void pulse(int coid, int offset) {
    if (MsgSendPulse(coid, -1, _PULSE_CODE_MINAVAIL + offset, 0) == -1) {
        throw std::runtime_error(std::string("MsgSendPulse failed: ") + std::strerror(errno));
    }
}

}  // namespace

int main(int argc, char** argv) {
    try {
        std::uint64_t orders = 100'000;
        std::uint64_t kill_trials = 1'000;
        int priority = 0;
        int cpu = -1;
        std::string samples_prefix;
        for (int index = 1; index < argc; ++index) {
            const std::string_view arg = argv[index];
            const bool has_value = index + 1 < argc;
            if (arg == "--orders" && has_value) {
                orders = parse_u64(argv[++index]);
            } else if (arg == "--kill-trials" && has_value) {
                kill_trials = parse_u64(argv[++index]);
            } else if (arg == "--priority" && has_value) {
                priority = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--cpu" && has_value) {
                cpu = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--samples" && has_value) {
                samples_prefix = argv[++index];
            } else {
                std::fprintf(stderr,
                             "usage: tg_gate_bench [--orders N] [--kill-trials N] [--priority N] [--cpu N]\n"
                             "                     [--samples PREFIX (writes PREFIX_{inprocess,msgsend,kill}.txt)]\n");
                return 2;
            }
        }
        if (orders == 0) {
            throw std::invalid_argument("--orders must be positive");
        }
        if (cpu >= 0) {
            tg::rt::pin_to_cpu(static_cast<unsigned>(cpu));
        }
        if (priority > 0) {
            tg::rt::set_fifo_priority(priority);
        }

        const int coid = name_open(tg::ipc::GateName, 0);
        if (coid == -1) {
            std::fprintf(stderr, "tg_gate_bench: name_open(%s) failed: %s (is tg_gate running?)\n",
                         tg::ipc::GateName, std::strerror(errno));
            return 1;
        }
        std::printf("clock: %llu ticks/s; priority=%d; cpu=%d; orders=%llu; kill_trials=%llu\n",
                    static_cast<unsigned long long>(tg::clock::ticks_per_second()), priority, cpu,
                    static_cast<unsigned long long>(orders), static_cast<unsigned long long>(kill_trials));

        // 1. In-process baseline: same orders, same checks, no process boundary.
        std::vector<double> local_ns;
        local_ns.reserve(orders);
        {
            tg::risk::RiskEngine engine;
            for (std::uint64_t id = 0; id < orders; ++id) {
                const auto request = make_request(id);
                const tg::risk::Order order{static_cast<Side>(request.side), request.price, request.quantity};
                const auto now_ns = static_cast<std::uint64_t>(tg::clock::to_ns(tg::clock::now()));
                const auto start = tg::clock::now();
                const auto verdict = engine.check(order, now_ns);
                const auto end = tg::clock::now();
                if (verdict != Verdict::accepted) {
                    throw std::runtime_error("In-process baseline rejected an order.");
                }
                local_ns.push_back(tg::clock::to_ns(end - start));
            }
        }

        // 2. Isolated gate: MsgSend round trip.
        std::vector<double> ipc_ns;
        ipc_ns.reserve(orders);
        std::uint64_t not_accepted = 0;
        for (std::uint64_t id = 0; id < orders; ++id) {
            auto request = make_request(id);
            const auto reply = send(coid, request);
            const auto end = tg::clock::now();
            not_accepted += reply.verdict == static_cast<std::uint32_t>(Verdict::accepted) ? 0 : 1;
            ipc_ns.push_back(tg::clock::to_ns(end - request.sent_ticks));
        }

        // 3. Kill-switch trials.
        std::vector<double> engage_ns;
        engage_ns.reserve(kill_trials);
        std::uint64_t rejected_after_kill = 0;
        std::uint64_t accepted_after_resume = 0;
        std::uint64_t next_id = orders;
        for (std::uint64_t trial = 0; trial < kill_trials; ++trial) {
            const auto kill_sent = tg::clock::now();
            pulse(coid, tg::ipc::KillPulseOffset);
            auto blocked = make_request(next_id++);
            const auto blocked_reply = send(coid, blocked);
            if (blocked_reply.verdict == static_cast<std::uint32_t>(Verdict::rejected_kill_switch)) {
                ++rejected_after_kill;
                engage_ns.push_back(tg::clock::interval_ns(kill_sent, blocked_reply.kill_engaged_ticks));  // two processes, possibly two CPUs
            }
            pulse(coid, tg::ipc::ResumePulseOffset);
            auto resumed = make_request(next_id++);
            resumed.side = static_cast<std::uint16_t>(trial % 2 == 0 ? Side::buy : Side::sell);  // keep position flat
            accepted_after_resume +=
                send(coid, resumed).verdict == static_cast<std::uint32_t>(Verdict::accepted) ? 1 : 0;
        }
        name_close(coid);

        std::printf("\nNOTE: timings depend on the machine; numbers from a virtual machine are not representative.\n");
        const auto local = tg::metrics::summarize(local_ns);
        const auto ipc = tg::metrics::summarize(ipc_ns);
        tg::metrics::print_summary("in-process check", local);
        tg::metrics::print_summary("MsgSend round trip", ipc);
        std::printf("%-28s p50 +%.0f ns, p99 +%.0f ns (MsgSend round trip minus in-process check)\n",
                    "added by isolation", ipc.p50 - local.p50, ipc.p99 - local.p99);
        std::printf("%-28s %llu of %llu\n", "orders not accepted", static_cast<unsigned long long>(not_accepted),
                    static_cast<unsigned long long>(orders));
        if (kill_trials > 0) {
            if (!engage_ns.empty()) {
                tg::metrics::print_summary("kill pulse -> engaged", tg::metrics::summarize(engage_ns));
            }
            std::printf("%-28s %llu of %llu\n", "rejected right after kill",
                        static_cast<unsigned long long>(rejected_after_kill),
                        static_cast<unsigned long long>(kill_trials));
            std::printf("%-28s %llu of %llu\n", "accepted right after resume",
                        static_cast<unsigned long long>(accepted_after_resume),
                        static_cast<unsigned long long>(kill_trials));
        }
        if (!samples_prefix.empty()) {
            tg::metrics::write_samples(samples_prefix + "_inprocess.txt", local_ns);
            tg::metrics::write_samples(samples_prefix + "_msgsend.txt", ipc_ns);
            tg::metrics::write_samples(samples_prefix + "_kill.txt", engage_ns);
        }
        const bool ok = not_accepted == 0 && rejected_after_kill == kill_trials && accepted_after_resume == kill_trials;
        std::printf("%s\n", ok ? "GATE CHECKS OK" : "GATE CHECKS FAILED");
        return ok ? 0 : 1;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "tg_gate_bench: %s\n", error.what());
        return 1;
    }
}
