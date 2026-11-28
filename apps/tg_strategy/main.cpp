// tg_strategy: the tick-to-trade loop.
//   shared-memory ring (from tg_feed) -> decode event in place -> order book ->
//   features -> fixed-point model under a deadline (fallback rule if late) ->
//   order -> risk gate (separate QNX process, or inline) -> position.
// Every latency is measured from the event's intended time.

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tickguard/ipc/feed_segment.hpp"
#include "tickguard/ipc/gate_client.hpp"
#include "tickguard/ipc/shared_memory.hpp"
#include "tickguard/ipc/model_client.hpp"
#include "tickguard/metrics/percentiles.hpp"
#include "tickguard/metrics/sample_file.hpp"
#include "tickguard/replay/l2_format.hpp"
#include "tickguard/replay/l2_reader.hpp"
#include "tickguard/rt/realtime.hpp"
#include "tickguard/strategy/strategy.hpp"
#include "tickguard/time/clock.hpp"

namespace {

std::uint64_t parse_u64(const char* text) {
    char* end = nullptr;
    const auto value = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0') {
        throw std::invalid_argument(std::string("not a number: ") + text);
    }
    return value;
}

// 1234567 -> "1,234,567"
std::string with_commas(std::uint64_t value) {
    std::string digits = std::to_string(value);
    for (auto at = static_cast<std::ptrdiff_t>(digits.size()) - 3; at > 0; at -= 3) {
        digits.insert(static_cast<std::size_t>(at), ",");
    }
    return digits;
}

struct ModelHook {
    tg::strategy::RemoteModel call{nullptr};  // nullptr: built-in model
    void* context{nullptr};
    void (*idle)(void*){nullptr};             // called while no events are waiting
    std::uint64_t (*reconnects)(void*){nullptr};
    const char* name{"built-in"};
};

