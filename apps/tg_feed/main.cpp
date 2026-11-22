// tg_feed: market-data replay at a fixed rate into shared memory.
// Event i is due at start + i * period ("intended time"); the feed busy-waits
// until then and publishes a reference to the event through the SPSC ring. The
// consumer measures latency from the intended time, so a slow moment anywhere in
// the pipeline shows up in the numbers instead of silently delaying later events
// (no coordinated omission).

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "tickguard/ipc/feed_segment.hpp"
#include "tickguard/ipc/shared_memory.hpp"
#include "tickguard/metrics/percentiles.hpp"
#include "tickguard/replay/l2_format.hpp"
#include "tickguard/replay/l2_reader.hpp"
#include "tickguard/rt/realtime.hpp"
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

}  // namespace

int main(int argc, char** argv) {
    try {
        std::string recording_path;
        std::uint64_t rate = 20'000;
        std::uint64_t timeout_s = 60;
        int priority = 0;
        int cpu = -1;
        for (int index = 1; index < argc; ++index) {
            const std::string_view arg = argv[index];
            const bool has_value = index + 1 < argc;
            if (arg == "--recording" && has_value) {
                recording_path = argv[++index];
            } else if (arg == "--rate" && has_value) {
                rate = parse_u64(argv[++index]);
            } else if (arg == "--priority" && has_value) {
                priority = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--cpu" && has_value) {
                cpu = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--timeout-s" && has_value) {
                timeout_s = parse_u64(argv[++index]);
            } else {
                recording_path.clear();
                break;
            }
        }
        if (recording_path.empty() || rate == 0) {
            std::fprintf(stderr, "usage: tg_feed --recording REC.l2bin [--rate EVENTS_PER_S] [--priority N] [--cpu N] [--timeout-s N]\n");
            return 2;
        }

        const auto recording = tg::l2::binary::read_file(recording_path);
        if (!tg::l2::binary::validate_buffer(recording)) {
            throw std::runtime_error("Recording failed validation.");
        }
        const auto offsets = tg::l2::binary::event_offsets(recording);

        auto memory = tg::ipc::SharedMemory::create(tg::ipc::FeedSegmentName,
                                                    tg::ipc::FeedSegment::total_size(recording.size()));
        auto* segment = tg::ipc::FeedSegment::create_in(memory.data());
        segment->control.recording_size = recording.size();
        segment->control.event_count = offsets.size();
        segment->control.period_ns = 1'000'000'000ULL / rate;
        std::memcpy(segment->recording().data(), recording.data(), recording.size());
        segment->control.magic.store(tg::ipc::FeedMagic, std::memory_order_release);
        std::printf("tg_feed: %zu events in %s, %llu events/s; waiting for tg_strategy...\n", offsets.size(),
                    tg::ipc::FeedSegmentName, static_cast<unsigned long long>(rate));
        std::fflush(stdout);

        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_s);
        while (segment->control.consumer_ready.load(std::memory_order_acquire) == 0) {
            if (std::chrono::steady_clock::now() > give_up) {
                throw std::runtime_error("No consumer attached within the timeout.");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (cpu >= 0) {
            tg::rt::pin_to_cpu(static_cast<unsigned>(cpu));
        }
        if (priority > 0) {
            tg::rt::set_fifo_priority(priority);
        }

        const double ticks_per_ns = static_cast<double>(tg::clock::ticks_per_second()) / 1e9;
        const std::uint64_t start = tg::clock::now() + static_cast<std::uint64_t>(1'000'000.0 * ticks_per_ns);
        std::vector<double> lateness_ns;
        lateness_ns.reserve(offsets.size());
        std::uint64_t full_spins = 0;

        for (std::size_t sequence = 0; sequence < offsets.size(); ++sequence) {
            const auto intended =
                start + static_cast<std::uint64_t>(static_cast<double>(sequence) *
                                                   static_cast<double>(segment->control.period_ns) * ticks_per_ns);
            while (tg::clock::now() < intended) {
                // busy-wait: sleeping would add the scheduler's wake-up latency
            }
            tg::ipc::FeedEntry entry{sequence, offsets[sequence], intended, tg::clock::now()};
            while (!segment->ring.push(entry)) {
                ++full_spins;
                entry.published_ticks = tg::clock::now();
            }
            lateness_ns.push_back(tg::clock::interval_ns(intended, entry.published_ticks));
        }
        segment->control.producer_done.store(1, std::memory_order_release);

        while (segment->control.consumer_done.load(std::memory_order_acquire) == 0 &&
               std::chrono::steady_clock::now() < give_up + std::chrono::seconds(timeout_s)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::printf("tg_feed: published %zu events; ring-full spins %llu\n", offsets.size(),
                    static_cast<unsigned long long>(full_spins));
        tg::metrics::print_summary("feed lateness (publish-intended)", tg::metrics::summarize(lateness_ns));
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "tg_feed: %s\n", error.what());
        return 1;
    }
}
