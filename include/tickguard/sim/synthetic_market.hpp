// Deterministic synthetic Level-2 market generator.
// Produces a recording in the same binary format as a live capture, so the whole
// pipeline can be reproduced from a seed without redistributing exchange data.
// Determinism: integer-only arithmetic and a self-contained PRNG (no std::
// distributions, which are implementation-defined), so every platform and
// standard library produces identical bytes for the same configuration.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>
#include <vector>

#include "tickguard/book/l2_order_book.hpp"
#include "tickguard/book/l2_types.hpp"
#include "tickguard/replay/l2_format.hpp"
#include "tickguard/replay/l2_writer.hpp"

namespace tg::sim {

// SplitMix64: small, fast, fully specified 64-bit generator.
class SplitMix64 {
public:
    explicit SplitMix64(std::uint64_t seed) noexcept : state_(seed) {}

    std::uint64_t next() noexcept {
        std::uint64_t z = (state_ += 0x9E37'79B9'7F4A'7C15ULL);
        z = (z ^ (z >> 30U)) * 0xBF58'476D'1CE4'E5B9ULL;
        z = (z ^ (z >> 27U)) * 0x94D0'49BB'1331'11EBULL;
        return z ^ (z >> 31U);
    }

    // Uniform in [0, bound). The modulo bias is negligible for the small bounds used here
    // and, more importantly, identical on every platform.
    std::uint64_t below(std::uint64_t bound) noexcept { return next() % bound; }

private:
    std::uint64_t state_;
};

struct SyntheticConfig {
    std::uint64_t seed{42};
    std::uint64_t events{100'000};             // total events written, all types included
    std::uint64_t checkpoint_interval{1'000};  // checkpoint every N events (plus a final one)
    std::uint64_t gap_interval{25'000};        // simulated gap + resnapshot every N events; 0 = never
    std::size_t snapshot_levels{100};          // levels per side in the opening snapshot
    std::size_t min_levels{20};                // never delete below this many levels per side
    std::size_t max_levels{400};               // trim the far end of a side above this
    std::uint64_t signal_strength_permille{300};  // imbalance -> direction tilt; 0 = pure noise, max 500
};

class SyntheticMarket {
public:
    static constexpr std::int64_t Tick = 1'000'000;          // 0.01 at 1e8 price scale
    static constexpr std::uint64_t Lot = 1'000;              // 0.00001 at 1e8 quantity scale
    static constexpr std::int64_t StartBid = 6'000'000'000'000;  // 60000.00
    static constexpr std::uint64_t StartTimeNs = 1'767'225'600'000'000'000ULL;  // 2026-01-01T00:00:00Z

    explicit SyntheticMarket(const SyntheticConfig& config)
        : config_(config), rng_(config.seed), encoder_("BTCUSDT", StartTimeNs) {
        if (config_.events < 2 || config_.checkpoint_interval == 0 || config_.min_levels == 0 ||
            config_.snapshot_levels < config_.min_levels || config_.max_levels <= config_.min_levels ||
            config_.signal_strength_permille > 500) {
            throw std::invalid_argument("Invalid synthetic market configuration.");
        }
        book_.reserve(config_.max_levels + 8);
    }

    // Generate the full recording. Call once.
    const l2::binary::RecordingEncoder& generate() {
        now_ns_ = StartTimeNs;
        update_id_ = 1'000'000'000ULL + rng_.below(1'000'000);
        emit_boundary(l2::binary::BoundaryReason::connection_start);
        emit_snapshot(opening_snapshot());

        while (encoder_.event_count() < config_.events) {
            if (config_.gap_interval != 0 && encoder_.event_count() % config_.gap_interval == 0 &&
                config_.events - encoder_.event_count() >= 2) {
                simulate_gap_recovery();
                continue;
            }
            if (rng_.below(100) < 20) {
                emit_trade();
            } else {
                emit_depth();
            }
        }
        if (encoder_.last_checkpoint_index() != encoder_.event_count()) {
            encoder_.checkpoint(book_.last_update_id(), book_.state_hash());
        }
        return encoder_;
    }

private:
    SyntheticConfig config_;
    SplitMix64 rng_;
    l2::binary::RecordingEncoder encoder_;
    l2::FlatOrderBook book_;   // mirrors exactly what a replayer will reconstruct
    std::uint64_t now_ns_{0};
    std::uint64_t update_id_{0};
    std::uint64_t trade_id_{5'000'000};
    std::uint64_t burst_left_{0};
    l2::DepthUpdate depth_;    // reused per event
    l2::DepthUpdate single_;   // one-level update applied to book_

    std::uint64_t random_quantity() noexcept { return (1 + rng_.below(50'000)) * Lot; }

    // Inter-arrival time: mostly 0.05-2 ms, with occasional bursts of 2-20 us gaps.
    void advance_clock() noexcept {
        if (burst_left_ == 0 && rng_.below(500) == 0) {
            burst_left_ = 100 + rng_.below(400);
        }
        if (burst_left_ > 0) {
            --burst_left_;
            now_ns_ += 2'000 + rng_.below(18'000);
        } else {
            now_ns_ += 50'000 + rng_.below(1'950'000);
        }
    }

    [[nodiscard]] std::uint64_t exchange_time_ms() const noexcept { return (now_ns_ - 3'000'000) / 1'000'000; }

    void after_event() {
        if (encoder_.event_count() % config_.checkpoint_interval == 0) {
            encoder_.checkpoint(book_.last_update_id(), book_.state_hash());
        }
    }

    l2::Snapshot opening_snapshot() {
        l2::Snapshot snapshot;
        for (std::size_t index = 0; snapshot.bids.size() < config_.snapshot_levels; ++index) {
            if (index > 0 && rng_.below(4) == 0) {
                continue;  // leave occasional empty price levels
            }
            snapshot.bids.push_back({StartBid - static_cast<std::int64_t>(index) * Tick, random_quantity()});
        }
        for (std::size_t index = 0; snapshot.asks.size() < config_.snapshot_levels; ++index) {
            if (index > 0 && rng_.below(4) == 0) {
                continue;
            }
            snapshot.asks.push_back({StartBid + Tick + static_cast<std::int64_t>(index) * Tick, random_quantity()});
        }
        return snapshot;
    }

    void emit_boundary(l2::binary::BoundaryReason reason) {
        advance_clock();
        book_.clear();
        encoder_.boundary(reason, now_ns_);
        after_event();
    }

    void emit_snapshot(l2::Snapshot snapshot) {
        advance_clock();
        snapshot.receipt_timestamp_ns = now_ns_;
        snapshot.last_update_id = update_id_;
        book_.install_snapshot(snapshot);
        encoder_.snapshot(snapshot);
        after_event();
    }

    // A sequence gap as a live recorder would see it: boundary, jump in update IDs,
    // then a fresh snapshot of the (unchanged) book.
    void simulate_gap_recovery() {
        l2::Snapshot snapshot;
        snapshot.bids = book_.all_bids();
        snapshot.asks = book_.all_asks();
        emit_boundary(l2::binary::BoundaryReason::sequence_gap);
        update_id_ += 1 + rng_.below(5'000);
        emit_snapshot(std::move(snapshot));
    }

    void emit_trade() {
        advance_clock();
        const bool at_bid = rng_.below(2) == 0;
        l2::Trade trade;
        trade.receipt_timestamp_ns = now_ns_;
        trade.event_time_ms = exchange_time_ms();
        trade.aggregate_trade_id = ++trade_id_;
        trade.price = at_bid ? book_.best_bid().price : book_.best_ask().price;
        trade.quantity = (1 + rng_.below(5'000)) * Lot;
        trade.buyer_is_maker = at_bid;  // a sell order hit the resting bid
        encoder_.trade(trade);
        after_event();
    }

    // Apply one level change to book_ immediately so later changes in the same
    // event are chosen against the up-to-date book, and record it in depth_.
    void change(bool bid_side, l2::Level level) {
        single_.bids.clear();
        single_.asks.clear();
        (bid_side ? single_.bids : single_.asks).push_back(level);
        single_.first_update_id = single_.final_update_id = ++update_id_;
        book_.apply(single_);
        (bid_side ? depth_.bids : depth_.asks).push_back(level);
    }

    // Order-book imbalance over the top three levels, in permille: +1000 = all bid size.
    [[nodiscard]] std::int64_t top3_imbalance_permille() const noexcept {
        std::uint64_t bid_size = 0;
        std::uint64_t ask_size = 0;
        const auto& bids = book_.all_bids();
        const auto& asks = book_.all_asks();
        for (std::size_t index = 0; index < 3 && index < bids.size(); ++index) {
            bid_size += bids[index].quantity;
        }
        for (std::size_t index = 0; index < 3 && index < asks.size(); ++index) {
            ask_size += asks[index].quantity;
        }
        const auto total = static_cast<std::int64_t>(bid_size + ask_size);
        return total == 0 ? 0
                          : (static_cast<std::int64_t>(bid_size) - static_cast<std::int64_t>(ask_size)) * 1000 / total;
    }

    // The injected signal: price-moving events lean toward the heavier side of the
    // book. P(up) = 0.5 + strength * imbalance, so strength 0 gives pure noise.
    [[nodiscard]] std::uint64_t up_probability_permille() const noexcept {
        const auto strength = static_cast<std::int64_t>(config_.signal_strength_permille);
        return static_cast<std::uint64_t>(500 + strength * top3_imbalance_permille() / 1000);
    }

    void random_change() {
        const auto roll = rng_.below(100);
        const std::int64_t spread_ticks = (book_.best_ask().price - book_.best_bid().price) / Tick;
        const bool improve = (roll < 15 && spread_ticks > 1) || spread_ticks > 20;
        const bool consume = !improve && roll < 30;

        bool bid_side = false;
        if (improve || consume) {
            // Up = the bid improves or the best ask is consumed; down = the mirror image.
            const bool up = rng_.below(1000) < up_probability_permille();
            bid_side = improve ? up : !up;
        } else {
            bid_side = rng_.below(2) == 0;
        }

        const auto& levels = bid_side ? book_.all_bids() : book_.all_asks();
        const std::int64_t best = levels.front().price;
        const std::int64_t away = bid_side ? -Tick : Tick;  // direction away from the spread

        if (improve) {
            change(bid_side, {best - away, random_quantity()});  // improve inside the spread
        } else if (consume && levels.size() > config_.min_levels) {
            change(bid_side, {best, 0});  // the best level is fully consumed or cancelled
        } else if (roll < 85 || levels.size() <= config_.min_levels) {
            const auto offset = static_cast<std::int64_t>(rng_.below(10));
            change(bid_side, {best + offset * away, random_quantity()});  // add/modify near the top
        } else {
            const auto depth = static_cast<std::uint64_t>(std::min<std::size_t>(levels.size(), 10));
            change(bid_side, {levels[rng_.below(depth)].price, 0});  // cancel near the top
        }

        const auto& side = bid_side ? book_.all_bids() : book_.all_asks();
        if (side.size() > config_.max_levels) {
            change(bid_side, {side.back().price, 0});  // trim the far end
        }
    }

    void emit_depth() {
        advance_clock();
        depth_.bids.clear();
        depth_.asks.clear();
        depth_.receipt_timestamp_ns = now_ns_;
        depth_.event_time_ms = exchange_time_ms();
        depth_.first_update_id = update_id_ + 1;
        const auto changes = 1 + rng_.below(4);
        for (std::uint64_t index = 0; index < changes; ++index) {
            random_change();
        }
        depth_.final_update_id = update_id_;
        encoder_.depth(depth_);
        after_event();
    }
};

}  // namespace tg::sim