template <typename Gate>
int run(Gate& gate, tg::ipc::FeedSegment& segment, std::uint64_t budget_ns, const char* gate_name,
        const std::string& samples_prefix, const ModelHook& hook, const tg::strategy::Config& config,
        std::uint64_t progress_ms) {
    const std::span<const std::byte> recording = segment.recording();
    const auto event_count = segment.control.event_count;
    const double ticks_per_ns = static_cast<double>(tg::clock::ticks_per_second()) / 1e9;
    const auto budget_ticks = static_cast<std::uint64_t>(static_cast<double>(budget_ns) * ticks_per_ns);

    tg::strategy::Strategy strategy(config);
    if (hook.call != nullptr) {
        strategy.set_remote(hook.call, hook.context);
    }
    std::uint64_t late_decisions = 0;  // event arrived in time, decision came after the deadline
    std::uint64_t late_arrivals = 0;   // event already past its deadline when it arrived
    double worst_overrun_ns = 0;
    auto worst_overrun_source = tg::strategy::DecisionSource::model;
    std::uint64_t verdicts[tg::risk::VerdictCount] = {};
    tg::l2::binary::Event event;
    event.snapshot.bids.reserve(4096);
    event.snapshot.asks.reserve(4096);
    event.depth.bids.reserve(64);
    event.depth.asks.reserve(64);
    std::vector<double> delivery_ns;
    std::vector<double> decision_ns;
    std::vector<double> order_ns;
    delivery_ns.reserve(event_count);
    decision_ns.reserve(event_count);
    order_ns.reserve(event_count);

    tg::ipc::FeedEntry batch[64];
    tg::risk::Order order;
    std::uint64_t processed = 0;
    std::uint64_t earlier_than_intended = 0;  // cross-CPU clock skew made received < intended

    // --progress-ms: a running tally for watching a run live (counts only, no latencies).
    const auto progress_ticks =
        static_cast<std::uint64_t>(static_cast<double>(progress_ms) * 1e6 * ticks_per_ns);
    const auto started = tg::clock::now();
    auto next_progress = started + progress_ticks;
    const auto report_progress = [&] {
        if (progress_ticks == 0) {
            return;
        }
        const auto now = tg::clock::now();
        if (static_cast<std::int64_t>(now - next_progress) < 0) {
            return;
        }
        next_progress += progress_ticks;
        const auto& s = strategy.stats();
        std::uint64_t stopped = 0;
        for (std::size_t index = 0; index < tg::risk::VerdictCount; ++index) {
            stopped += index == static_cast<std::size_t>(tg::risk::Verdict::accepted) ? 0 : verdicts[index];
        }
        std::printf("[%5.1f s] %s decisions | model %s | fallback %s", tg::clock::interval_ns(started, now) / 1e9,
                    with_commas(s.decisions).c_str(), with_commas(s.model_complete).c_str(),
                    with_commas(s.decisions - s.model_complete).c_str());
        if (hook.call != nullptr) {
            std::printf(" (benched %s, timeout %s, down %s, impossible %s) | reconnects %llu",
                        with_commas(s.remote_benched).c_str(), with_commas(s.remote_timeout).c_str(),
                        with_commas(s.remote_down).c_str(), with_commas(s.remote_invalid).c_str(),
                        static_cast<unsigned long long>(hook.reconnects != nullptr ? hook.reconnects(hook.context) : 0));
        }
        std::printf(" | gate stopped %s\n", with_commas(stopped).c_str());
        std::fflush(stdout);
    };

    segment.control.consumer_ready.store(1, std::memory_order_release);
    while (true) {
        const std::size_t count = segment.ring.consume_batch(batch, 64);
        if (count == 0) {
            if (hook.idle != nullptr) {
                hook.idle(hook.context);
            }
            report_progress();
            if (segment.control.producer_done.load(std::memory_order_acquire) != 0 &&
                segment.ring.size_approx() == 0) {
                break;
            }
            continue;  // busy-poll: the strategy owns its core
        }
        for (std::size_t index = 0; index < count; ++index) {
            const auto& entry = batch[index];
            const auto received = tg::clock::now();
            tg::l2::binary::decode_event(recording, entry.offset, event);
            const auto decisions_before = strategy.stats().decisions;
            const std::uint64_t deadline = budget_ticks == 0 ? 0 : entry.intended_ticks + budget_ticks;
            const bool send = strategy.on_event(event, entry.sequence, deadline, order);
            const auto decided = tg::clock::now();
            const double delivery = tg::clock::interval_ns(entry.intended_ticks, received);
            delivery_ns.push_back(delivery);
            earlier_than_intended += delivery < 0 ? 1 : 0;
            if (strategy.stats().decisions != decisions_before) {
                decision_ns.push_back(tg::clock::interval_ns(entry.intended_ticks, decided));
                if (deadline != 0 && static_cast<std::int64_t>(received - deadline) > 0) {
                    ++late_arrivals;
                } else if (deadline != 0 && static_cast<std::int64_t>(decided - deadline) > 0) {
                    ++late_decisions;
                    const double overrun = tg::clock::interval_ns(deadline, decided);
                    if (overrun > worst_overrun_ns) {
                        worst_overrun_ns = overrun;
                        worst_overrun_source = strategy.last_source();
                    }
                }
            }
            if (send) {
                const auto verdict = gate.submit(order);
                const auto acknowledged = tg::clock::now();
                strategy.on_order_result(order, verdict);
                ++verdicts[static_cast<std::size_t>(verdict)];
                order_ns.push_back(tg::clock::interval_ns(entry.intended_ticks, acknowledged));
            }
            ++processed;
        }
        report_progress();
    }
    segment.control.consumer_done.store(1, std::memory_order_release);

    const auto& stats = strategy.stats();
    std::printf("tg_strategy: gate=%s model=%s budget=%s\n", gate_name, hook.name,
                budget_ns == 0 ? "none (logic mode)" : (std::to_string(budget_ns) + " ns").c_str());
    std::printf("events=%llu depth=%llu decisions=%llu model=%llu fallback_before_l1=%llu fallback_before_l2=%llu\n",
                static_cast<unsigned long long>(processed), static_cast<unsigned long long>(stats.depth_events),
                static_cast<unsigned long long>(stats.decisions), static_cast<unsigned long long>(stats.model_complete),
                static_cast<unsigned long long>(stats.fallback_before_layer1),
                static_cast<unsigned long long>(stats.fallback_before_layer2));
    std::printf("orders=%llu accepted=%llu rejected=%llu final_position=%lld\n",
                static_cast<unsigned long long>(stats.orders), static_cast<unsigned long long>(stats.accepted),
                static_cast<unsigned long long>(stats.rejected), static_cast<long long>(strategy.position()));
    if (hook.call != nullptr) {
        std::printf("remote model: answered=%llu timeout=%llu benched=%llu down=%llu invalid=%llu reconnects=%llu "
                    "probations=%llu\n",
                    static_cast<unsigned long long>(stats.model_complete),
                    static_cast<unsigned long long>(stats.remote_timeout),
                    static_cast<unsigned long long>(stats.remote_benched),
                    static_cast<unsigned long long>(stats.remote_down),
                    static_cast<unsigned long long>(stats.remote_invalid),
                    static_cast<unsigned long long>(hook.reconnects != nullptr ? hook.reconnects(hook.context) : 0),
                    static_cast<unsigned long long>(stats.benchings));
    }
    std::printf("gate verdicts:");
    for (std::size_t index = 0; index < tg::risk::VerdictCount; ++index) {
        std::printf(" %s=%llu", tg::risk::to_string(static_cast<tg::risk::Verdict>(index)),
                    static_cast<unsigned long long>(verdicts[index]));
    }
    std::printf("\n");
    if (budget_ns != 0) {
        std::printf("late decisions: %llu of %llu (worst overrun %.0f ns, decided by %s); "
                    "events that arrived after their deadline: %llu\n",
                    static_cast<unsigned long long>(late_decisions), static_cast<unsigned long long>(stats.decisions),
                    worst_overrun_ns, late_decisions != 0 ? tg::strategy::to_string(worst_overrun_source) : "-",
                    static_cast<unsigned long long>(late_arrivals));
    }
    std::printf("decision_hash=%016llx%s\n", static_cast<unsigned long long>(stats.decision_hash),
                budget_ns == 0 ? " (reproducible: logic mode)" : " (timing-dependent: deadline on)");
    std::printf("NOTE: latencies are from each event's intended time; virtual-machine numbers are not representative.\n");
    std::printf("cross-CPU clock skew: %llu of %llu events read as received before their intended time\n",
                static_cast<unsigned long long>(earlier_than_intended), static_cast<unsigned long long>(processed));
    if (!delivery_ns.empty()) {
        tg::metrics::print_summary("intended -> received", tg::metrics::summarize(delivery_ns));
    }
    if (!decision_ns.empty()) {
        tg::metrics::print_summary("intended -> decision", tg::metrics::summarize(decision_ns));
    }
    if (!order_ns.empty()) {
        tg::metrics::print_summary("intended -> gate ack", tg::metrics::summarize(order_ns));
    }
    if (!samples_prefix.empty()) {
        tg::metrics::write_samples(samples_prefix + "_received.txt", delivery_ns);
        tg::metrics::write_samples(samples_prefix + "_decision.txt", decision_ns);
        tg::metrics::write_samples(samples_prefix + "_gate_ack.txt", order_ns);
    }
    return processed == event_count ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    try {
#if defined(__QNX__)
        std::string gate_kind = "qnx";
#else
        std::string gate_kind = "inline";
#endif
        std::uint64_t budget_ns = 0;
        std::uint64_t timeout_s = 60;
        int priority = 0;
        bool lock_memory = false;
        int cpu = -1;
        std::string samples_prefix;
        std::string model_kind = "inline";
        std::uint64_t timer_tolerance_ns = 0;
        std::uint64_t guard_ns = 2'000;
        std::uint64_t progress_ms = 0;
        tg::strategy::Config config;
        for (int index = 1; index < argc; ++index) {
            const std::string_view arg = argv[index];
            const bool has_value = index + 1 < argc;
            if (arg == "--gate" && has_value) {
                gate_kind = argv[++index];
            } else if (arg == "--budget-ns" && has_value) {
                budget_ns = parse_u64(argv[++index]);
            } else if (arg == "--priority" && has_value) {
                priority = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--timeout-s" && has_value) {
                timeout_s = parse_u64(argv[++index]);
            } else if (arg == "--cpu" && has_value) {
                cpu = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--samples" && has_value) {
                samples_prefix = argv[++index];
            } else if (arg == "--model" && has_value) {
                model_kind = argv[++index];
            } else if (arg == "--timer-tolerance-ns" && has_value) {
                timer_tolerance_ns = parse_u64(argv[++index]);
            } else if (arg == "--guard-ns" && has_value) {
                guard_ns = parse_u64(argv[++index]);
            } else if (arg == "--probation-us" && has_value) {
                config.probation_ns = parse_u64(argv[++index]) * 1'000;
            } else if (arg == "--progress-ms" && has_value) {
                progress_ms = parse_u64(argv[++index]);
            } else if (arg == "--lock-memory") {
                lock_memory = true;
            } else {
                std::fprintf(stderr,
                             "usage: tg_strategy [--gate qnx|inline] [--budget-ns N (0 = no deadline)]\n"
                             "                   [--model inline|remote] [--timer-tolerance-ns N] [--guard-ns N]\n"
                             "                   [--probation-us N (bench a model that missed a deadline; 0 = off)]\n"
                             "                   [--priority N] [--cpu N] [--lock-memory] [--timeout-s N]\n"
                             "                   [--progress-ms N (print a running tally of decisions)]\n"
                             "                   [--samples PREFIX (writes PREFIX_{received,decision,gate_ack}.txt)]\n");
                return 2;
            }
        }

        // Attach to the feed's segment (it may not exist yet).
        tg::ipc::SharedMemory memory;
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s);
        tg::ipc::FeedSegment* segment = nullptr;
        while (segment == nullptr) {
            if (!memory.valid()) {
                memory = tg::ipc::SharedMemory::open(tg::ipc::FeedSegmentName);
            }
            if (memory.valid() && memory.size() >= sizeof(tg::ipc::FeedSegment)) {
                auto* candidate = tg::ipc::FeedSegment::view(memory.data());
                if (candidate->control.magic.load(std::memory_order_acquire) == tg::ipc::FeedMagic) {
                    segment = candidate;
                    break;
                }
            }
            if (std::chrono::steady_clock::now() > give_up) {
                throw std::runtime_error("Feed segment did not appear within the timeout (start tg_feed).");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (!tg::l2::binary::validate_buffer(segment->recording())) {  // once, before the hot loop
            throw std::runtime_error("Shared recording failed validation.");
        }
        if (lock_memory) {
            tg::rt::lock_memory();
        }
        if (cpu >= 0) {
            tg::rt::pin_to_cpu(static_cast<unsigned>(cpu));
        }
        if (priority > 0) {
            tg::rt::set_fifo_priority(priority);
        }

        ModelHook hook;
#if defined(__QNX__)
        tg::ipc::RemoteModelClient::Options model_options;
        model_options.guard_ns = guard_ns;
        model_options.timer_tolerance_ns = timer_tolerance_ns;
        tg::ipc::RemoteModelClient remote(model_options);
        if (model_kind == "remote") {
            remote.maintain();
            if (!remote.connected()) {
                throw std::runtime_error("cannot reach tg_model (is it running?)");
            }
            hook.call = &tg::ipc::RemoteModelClient::call;
            hook.context = &remote;
            hook.idle = [](void* self) { static_cast<tg::ipc::RemoteModelClient*>(self)->maintain(); };
            hook.reconnects = [](void* self) { return static_cast<tg::ipc::RemoteModelClient*>(self)->reconnects() - 1; };
            hook.name = timer_tolerance_ns != 0 ? "remote (tg_model, high-resolution timeout)" : "remote (tg_model)";
        }
#else
        (void)timer_tolerance_ns;
        (void)guard_ns;
#endif
        if (model_kind != "inline" && hook.call == nullptr) {
            throw std::invalid_argument("unknown or unsupported --model " + model_kind);
        }
        if (gate_kind == "inline") {
            tg::ipc::InlineGate gate;
            return run(gate, *segment, budget_ns, "inline", samples_prefix, hook, config, progress_ms);
        }
#if defined(__QNX__)
        if (gate_kind == "qnx") {
            tg::ipc::QnxGate gate;
            const int rc =
                run(gate, *segment, budget_ns, "qnx (tg_gate via MsgSend)", samples_prefix, hook, config, progress_ms);
            if (hook.call != nullptr) {
                std::printf("remote model reconnect attempts that failed: %llu (last error: %s); "
                            "longest outage %.0f ns\n",
                            static_cast<unsigned long long>(remote.failed_reconnects()),
                            remote.last_errno() != 0 ? std::strerror(remote.last_errno()) : "none",
                            remote.longest_outage_ns());
            }
            return rc;
        }
#endif
        throw std::invalid_argument("unknown --gate " + gate_kind);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "tg_strategy: %s\n", error.what());
        return 1;
    }
}
