// tg_inversion: priority-inversion experiment for the risk gate (QNX only).
//
// Three threads of this process and the tg_gate process share one CPU:
//   operator  priority 40  sends a kill pulse halfway through each phase
//   client    priority 30  the strategy: one order to the gate every --period-us
//   load      priority 20  a CPU-bound job (stands in for logging, compression, ...)
//   tg_gate   priority 10  started separately with --priority 10 --cpu N --report-priority
//
// Phase 1 runs without the load thread, phase 2 with it. Run once against a gate
// started normally (priority inheritance ON) and once against a gate started with
// --fixed-priority (inheritance OFF). With inheritance the gate runs at the
// sender's priority (30 for orders, 40 for the kill pulse) and the load cannot get
// in the way. Without it the gate stays at 10, below the load, and every request
// waits until the load thread stops: the high-priority strategy is blocked by a
// medium-priority job it has nothing to do with.

#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <time.h>

#include <algorithm>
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
#include <thread>
#include <vector>

#include "tickguard/ipc/gate_protocol.hpp"
#include "tickguard/metrics/percentiles.hpp"
#include "tickguard/risk/risk_engine.hpp"
#include "tickguard/rt/realtime.hpp"
#include "tickguard/time/clock.hpp"

namespace {

using tg::risk::Side;
using tg::risk::Verdict;

constexpr std::int64_t Price = 60'000 * tg::l2::PriceScale;
constexpr std::uint64_t Quantity = tg::l2::QuantityScale / 1'000;  // 0.001 BTC

struct Options {
    unsigned cpu{1};
    int operator_priority{40};
    int client_priority{30};
    int load_priority{20};
    std::uint64_t period_us{1'000};
    std::uint64_t baseline_ms{1'000};
    std::uint64_t load_ms{2'000};
    std::uint64_t load_busy_us{0};  // 0 = run continuously for the whole phase
    std::uint64_t load_idle_us{0};
    bool lock_memory{false};
    std::string samples_prefix;  // writes PREFIX_noload.csv and PREFIX_load.csv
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
                 "usage: tg_inversion [--cpu N] [--period-us N] [--baseline-ms N] [--load-ms N]\n"
                 "                    [--load-busy-us N --load-idle-us N] [--client-priority N]\n"
                 "                    [--load-priority N] [--operator-priority N] [--lock-memory]\n"
                 "                    [--samples PREFIX (writes PREFIX_noload.csv, PREFIX_load.csv)]\n");
}

// Ticks <-> durations. Durations here are microseconds to seconds, so double is exact enough.
tg::clock::Ticks ticks_from_us(std::uint64_t us) {
    return static_cast<tg::clock::Ticks>(static_cast<double>(us) * 1'000.0 / tg::clock::ns_per_tick());
}

// Sleep until a clock::now() value. Sleeps on CLOCK_MONOTONIC for the remaining
// interval; the wakeup is rounded up to the system clock period.
void sleep_until(tg::clock::Ticks target) {
    const double remaining_ns = tg::clock::interval_ns(tg::clock::now(), target);
    if (remaining_ns <= 0) {
        return;
    }
    timespec request{};
    request.tv_sec = static_cast<time_t>(remaining_ns / 1e9);
    request.tv_nsec = static_cast<long>(remaining_ns - static_cast<double>(request.tv_sec) * 1e9);
    while (clock_nanosleep(CLOCK_MONOTONIC, 0, &request, &request) == EINTR) {
    }
}

int open_gate() {
    const int coid = name_open(tg::ipc::GateName, 0);
    if (coid == -1) {
        throw std::runtime_error(std::string("name_open(") + tg::ipc::GateName + "): " + std::strerror(errno) +
                                 " (is tg_gate running?)");
    }
    return coid;
}

tg::ipc::OrderReply send_order(int coid, std::uint64_t id, Side side) {
    tg::ipc::OrderRequest request;
    request.client_order_id = id;
    request.side = static_cast<std::uint16_t>(side);
    request.price = Price;
    request.quantity = Quantity;
    request.sent_ticks = tg::clock::now();
    tg::ipc::OrderReply reply;
    if (MsgSend(coid, &request, sizeof(request), &reply, sizeof(reply)) == -1) {
        throw std::runtime_error(std::string("MsgSend failed: ") + std::strerror(errno));
    }
    if (reply.client_order_id != id) {
        throw std::runtime_error("Reply does not match request.");
    }
    return reply;
}

void send_pulse(int coid, int offset) {
    // Priority -1: the pulse carries the sending thread's priority.
    if (MsgSendPulse(coid, -1, _PULSE_CODE_MINAVAIL + offset, 0) == -1) {
        throw std::runtime_error(std::string("MsgSendPulse failed: ") + std::strerror(errno));
    }
}

struct OrderRecord {
    double scheduled_ns;   // scheduled send time, from the start of the phase
    double send_late_ns;
    double round_trip_ns;
    int served_priority;
    std::uint32_t verdict;
};

struct ClientResult {
    std::vector<OrderRecord> records;
    std::vector<double> round_trip_ns;    // send -> reply
    std::vector<double> send_late_ns;     // scheduled send time -> actual send
    std::uint64_t accepted{0};
    std::uint64_t rejected_kill{0};
    std::uint64_t rejected_other{0};
    std::uint64_t completed_in_window{0}; // replies received before the phase ended
    int min_priority{1'000};
    int max_priority{-1};
    std::uint16_t gate_flags{0};
};

struct OperatorResult {
    bool ran{false};
    double kill_ns{0};          // pulse sent -> gate engaged the kill switch
    double probe_round_trip_ns{0};
    bool probe_rejected{false};
    int probe_priority{-1};
    std::string error;
};

// The strategy side: one order every period, scheduled from `start`, until `end`.
// Orders whose scheduled time falls inside the phase are all sent, even if they
// can only be sent late (after a stall), so a stall shows up in the numbers.
ClientResult run_client(int coid, tg::clock::Ticks start, tg::clock::Ticks end, const Options& options,
                        std::uint64_t& next_id) {
    ClientResult result;
    const auto period = ticks_from_us(options.period_us);
    for (tg::clock::Ticks scheduled = start; static_cast<std::int64_t>(end - scheduled) > 0; scheduled += period) {
        sleep_until(scheduled);
        const auto id = next_id++;
        const auto side = id % 2 == 0 ? Side::buy : Side::sell;
        const auto send_ticks = tg::clock::now();
        const auto reply = send_order(coid, id, side);
        const auto reply_ticks = tg::clock::now();
        result.round_trip_ns.push_back(tg::clock::interval_ns(send_ticks, reply_ticks));
        result.send_late_ns.push_back(std::max(0.0, tg::clock::interval_ns(scheduled, send_ticks)));
        result.records.push_back({tg::clock::interval_ns(start, scheduled), result.send_late_ns.back(),
                                  result.round_trip_ns.back(), reply.served_priority, reply.verdict});
        if (static_cast<std::int64_t>(end - reply_ticks) > 0) {
            ++result.completed_in_window;
        }
        switch (static_cast<Verdict>(reply.verdict)) {
            case Verdict::accepted: ++result.accepted; break;
            case Verdict::rejected_kill_switch: ++result.rejected_kill; break;
            default: ++result.rejected_other; break;
        }
        result.gate_flags = reply.gate_flags;
        result.min_priority = std::min<int>(result.min_priority, reply.served_priority);
        result.max_priority = std::max<int>(result.max_priority, reply.served_priority);
    }
    return result;
}

// The operator: at `when`, engage the kill switch, prove an order is rejected, release it.
void run_operator(tg::clock::Ticks when, const Options& options, std::uint64_t probe_id, OperatorResult& out) {
    try {
        tg::rt::set_fifo_priority(options.operator_priority);
        tg::rt::pin_to_cpu(options.cpu);
        const int coid = open_gate();
        sleep_until(when);
        const auto kill_sent = tg::clock::now();
        send_pulse(coid, tg::ipc::KillPulseOffset);
        const auto probe_sent = tg::clock::now();
        const auto reply = send_order(coid, probe_id, Side::buy);
        const auto probe_done = tg::clock::now();
        send_pulse(coid, tg::ipc::ResumePulseOffset);
        name_close(coid);
        out.probe_rejected = reply.verdict == static_cast<std::uint32_t>(Verdict::rejected_kill_switch);
        out.kill_ns = out.probe_rejected ? tg::clock::interval_ns(kill_sent, reply.kill_engaged_ticks) : 0.0;
        out.probe_round_trip_ns = tg::clock::interval_ns(probe_sent, probe_done);
        out.probe_priority = reply.served_priority;
        out.ran = true;
    } catch (const std::exception& error) {
        out.error = error.what();
    }
}

// The medium-priority job: burn CPU until `end`, optionally in busy/idle bursts.
void run_load(tg::clock::Ticks end, const Options& options, std::atomic<bool>& failed,
              std::atomic<std::uint64_t>& spins) {
    try {
        tg::rt::set_fifo_priority(options.load_priority);
        tg::rt::pin_to_cpu(options.cpu);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "tg_inversion: load thread: %s\n", error.what());
        failed.store(true);
        return;
    }
    const bool bursts = options.load_busy_us > 0 && options.load_idle_us > 0;
    const auto busy = ticks_from_us(options.load_busy_us);
    std::uint64_t count = 0;
    while (static_cast<std::int64_t>(end - tg::clock::now()) > 0) {
        const auto burst_end = bursts ? tg::clock::now() + busy : end;
        while (static_cast<std::int64_t>(burst_end - tg::clock::now()) > 0 &&
               static_cast<std::int64_t>(end - tg::clock::now()) > 0) {
            ++count;
        }
        if (bursts) {
            sleep_until(tg::clock::now() + ticks_from_us(options.load_idle_us));
        }
    }
    spins.store(count);
}

void write_records(const std::string& path, const ClientResult& client) {
    std::FILE* file = std::fopen(path.c_str(), "w");
    if (file == nullptr) {
        throw std::runtime_error("cannot write " + path + ": " + std::strerror(errno));
    }
    std::fprintf(file, "scheduled_ns,send_late_ns,round_trip_ns,served_priority,verdict\n");
    for (const auto& record : client.records) {
        std::fprintf(file, "%.0f,%.0f,%.0f,%d,%s\n", record.scheduled_ns, record.send_late_ns, record.round_trip_ns,
                     record.served_priority, tg::risk::to_string(static_cast<Verdict>(record.verdict)));
    }
    if (std::fclose(file) != 0) {
        throw std::runtime_error("error closing " + path);
    }
}

void print_phase(const char* name, const ClientResult& client, const OperatorResult& op, double phase_ms) {
    std::printf("\n[%s] %.0f ms\n", name, phase_ms);
    std::printf("  %-26s %llu sent, %llu answered inside the phase\n", "orders",
                static_cast<unsigned long long>(client.round_trip_ns.size()),
                static_cast<unsigned long long>(client.completed_in_window));
    std::printf("  %-26s accepted=%llu kill_switch=%llu other=%llu\n", "verdicts",
                static_cast<unsigned long long>(client.accepted), static_cast<unsigned long long>(client.rejected_kill),
                static_cast<unsigned long long>(client.rejected_other));
    if ((client.gate_flags & tg::ipc::GateFlagReportsPriority) != 0) {
        std::printf("  %-26s %d..%d for orders, %d for the kill probe\n", "gate ran at priority",
                    client.min_priority, client.max_priority, op.probe_priority);
    }
    if (!client.round_trip_ns.empty()) {
        tg::metrics::print_summary("  order round trip", tg::metrics::summarize(client.round_trip_ns));
        tg::metrics::print_summary("  order sent late by", tg::metrics::summarize(client.send_late_ns));
    }
    if (!op.ran) {
        std::printf("  %-26s FAILED: %s\n", "kill trial", op.error.c_str());
    } else {
        std::printf("  %-26s %.0f ns (probe order %s, probe round trip %.0f ns)\n", "kill pulse -> engaged",
                    op.kill_ns, op.probe_rejected ? "rejected" : "NOT REJECTED", op.probe_round_trip_ns);
    }
}

}  // namespace

int main(int argc, char** argv) {
    try {
        Options options;
        for (int index = 1; index < argc; ++index) {
            const std::string_view arg = argv[index];
            const bool has_value = index + 1 < argc;
            if (arg == "--cpu" && has_value) {
                options.cpu = static_cast<unsigned>(parse_u64(argv[++index]));
            } else if (arg == "--period-us" && has_value) {
                options.period_us = parse_u64(argv[++index]);
            } else if (arg == "--baseline-ms" && has_value) {
                options.baseline_ms = parse_u64(argv[++index]);
            } else if (arg == "--load-ms" && has_value) {
                options.load_ms = parse_u64(argv[++index]);
            } else if (arg == "--load-busy-us" && has_value) {
                options.load_busy_us = parse_u64(argv[++index]);
            } else if (arg == "--load-idle-us" && has_value) {
                options.load_idle_us = parse_u64(argv[++index]);
            } else if (arg == "--client-priority" && has_value) {
                options.client_priority = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--load-priority" && has_value) {
                options.load_priority = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--operator-priority" && has_value) {
                options.operator_priority = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--samples" && has_value) {
                options.samples_prefix = argv[++index];
            } else if (arg == "--lock-memory") {
                options.lock_memory = true;
            } else {
                usage();
                return 2;
            }
        }
        if (options.period_us == 0 || options.baseline_ms == 0 || options.load_ms == 0) {
            throw std::invalid_argument("--period-us, --baseline-ms and --load-ms must be positive");
        }
        if ((options.load_busy_us == 0) != (options.load_idle_us == 0)) {
            throw std::invalid_argument("give both --load-busy-us and --load-idle-us, or neither");
        }
        if (!(options.operator_priority > options.client_priority && options.client_priority > options.load_priority)) {
            throw std::invalid_argument("priorities must be operator > client > load");
        }

        tg::rt::set_fifo_priority(options.client_priority);
        tg::rt::pin_to_cpu(options.cpu);
        if (options.lock_memory) {
            tg::rt::lock_memory();
        }
        const int coid = open_gate();

        std::printf("tg_inversion: cpu=%u priorities operator=%d client=%d load=%d; period=%llu us\n", options.cpu,
                    options.operator_priority, options.client_priority, options.load_priority,
                    static_cast<unsigned long long>(options.period_us));
        if (options.load_busy_us > 0) {
            std::printf("tg_inversion: load runs in bursts: %llu us busy, %llu us idle\n",
                        static_cast<unsigned long long>(options.load_busy_us),
                        static_cast<unsigned long long>(options.load_idle_us));
        } else {
            std::printf("tg_inversion: load runs continuously for the whole load phase\n");
        }
        std::printf("NOTE: timings depend on the machine; numbers from a virtual machine are not representative.\n");

        std::uint64_t next_id = 1;
        constexpr std::uint64_t ProbeIdBase = 1ULL << 62;
        // Warm-up: first contact with the gate, page faults, caches.
        for (int index = 0; index < 100; ++index) {
            send_order(coid, next_id, next_id % 2 == 0 ? Side::buy : Side::sell);
            ++next_id;
        }

        // Phase 1: no load.
        ClientResult baseline;
        OperatorResult baseline_op;
        {
            const auto start = tg::clock::now() + ticks_from_us(5'000);
            const auto end = start + ticks_from_us(options.baseline_ms * 1'000);
            std::thread op(run_operator, start + (end - start) / 2, std::cref(options), ProbeIdBase,
                           std::ref(baseline_op));
            baseline = run_client(coid, start, end, options, next_id);
            op.join();
        }

        // Phase 2: the load thread runs for the whole phase.
        ClientResult loaded;
        OperatorResult loaded_op;
        std::atomic<bool> load_failed{false};
        std::atomic<std::uint64_t> load_spins{0};
        {
            const auto start = tg::clock::now() + ticks_from_us(5'000);
            const auto end = start + ticks_from_us(options.load_ms * 1'000);
            std::thread load(run_load, end, std::cref(options), std::ref(load_failed), std::ref(load_spins));
            std::thread op(run_operator, start + (end - start) / 2, std::cref(options), ProbeIdBase + 1,
                           std::ref(loaded_op));
            loaded = run_client(coid, start, end, options, next_id);
            op.join();
            load.join();
        }
        name_close(coid);
        if (load_failed.load()) {
            return 1;
        }

        if (!options.samples_prefix.empty()) {
            write_records(options.samples_prefix + "_noload.csv", baseline);
            write_records(options.samples_prefix + "_load.csv", loaded);
        }
        const bool fixed = (loaded.gate_flags & tg::ipc::GateFlagFixedPriority) != 0;
        std::printf("\ngate channel: priority inheritance %s\n", fixed ? "OFF (_NTO_CHF_FIXED_PRIORITY)" : "ON");
        print_phase("no load", baseline, baseline_op, static_cast<double>(options.baseline_ms));
        print_phase("with load", loaded, loaded_op, static_cast<double>(options.load_ms));

        const double worst_ms = loaded.round_trip_ns.empty()
                                    ? 0.0
                                    : *std::max_element(loaded.round_trip_ns.begin(), loaded.round_trip_ns.end()) / 1e6;
        std::printf("\nRESULT inheritance=%s orders_answered_during_load=%llu/%llu worst_round_trip_ms=%.3f "
                    "kill_engaged_ms=%.3f\n",
                    fixed ? "off" : "on", static_cast<unsigned long long>(loaded.completed_in_window),
                    static_cast<unsigned long long>(loaded.round_trip_ns.size()), worst_ms, loaded_op.kill_ns / 1e6);
        const bool ok = baseline_op.ran && loaded_op.ran && baseline_op.probe_rejected && loaded_op.probe_rejected;
        std::printf("%s\n", ok ? "KILL SWITCH CHECKS OK" : "KILL SWITCH CHECKS FAILED");
        return ok ? 0 : 1;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "tg_inversion: %s\n", error.what());
        return 1;
    }
}
