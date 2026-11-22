// Risk engine, gate protocol, and percentile tests.

#include <cstdint>
#include <vector>

#include "test_framework.hpp"
#include "tickguard/book/l2_types.hpp"
#include "tickguard/ipc/gate_protocol.hpp"
#include "tickguard/metrics/percentiles.hpp"
#include "tickguard/risk/risk_engine.hpp"
#include "tickguard/time/clock.hpp"

namespace {

using tg::risk::Limits;
using tg::risk::Order;
using tg::risk::RiskEngine;
using tg::risk::Side;
using tg::risk::Verdict;

constexpr std::int64_t Price60k = 60'000 * tg::l2::PriceScale;
constexpr std::uint64_t OneBtc = tg::l2::QuantityScale;

TG_TEST(accepts_a_normal_order_and_tracks_position) {
    RiskEngine engine;
    TG_CHECK(engine.check({Side::buy, Price60k, 2 * OneBtc}, 1) == Verdict::accepted);
    TG_CHECK(engine.position() == static_cast<std::int64_t>(2 * OneBtc));
    TG_CHECK(engine.check({Side::sell, Price60k, 3 * OneBtc}, 2) == Verdict::accepted);
    TG_CHECK(engine.position() == -static_cast<std::int64_t>(OneBtc));
    TG_CHECK(engine.count(Verdict::accepted) == 2);
}

TG_TEST(kill_switch_rejects_everything_until_released) {
    RiskEngine engine;
    engine.engage_kill_switch();
    for (int index = 0; index < 100; ++index) {
        TG_CHECK(engine.check({Side::buy, Price60k, OneBtc}, 10 + index) == Verdict::rejected_kill_switch);
    }
    TG_CHECK(engine.position() == 0);
    engine.release_kill_switch();
    TG_CHECK(engine.check({Side::buy, Price60k, OneBtc}, 200) == Verdict::accepted);
}

TG_TEST(rejects_invalid_orders) {
    RiskEngine engine;
    TG_CHECK(engine.check({static_cast<Side>(7), Price60k, OneBtc}, 1) == Verdict::rejected_invalid);
    TG_CHECK(engine.check({Side::buy, 0, OneBtc}, 1) == Verdict::rejected_invalid);
    TG_CHECK(engine.check({Side::buy, Price60k, 0}, 1) == Verdict::rejected_invalid);
    TG_CHECK(engine.check({Side::buy, Price60k, ~0ULL}, 1) == Verdict::rejected_invalid);
}

TG_TEST(enforces_order_quantity_and_notional) {
    Limits limits;
    limits.max_order_quantity = 5 * OneBtc;
    limits.max_order_notional = 100'000ULL * static_cast<std::uint64_t>(tg::l2::PriceScale);  // 100k USD
    RiskEngine engine(limits);
    TG_CHECK(engine.check({Side::buy, Price60k, 6 * OneBtc}, 1) == Verdict::rejected_order_quantity);
    TG_CHECK(engine.check({Side::buy, Price60k, 2 * OneBtc}, 1) == Verdict::rejected_order_notional);  // 120k
    TG_CHECK(engine.check({Side::buy, Price60k, OneBtc}, 1) == Verdict::accepted);                     // 60k
}

TG_TEST(enforces_absolute_position_limit_both_ways) {
    Limits limits;
    limits.max_abs_position = 3 * OneBtc;
    RiskEngine engine(limits);
    TG_CHECK(engine.check({Side::buy, Price60k, 3 * OneBtc}, 1) == Verdict::accepted);
    TG_CHECK(engine.check({Side::buy, Price60k, OneBtc}, 2) == Verdict::rejected_position);
    TG_CHECK(engine.check({Side::sell, Price60k, 6 * OneBtc}, 3) == Verdict::accepted);   // -3
    TG_CHECK(engine.check({Side::sell, Price60k, OneBtc}, 4) == Verdict::rejected_position);
    TG_CHECK(engine.position() == -static_cast<std::int64_t>(3 * OneBtc));
}

TG_TEST(rate_limit_is_a_token_bucket) {
    Limits limits;
    limits.max_orders_per_second = 10;  // one token per 100 ms, burst of 10
    RiskEngine engine(limits);
    std::uint64_t now = 1'000'000'000;
    int accepted = 0;
    for (int index = 0; index < 15; ++index) {
        const Side side = index % 2 == 0 ? Side::buy : Side::sell;
        accepted += engine.check({side, Price60k, OneBtc}, now) == Verdict::accepted ? 1 : 0;
    }
    TG_CHECK(accepted == 10);
    TG_CHECK(engine.count(Verdict::rejected_rate) == 5);
    now += 250'000'000;  // 250 ms -> 2 new tokens
    TG_CHECK(engine.check({Side::buy, Price60k, OneBtc}, now) == Verdict::accepted);
    TG_CHECK(engine.check({Side::sell, Price60k, OneBtc}, now) == Verdict::accepted);
    TG_CHECK(engine.check({Side::buy, Price60k, OneBtc}, now) == Verdict::rejected_rate);
}

TG_TEST(rejected_orders_do_not_change_position) {
    Limits limits;
    limits.max_order_quantity = OneBtc;
    RiskEngine engine(limits);
    TG_CHECK(engine.check({Side::buy, Price60k, 2 * OneBtc}, 1) == Verdict::rejected_order_quantity);
    TG_CHECK(engine.position() == 0);
}

TG_TEST(gate_protocol_layout_is_fixed) {
    TG_CHECK(sizeof(tg::ipc::OrderRequest) == 40);
    TG_CHECK(sizeof(tg::ipc::OrderReply) == 40);
    TG_CHECK(tg::ipc::OrderMessageType > 511);  // above the QNX system message range
}

TG_TEST(nearest_rank_percentiles) {
    std::vector<double> samples;
    for (int value = 1; value <= 1000; ++value) {
        samples.push_back(value);
    }
    const auto summary = tg::metrics::summarize(samples);
    TG_CHECK(summary.min == 1 && summary.max == 1000);
    TG_CHECK(summary.p50 == 500 && summary.p90 == 900 && summary.p99 == 990 && summary.p999 == 999);
}

TG_TEST(signed_intervals_do_not_wrap_around) {
    const auto ticks_per_us = tg::clock::ticks_per_second() / 1'000'000;
    TG_CHECK(tg::clock::interval_ns(1'000 * ticks_per_us, 1'003 * ticks_per_us) > 2'999.0);
    TG_CHECK(tg::clock::interval_ns(1'003 * ticks_per_us, 1'000 * ticks_per_us) < -2'999.0);  // was ~1.8e19
}

}  // namespace
