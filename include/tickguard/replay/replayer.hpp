// Deterministic L2 replay with checkpoint verification.
// Event rules match the Market Systems Workstation replay verifier
// (market_engine/cli/verify_l2_replay.py):
//   boundary -> clear the book
//   snapshot -> install it
//   depth    -> skip if stale; an unmarked sequence gap is an error; else apply
//   trade    -> no book change

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>

#include "tickguard/book/l2_order_book.hpp"
#include "tickguard/replay/l2_format.hpp"
#include "tickguard/replay/l2_reader.hpp"

namespace tg::l2 {

struct ReplayStats {
    std::uint64_t events{0};
    std::uint64_t snapshots{0};
    std::uint64_t depth_updates{0};
    std::uint64_t stale_skipped{0};
    std::uint64_t trades{0};
    std::uint64_t boundaries{0};
    std::uint64_t checkpoints_verified{0};
    std::uint64_t final_update_id{0};
    std::uint64_t final_state_hash{0};
};

class Replayer {
public:
    explicit Replayer(std::size_t reserve_levels_per_side = 4096) {
        book_.reserve(reserve_levels_per_side);
    }

    void apply(const binary::Event& event) {
        ++stats_.events;
        switch (event.type) {
        case binary::EventType::boundary:
            book_.clear();
            ++stats_.boundaries;
            break;
        case binary::EventType::snapshot:
            book_.install_snapshot(event.snapshot);
            ++stats_.snapshots;
            break;
        case binary::EventType::depth:
            if (event.depth.final_update_id <= book_.last_update_id()) {
                ++stats_.stale_skipped;
                break;
            }
            if (event.depth.first_update_id > book_.last_update_id() + 1) {
                throw std::runtime_error("Unmarked depth sequence gap at event " +
                                         std::to_string(stats_.events) + ".");
            }
            book_.apply(event.depth);
            ++stats_.depth_updates;
            break;
        case binary::EventType::trade:
            ++stats_.trades;
            break;
        }
    }

    [[nodiscard]] const FlatOrderBook& book() const noexcept { return book_; }
    [[nodiscard]] const ReplayStats& stats() const noexcept { return stats_; }

private:
    FlatOrderBook book_;
    ReplayStats stats_;
};

// Replay a whole recording and require every checkpoint to match exactly.
inline ReplayStats replay_and_verify(std::span<const std::byte> recording,
                                     std::span<const binary::CheckpointRecord> checkpoints) {
    binary::EventCursor cursor(recording);
    binary::Event event;
    Replayer replayer;
    std::size_t next_checkpoint = 0;
    while (cursor.next(event)) {
        replayer.apply(event);
        if (next_checkpoint < checkpoints.size() &&
            checkpoints[next_checkpoint].event_index == cursor.consumed()) {
            const auto& expected = checkpoints[next_checkpoint];
            const auto& book = replayer.book();
            if (expected.update_id != book.last_update_id() ||
                expected.state_hash != book.state_hash()) {
                throw std::runtime_error("Checkpoint mismatch after event " +
                                         std::to_string(expected.event_index) + ".");
            }
            ++next_checkpoint;
        }
    }
    if (next_checkpoint != checkpoints.size()) {
        throw std::runtime_error("Checkpoint refers to an event beyond the end of the recording.");
    }
    ReplayStats stats = replayer.stats();
    stats.checkpoints_verified = next_checkpoint;
    stats.final_update_id = replayer.book().last_update_id();
    stats.final_state_hash = replayer.book().state_hash();
    return stats;
}

}  // namespace tg::l2
