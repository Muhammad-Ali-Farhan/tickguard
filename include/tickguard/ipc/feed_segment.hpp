// Layout of the market-data segment shared by tg_feed (producer) and tg_strategy
// (consumer): a control block, an SPSC ring of event references, and the whole
// recording. Only 32-byte references travel through the ring; the strategy decodes
// each event in place from the shared recording (zero copy).

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <span>

#include "tickguard/ipc/spsc_ring.hpp"

namespace tg::ipc {

inline constexpr const char* FeedSegmentName = "/tickguard_feed";
inline constexpr std::uint64_t FeedMagic = 0x5447'4645'4544'0001ULL;  // "TGFEED" v1

struct FeedEntry {
    std::uint64_t sequence{0};        // event index in the recording
    std::uint64_t offset{0};          // byte offset of the event inside the recording
    std::uint64_t intended_ticks{0};  // when the event should have been delivered
    std::uint64_t published_ticks{0}; // when the feed actually pushed it
};
static_assert(sizeof(FeedEntry) == 32);

using FeedRing = SpscRing<FeedEntry, 1U << 16>;

struct FeedControl {
    std::atomic<std::uint64_t> magic{0};       // written last by the producer: segment is ready
    std::atomic<std::uint32_t> consumer_ready{0};
    std::atomic<std::uint32_t> producer_done{0};
    std::atomic<std::uint32_t> consumer_done{0};
    std::uint32_t reserved{0};
    std::uint64_t recording_size{0};
    std::uint64_t event_count{0};
    std::uint64_t period_ns{0};
};

struct FeedSegment {
    FeedControl control;
    FeedRing ring;
    // The recording follows immediately (64-byte aligned).

    static constexpr std::size_t recording_offset() noexcept {
        return (sizeof(FeedSegment) + 63) & ~static_cast<std::size_t>(63);
    }
    static constexpr std::size_t total_size(std::size_t recording_size) noexcept {
        return recording_offset() + recording_size;
    }

    std::span<std::byte> recording() noexcept {
        return {reinterpret_cast<std::byte*>(this) + recording_offset(), control.recording_size};
    }

    // Construct a fresh segment in mapped memory.
    static FeedSegment* create_in(std::byte* memory) { return new (memory) FeedSegment(); }
    // View an existing segment (constructed by the producer).
    static FeedSegment* view(std::byte* memory) noexcept { return std::launder(reinterpret_cast<FeedSegment*>(memory)); }
};

}  // namespace tg::ipc
