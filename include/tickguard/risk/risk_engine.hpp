// Pre-trade risk checks for the trusted side of the loop.
// Deliberately simple and fully deterministic: no ML, no allocation, no I/O.
// Position accounting assumes every accepted order fills immediately and in
// full, which is the conservative assumption for a pre-trade gate.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "tickguard/book/l2_types.hpp"

namespace tg::risk {

enum class Side : std::uint16_t {
    buy = 1,
    sell = 2,
};

enum class Verdict : std::uint32_t {
    accepted = 0,
    rejected_kill_switch = 1,
    rejected_invalid = 2,
    rejected_order_quantity = 3,
    rejected_order_notional = 4,
    rejected_position = 5,
    rejected_rate = 6,
};
inline constexpr std::size_t VerdictCount = 7;

inline const char* to_string(Verdict verdict) noexcept {
    switch (verdict) {
    case Verdict::accepted: return "accepted";
    case Verdict::rejected_kill_switch: return "rejected_kill_switch";
    case Verdict::rejected_invalid: return "rejected_invalid";
    case Verdict::rejected_order_quantity: return "rejected_order_quantity";
    case Verdict::rejected_order_notional: return "rejected_order_notional";
    case Verdict::rejected_position: return "rejected_position";
    case Verdict::rejected_rate: return "rejected_rate";
    }
    return "unknown";
}

struct Order {
    Side side{Side::buy};
    std::int64_t price{0};       // fixed point, l2::PriceScale
    std::uint64_t quantity{0};   // fixed point, l2::QuantityScale
};

struct Limits {
    std::uint64_t max_order_quantity{10 * l2::QuantityScale};        // 10 BTC
    std::uint64_t max_abs_position{50 * l2::QuantityScale};          // 50 BTC
    std::uint64_t max_order_notional{1'000'000ULL * static_cast<std::uint64_t>(l2::PriceScale)};  // 1,000,000 USD
    std::uint64_t max_orders_per_second{0};                          // 0 = no rate limit
};

class RiskEngine {
public:
    explicit RiskEngine(const Limits& limits = {}) noexcept : limits_(limits) {
        tokens_ = limits_.max_orders_per_second;
    }

    // Check one order at time now_ns (any monotonic nanosecond clock).
    Verdict check(const Order& order, std::uint64_t now_ns) noexcept {
        const Verdict verdict = evaluate(order, now_ns);
        ++counts_[static_cast<std::size_t>(verdict)];
        return verdict;
    }

    void engage_kill_switch() noexcept { killed_ = true; }
    void release_kill_switch() noexcept { killed_ = false; }
    [[nodiscard]] bool killed() const noexcept { return killed_; }

    [[nodiscard]] std::int64_t position() const noexcept { return position_; }
    [[nodiscard]] std::uint64_t count(Verdict verdict) const noexcept {
        return counts_[static_cast<std::size_t>(verdict)];
    }
    [[nodiscard]] const Limits& limits() const noexcept { return limits_; }

private:
    Limits limits_;
    bool killed_{false};
    std::int64_t position_{0};
    std::uint64_t tokens_{0};
    std::uint64_t last_refill_ns_{0};
    std::array<std::uint64_t, VerdictCount> counts_{};

    // Notional in price-scale units: price * quantity / QuantityScale, computed
    // in 128 bits so large prices and quantities cannot overflow.
    static std::uint64_t notional(std::int64_t price, std::uint64_t quantity) noexcept {
        __extension__ using u128 = unsigned __int128;
        const u128 value = static_cast<u128>(static_cast<std::uint64_t>(price)) * quantity / l2::QuantityScale;
        return value > std::numeric_limits<std::uint64_t>::max()
                   ? std::numeric_limits<std::uint64_t>::max()
                   : static_cast<std::uint64_t>(value);
    }

    // Token bucket: capacity = max_orders_per_second, refilled continuously.
    bool take_rate_token(std::uint64_t now_ns) noexcept {
        const std::uint64_t rate = limits_.max_orders_per_second;
        if (rate == 0) {
            return true;
        }
        if (now_ns > last_refill_ns_) {
            const std::uint64_t elapsed = now_ns - last_refill_ns_;
            const std::uint64_t ns_per_token = 1'000'000'000ULL / rate;
            const std::uint64_t earned = ns_per_token == 0 ? rate : elapsed / ns_per_token;
            if (earned > 0) {
                tokens_ = (rate - tokens_ < earned) ? rate : tokens_ + earned;
                last_refill_ns_ = ns_per_token == 0 ? now_ns : last_refill_ns_ + earned * ns_per_token;
            }
        }
        if (tokens_ == 0) {
            return false;
        }
        --tokens_;
        return true;
    }

    Verdict evaluate(const Order& order, std::uint64_t now_ns) noexcept {
        if (killed_) {
            return Verdict::rejected_kill_switch;
        }
        constexpr auto max_safe_quantity = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() / 4);
        if ((order.side != Side::buy && order.side != Side::sell) || order.price <= 0 || order.quantity == 0 ||
            order.quantity > max_safe_quantity) {
            return Verdict::rejected_invalid;
        }
        if (order.quantity > limits_.max_order_quantity) {
            return Verdict::rejected_order_quantity;
        }
        if (notional(order.price, order.quantity) > limits_.max_order_notional) {
            return Verdict::rejected_order_notional;
        }
        // Both terms are bounded well inside int64 (quantity check above; position is
        // only ever updated to values whose magnitude passed max_abs_position).
        const auto signed_quantity = static_cast<std::int64_t>(order.quantity);
        const std::int64_t next_position =
            order.side == Side::buy ? position_ + signed_quantity : position_ - signed_quantity;
        const std::uint64_t magnitude = next_position < 0 ? static_cast<std::uint64_t>(-next_position)
                                                          : static_cast<std::uint64_t>(next_position);
        if (magnitude > limits_.max_abs_position) {
            return Verdict::rejected_position;
        }
        if (!take_rate_token(now_ns)) {
            return Verdict::rejected_rate;
        }
        position_ = next_position;
        return Verdict::accepted;
    }
};

}  // namespace tg::risk
