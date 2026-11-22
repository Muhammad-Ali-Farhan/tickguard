// Integer order-book features shared by training-data export and live inference,
// so the model always sees exactly the features it was trained on.
// All features are small signed integers; no floating point anywhere.

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "tickguard/book/l2_order_book.hpp"

namespace tg::model {

enum Feature : std::size_t {
    imbalance_l1 = 0,   // top-of-book size imbalance, permille [-1000, 1000]
    imbalance_l3,       // top-3 levels
    imbalance_l5,       // top-5 levels
    spread_ticks,       // best ask - best bid, ticks, capped at 50
    microprice_offset,  // microprice - mid, hundredths of a tick
    momentum_10,        // mid change over the last 10 depth events, half-ticks, capped +-50
    momentum_50,        // mid change over the last 50 depth events, half-ticks, capped +-50
    FeatureCount
};

inline constexpr const char* FeatureNames[FeatureCount] = {
    "imbalance_l1", "imbalance_l3", "imbalance_l5", "spread_ticks",
    "microprice_offset", "momentum_10", "momentum_50",
};

using FeatureVector = std::array<std::int32_t, FeatureCount>;

inline constexpr std::int64_t TickSize = 1'000'000;  // 0.01 at the 1e8 price scale

class FeatureExtractor {
public:
    static constexpr std::size_t History = 64;  // power of two >= longest momentum window + 1

    void reset() noexcept {
        count_ = 0;
    }

    // Mid price in half-ticks (exact integer: (bid + ask) / tick).
    static std::int64_t mid_half_ticks(const l2::FlatOrderBook& book) noexcept {
        return (book.best_bid().price + book.best_ask().price) / TickSize;
    }

    // Call after every applied depth update. Returns true once enough history exists
    // for every feature to be defined; `out` is written either way.
    bool update(const l2::FlatOrderBook& book, FeatureVector& out) noexcept {
        const std::int64_t mid = mid_half_ticks(book);
        mids_[count_ % History] = mid;
        ++count_;

        const auto& bids = book.all_bids();
        const auto& asks = book.all_asks();
        out[imbalance_l1] = imbalance(bids, asks, 1);
        out[imbalance_l3] = imbalance(bids, asks, 3);
        out[imbalance_l5] = imbalance(bids, asks, 5);

        const std::int64_t spread = (asks.front().price - bids.front().price) / TickSize;
        out[spread_ticks] = static_cast<std::int32_t>(std::min<std::int64_t>(spread, 50));
        // microprice - mid = spread/2 * imbalance_l1  (in ticks); expressed in 1/100 tick.
        out[microprice_offset] = static_cast<std::int32_t>(spread * out[imbalance_l1] / 20);

        out[momentum_10] = momentum(10);
        out[momentum_50] = momentum(50);
        return count_ > 50;
    }

private:
    std::array<std::int64_t, History> mids_{};
    std::uint64_t count_{0};

    static std::int32_t imbalance(const std::vector<l2::Level>& bids, const std::vector<l2::Level>& asks,
                                  std::size_t depth) noexcept {
        std::uint64_t bid_size = 0;
        std::uint64_t ask_size = 0;
        for (std::size_t index = 0; index < depth && index < bids.size(); ++index) {
            bid_size += bids[index].quantity;
        }
        for (std::size_t index = 0; index < depth && index < asks.size(); ++index) {
            ask_size += asks[index].quantity;
        }
        const auto total = static_cast<std::int64_t>(bid_size + ask_size);
        if (total == 0) {
            return 0;
        }
        return static_cast<std::int32_t>(
            (static_cast<std::int64_t>(bid_size) - static_cast<std::int64_t>(ask_size)) * 1000 / total);
    }

    [[nodiscard]] std::int32_t momentum(std::uint64_t window) const noexcept {
        if (count_ <= window) {
            return 0;
        }
        const std::int64_t now = mids_[(count_ - 1) % History];
        const std::int64_t then = mids_[(count_ - 1 - window) % History];
        return static_cast<std::int32_t>(std::clamp<std::int64_t>(now - then, -50, 50));
    }
};

// Direction of the mid over the label horizon.
enum Label : std::int32_t { down = 0, flat = 1, up = 2 };
inline constexpr std::size_t LabelCount = 3;

inline Label label_from_move(std::int64_t mid_change_half_ticks) noexcept {
    return mid_change_half_ticks > 0 ? up : (mid_change_half_ticks < 0 ? down : flat);
}

}  // namespace tg::model
