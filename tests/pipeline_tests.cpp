// Shared-memory ring, shared memory, event decoding, and strategy tests.

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "test_framework.hpp"
#include "tickguard/ipc/feed_segment.hpp"
#include "tickguard/ipc/gate_client.hpp"
#include "tickguard/ipc/shared_memory.hpp"
#include "tickguard/ipc/spsc_ring.hpp"
#include "tickguard/replay/l2_reader.hpp"
#include "tickguard/sim/synthetic_market.hpp"
#include "tickguard/strategy/strategy.hpp"

namespace {

namespace binary = tg::l2::binary;

std::vector<std::byte> small_recording(std::uint64_t seed = 21) {
    tg::sim::SyntheticConfig config;
    config.seed = seed;
    config.events = 15'000;
    config.gap_interval = 5'000;
    tg::sim::SyntheticMarket market(config);
    return market.generate().events();
}

TG_TEST(spsc_ring_is_fifo_and_bounded) {
    auto ring = std::make_unique<tg::ipc::SpscRing<std::uint64_t, 8>>();
    for (std::uint64_t value = 0; value < 8; ++value) {
        TG_CHECK(ring->push(value));
    }
    TG_CHECK(!ring->push(99));  // full
    std::uint64_t out[16];
    TG_CHECK(ring->consume_batch(out, 3) == 3 && out[0] == 0 && out[2] == 2);
    TG_CHECK(ring->push(8) && ring->push(9) && ring->push(10));
    TG_CHECK(ring->consume_batch(out, 16) == 8);
    for (std::uint64_t index = 0; index < 8; ++index) {
        TG_CHECK(out[index] == index + 3);
    }
    TG_CHECK(ring->consume_batch(out, 16) == 0);
}

TG_TEST(spsc_ring_two_threads_deliver_every_value_in_order) {
    auto ring = std::make_unique<tg::ipc::SpscRing<std::uint64_t, 1024>>();
    constexpr std::uint64_t Count = 2'000'000;
    std::thread producer([&] {
        for (std::uint64_t value = 0; value < Count; ++value) {
            while (!ring->push(value)) {
            }
        }
    });
    std::uint64_t expected = 0;
    bool in_order = true;
    std::uint64_t out[64];
    while (expected < Count) {
        const auto count = ring->consume_batch(out, 64);
        for (std::size_t index = 0; index < count; ++index) {
            in_order = in_order && out[index] == expected;
            ++expected;
        }
    }
    producer.join();
    TG_CHECK(in_order);
}

TG_TEST(shared_memory_is_visible_through_a_second_mapping) {
    const std::string name = "/tickguard_test_" + std::to_string(getpid());
    {
        auto writer = tg::ipc::SharedMemory::create(name, 4096);
        std::memcpy(writer.data(), "tickguard", 10);
        auto reader = tg::ipc::SharedMemory::open(name);
        TG_CHECK(reader.valid() && reader.size() == 4096);
        TG_CHECK(std::memcmp(reader.data(), "tickguard", 10) == 0);
    }  // writer unlinks on destruction
    TG_CHECK(!tg::ipc::SharedMemory::open(name).valid());
}

TG_TEST(feed_segment_holds_ring_and_recording) {
    const auto recording = small_recording();
    std::vector<std::byte> memory(tg::ipc::FeedSegment::total_size(recording.size()) + 64);
    auto* base = reinterpret_cast<std::byte*>((reinterpret_cast<std::uintptr_t>(memory.data()) + 63) & ~std::uintptr_t{63});
    auto* segment = tg::ipc::FeedSegment::create_in(base);
    segment->control.recording_size = recording.size();
    std::memcpy(segment->recording().data(), recording.data(), recording.size());
    TG_CHECK(binary::validate_buffer(segment->recording()));
    TG_CHECK(reinterpret_cast<std::uintptr_t>(segment->recording().data()) % 64 == 0);
}

TG_TEST(decode_at_offset_matches_sequential_cursor) {
    const auto recording = small_recording();
    const auto offsets = binary::event_offsets(recording);
    binary::EventCursor cursor(recording);
    binary::Event sequential;
    binary::Event direct;
    std::size_t index = 0;
    while (cursor.next(sequential)) {
        binary::decode_event(recording, offsets[index], direct);
        TG_CHECK(direct.type == sequential.type && direct.receipt_timestamp_ns == sequential.receipt_timestamp_ns);
        ++index;
    }
    TG_CHECK(index == offsets.size() && index == 15'000);
}

struct LogicRun {
    tg::strategy::Stats stats;
    std::int64_t position;
};

LogicRun run_logic_mode(const std::vector<std::byte>& recording) {
    tg::strategy::Strategy strategy;
    tg::ipc::InlineGate gate;
    binary::EventCursor cursor(recording);
    binary::Event event;
    tg::risk::Order order;
    std::int64_t max_abs_position = 0;
    while (cursor.next(event)) {
        if (strategy.on_event(event, cursor.consumed() - 1, 0, order)) {
            strategy.on_order_result(order, gate.submit(order));
        }
        max_abs_position = std::max(max_abs_position, std::abs(strategy.position()));
    }
    TG_CHECK(max_abs_position <= static_cast<std::int64_t>(tg::strategy::Config{}.lot));
    return {strategy.stats(), strategy.position()};
}

TG_TEST(strategy_logic_mode_is_deterministic) {
    const auto recording = small_recording();
    const auto first = run_logic_mode(recording);
    const auto second = run_logic_mode(recording);
    TG_CHECK(first.stats.decision_hash == second.stats.decision_hash);
    TG_CHECK(first.stats.decisions > 1'000 && first.stats.model_complete == first.stats.decisions);
    TG_CHECK(first.stats.orders > 0 && first.stats.accepted == first.stats.orders);
    TG_CHECK(run_logic_mode(small_recording(22)).stats.decision_hash != first.stats.decision_hash);
}

// Fake clocks for the deadline paths (deadline used below = 50).
std::uint64_t always_late() noexcept { return 100; }
std::uint64_t always_early() noexcept { return 10; }
std::atomic<std::uint64_t> alternating_calls{0};
std::uint64_t late_on_second_check() noexcept { return (alternating_calls++ % 2 == 0) ? 10 : 100; }

tg::strategy::Stats run_with_clock(tg::strategy::NowFunction now) {
    tg::strategy::Strategy strategy({}, now);
    const auto recording = small_recording();
    binary::EventCursor cursor(recording);
    binary::Event event;
    tg::risk::Order order;
    while (cursor.next(event)) {
        if (strategy.on_event(event, cursor.consumed() - 1, 50, order)) {
            strategy.on_order_result(order, tg::risk::Verdict::accepted);
        }
    }
    return strategy.stats();
}

TG_TEST(deadline_guard_falls_back_at_the_right_stage) {
    const auto early = run_with_clock(&always_early);
    TG_CHECK(early.decisions > 0 && early.model_complete == early.decisions);

    const auto late = run_with_clock(&always_late);
    TG_CHECK(late.fallback_before_layer1 == late.decisions && late.model_complete == 0);

    alternating_calls = 0;
    const auto between = run_with_clock(&late_on_second_check);
    TG_CHECK(between.fallback_before_layer2 == between.decisions && between.model_complete == 0);
}

// Remote-model paths. A "remote" that computes the same network in-process must
// reproduce the built-in decisions exactly; every failure must end in the fallback.
struct FakeRemote {
    tg::strategy::RemoteStatus status{tg::strategy::RemoteStatus::ok};
    std::uint32_t label_override{0};  // non-zero: answer with this label instead
    std::int32_t lots{1};
    std::uint64_t calls{0};
};

tg::strategy::RemoteStatus fake_remote(void* context, const tg::model::FeatureVector& features, std::uint64_t,
                                       tg::strategy::RemoteAnswer& answer) {
    auto& fake = *static_cast<FakeRemote*>(context);
    ++fake.calls;
    tg::model::Mlp::Hidden hidden{};
    tg::model::Logits logits{};
    tg::model::Mlp::layer1(features, hidden);
    tg::model::Mlp::layer2(hidden, logits);
    answer.label = fake.label_override != 0 ? fake.label_override : static_cast<std::uint32_t>(logits.argmax());
    answer.lots = fake.lots;
    return fake.status;
}

struct RemoteRun {
    tg::strategy::Stats stats;
    std::uint64_t rejected_quantity{0};
};

RemoteRun run_remote(const std::vector<std::byte>& recording, FakeRemote& fake,
                     const tg::strategy::Config& config = {},
                     tg::strategy::NowFunction now = &tg::clock::now) {
    tg::strategy::Strategy strategy(config, now);
    strategy.set_remote(&fake_remote, &fake);
    tg::ipc::InlineGate gate;
    binary::EventCursor cursor(recording);
    binary::Event event;
    tg::risk::Order order;
    RemoteRun run;
    while (cursor.next(event)) {
        if (strategy.on_event(event, cursor.consumed() - 1, 0, order)) {
            const auto verdict = gate.submit(order);
            run.rejected_quantity += verdict == tg::risk::Verdict::rejected_order_quantity ? 1 : 0;
            strategy.on_order_result(order, verdict);
        }
    }
    run.stats = strategy.stats();
    return run;
}

TG_TEST(remote_model_reproduces_the_builtin_decisions) {
    const auto recording = small_recording();
    FakeRemote fake;
    const auto remote = run_remote(recording, fake);
    const auto builtin = run_logic_mode(recording);
    TG_CHECK(fake.calls == remote.stats.decisions);
    TG_CHECK(remote.stats.decision_hash == builtin.stats.decision_hash);
}

TG_TEST(remote_model_failures_fall_back) {
    const auto recording = small_recording();
    using tg::strategy::RemoteStatus;
    for (const auto status : {RemoteStatus::timeout, RemoteStatus::down, RemoteStatus::late}) {
        FakeRemote fake;
        fake.status = status;
        const auto run = run_remote(recording, fake);
        TG_CHECK(run.stats.model_complete == 0);
        TG_CHECK(run.stats.remote_timeout + run.stats.remote_down + run.stats.fallback_before_layer1 ==
                 run.stats.decisions);
    }
    FakeRemote nonsense;
    nonsense.label_override = 7;
    const auto invalid = run_remote(recording, nonsense);
    TG_CHECK(invalid.stats.remote_invalid == invalid.stats.decisions && invalid.stats.model_complete == 0);
}

// A fake clock for the probation tests: every reading advances it by `fake_step` ticks.
std::uint64_t fake_ticks = 0;
std::uint64_t fake_step = 0;
std::uint64_t fake_now() noexcept { return fake_ticks += fake_step; }

TG_TEST(a_model_that_misses_a_deadline_is_benched) {
    tg::strategy::Config config;
    config.probation_ns = 1'000'000;
    fake_ticks = 0;
    fake_step = 1;  // the clock barely moves: the probation never ends
    FakeRemote stalled;
    stalled.status = tg::strategy::RemoteStatus::timeout;
    const auto run = run_remote(small_recording(), stalled, config, &fake_now);
    TG_CHECK(run.stats.decisions > 1);
    TG_CHECK(stalled.calls == 1 && run.stats.remote_timeout == 1 && run.stats.benchings == 1);
    TG_CHECK(run.stats.remote_benched == run.stats.decisions - 1 && run.stats.model_complete == 0);
}

TG_TEST(a_benched_model_is_asked_again_after_its_probation) {
    tg::strategy::Config config;
    config.probation_ns = 1'000'000;
    config.probation_max_ns = 1'000'000;
    fake_ticks = 0;
    fake_step = tg::clock::ticks_per_second();  // one second per reading: every probation ends at once
    FakeRemote stalled;
    stalled.status = tg::strategy::RemoteStatus::timeout;
    const auto run = run_remote(small_recording(), stalled, config, &fake_now);
    TG_CHECK(stalled.calls == run.stats.decisions && run.stats.remote_benched == 0);
    FakeRemote healthy;  // no misses: probation never starts, decisions match the built-in model
    const auto good = run_remote(small_recording(), healthy, config, &fake_now);
    TG_CHECK(good.stats.benchings == 0 && good.stats.decision_hash == run_logic_mode(small_recording()).stats.decision_hash);
}

TG_TEST(gate_blocks_oversized_model_output) {
    FakeRemote greedy;
    greedy.lots = 100'000;  // 1,000 BTC per order against a 10 BTC limit
    const auto run = run_remote(small_recording(), greedy);
    TG_CHECK(run.stats.orders > 0);
    TG_CHECK(run.stats.accepted == 0 && run.rejected_quantity == run.stats.orders);
}

}  // namespace
