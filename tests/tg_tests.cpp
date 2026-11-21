// Self-contained unit tests (no third-party framework, so the same binary runs on
// Linux and on the QNX target). Exit code is non-zero if any test fails.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <vector>

#include "tickguard/book/l2_order_book.hpp"
#include "tickguard/book/l2_types.hpp"
#include "tickguard/replay/l2_format.hpp"
#include "tickguard/replay/l2_reader.hpp"
#include "tickguard/replay/l2_writer.hpp"
#include "tickguard/replay/replayer.hpp"
#include "tickguard/sim/synthetic_market.hpp"

namespace {

struct TestCase {
    const char* name;
    void (*function)();
};

std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

struct Registrar {
    Registrar(const char* name, void (*function)()) { registry().push_back({name, function}); }
};

#define TG_TEST(name)                               \
    void name();                                    \
    const Registrar name##_registrar{#name, &name}; \
    void name()

#define TG_CHECK(condition)                                                                   \
    do {                                                                                      \
        if (!(condition)) {                                                                   \
            throw std::runtime_error(std::string(__FILE__) + ":" + std::to_string(__LINE__) + \
                                     ": check failed: " #condition);                          \
        }                                                                                     \
    } while (false)

template <typename Function>
bool throws(Function&& function) {
    try {
        function();
    } catch (const std::exception&) {
        return true;
    }
    return false;
}

namespace l2 = tg::l2;
namespace binary = tg::l2::binary;
namespace sim = tg::sim;

sim::SyntheticConfig small_config(std::uint64_t seed = 7) {
    sim::SyntheticConfig config;
    config.seed = seed;
    config.events = 20'000;
    config.checkpoint_interval = 500;
    config.gap_interval = 6'000;
    return config;
}

struct Generated {
    std::vector<std::byte> events;
    std::vector<std::byte> checkpoints;
};

Generated generate(const sim::SyntheticConfig& config) {
    sim::SyntheticMarket market(config);
    const auto& recording = market.generate();
    return {recording.events(), recording.checkpoints()};
}

std::vector<binary::CheckpointRecord> checkpoints_of(const Generated& generated) {
    const binary::EventCursor cursor(generated.events);
    return binary::parse_checkpoints(generated.checkpoints, cursor.header().created_unix_ns);
}

// ---------------------------------------------------------------------------

TG_TEST(fixed_point_parsing_is_exact) {
    std::int64_t price = 0;
    TG_CHECK(l2::parse_price("60000.01", price) && price == 6'000'001'000'000);
    std::uint64_t quantity = 0;
    TG_CHECK(l2::parse_quantity("1.230000000", quantity) && quantity == 123'000'000);
    TG_CHECK(!l2::parse_quantity("1.230000001", quantity));  // precision beyond the scale
    TG_CHECK(!l2::parse_price("-1", price));
}

TG_TEST(generator_is_deterministic) {
    const auto first = generate(small_config(7));
    const auto second = generate(small_config(7));
    const auto other = generate(small_config(8));
    TG_CHECK(first.events == second.events);
    TG_CHECK(first.checkpoints == second.checkpoints);
    TG_CHECK(first.events != other.events);
}

TG_TEST(generated_recording_validates) {
    const auto generated = generate(small_config());
    TG_CHECK(binary::validate_buffer(generated.events));
    const binary::EventCursor cursor(generated.events);
    TG_CHECK(std::string(cursor.header().symbol) == "BTCUSDT");
}

TG_TEST(replay_matches_every_checkpoint) {
    const auto generated = generate(small_config());
    const auto checkpoints = checkpoints_of(generated);
    const auto stats = l2::replay_and_verify(generated.events, checkpoints);
    TG_CHECK(stats.events == 20'000);
    TG_CHECK(checkpoints.size() == 40);  // every 500 events; the final one coincides
    TG_CHECK(stats.checkpoints_verified == checkpoints.size());
    TG_CHECK(stats.boundaries == 4);     // connection start + gaps at 6k, 12k, 18k
    TG_CHECK(stats.snapshots == 4);
    TG_CHECK(stats.final_update_id == checkpoints.back().update_id);
    TG_CHECK(stats.final_state_hash == checkpoints.back().state_hash);
}

TG_TEST(flat_book_matches_map_reference) {
    const auto generated = generate(small_config(11));
    binary::EventCursor cursor(generated.events);
    binary::Event event;
    l2::Replayer flat;
    l2::MapOrderBook reference;
    std::uint64_t compared = 0;
    while (cursor.next(event)) {
        flat.apply(event);
        if (event.type == binary::EventType::boundary) {
            reference.clear();
        } else if (event.type == binary::EventType::snapshot) {
            reference.install_snapshot(event.snapshot);
        } else if (event.type == binary::EventType::depth &&
                   event.depth.final_update_id > reference.last_update_id()) {
            reference.apply(event.depth);
        }
        TG_CHECK(flat.book().state_hash() == reference.state_hash());
        ++compared;
    }
    TG_CHECK(compared == 20'000);
    TG_CHECK(flat.book().bids(10) == reference.bids(10));
    TG_CHECK(flat.book().asks(10) == reference.asks(10));
}

TG_TEST(corrupted_payload_is_rejected) {
    auto generated = generate(small_config());
    // Find the first event that carries levels and flip one payload byte.
    std::size_t offset = sizeof(binary::FileHeader);
    while (true) {
        binary::EventHeader header{};
        std::memcpy(&header, generated.events.data() + offset, sizeof(header));
        if (header.record_size > sizeof(binary::EventHeader)) {
            generated.events[offset + sizeof(binary::EventHeader)] ^= std::byte{0x01};
            break;
        }
        offset += header.record_size;
    }
    TG_CHECK(!binary::validate_buffer(generated.events));
    TG_CHECK(throws([&] { binary::EventCursor cursor(generated.events); }));
}

TG_TEST(tampered_checkpoint_is_detected) {
    const auto generated = generate(small_config());
    auto checkpoints = checkpoints_of(generated);
    checkpoints[checkpoints.size() / 2].state_hash ^= 1;
    TG_CHECK(throws([&] { l2::replay_and_verify(generated.events, checkpoints); }));
}

TG_TEST(checkpoints_from_another_recording_are_rejected) {
    const auto generated = generate(small_config());
    const binary::EventCursor cursor(generated.events);
    TG_CHECK(throws([&] {
        binary::parse_checkpoints(generated.checkpoints, cursor.header().created_unix_ns + 1);
    }));
}

TG_TEST(unmarked_gap_is_an_error_and_stale_updates_are_skipped) {
    binary::RecordingEncoder encoder("TEST", 1);
    encoder.boundary(binary::BoundaryReason::connection_start, 10);
    l2::Snapshot snapshot;
    snapshot.receipt_timestamp_ns = 11;
    snapshot.last_update_id = 100;
    snapshot.bids = {{99 * sim::SyntheticMarket::Tick, 5}};
    snapshot.asks = {{101 * sim::SyntheticMarket::Tick, 5}};
    encoder.snapshot(snapshot);

    l2::DepthUpdate stale;
    stale.receipt_timestamp_ns = 12;
    stale.first_update_id = 90;
    stale.final_update_id = 100;  // already covered by the snapshot
    stale.bids = {{98 * sim::SyntheticMarket::Tick, 7}};
    encoder.depth(stale);

    l2::DepthUpdate gap;
    gap.receipt_timestamp_ns = 13;
    gap.first_update_id = 105;  // 101..104 missing, no boundary marks it
    gap.final_update_id = 105;
    gap.asks = {{102 * sim::SyntheticMarket::Tick, 7}};
    encoder.depth(gap);

    binary::EventCursor cursor(encoder.events());
    binary::Event event;
    l2::Replayer replayer;
    TG_CHECK(cursor.next(event));
    replayer.apply(event);  // boundary
    TG_CHECK(cursor.next(event));
    replayer.apply(event);  // snapshot
    TG_CHECK(cursor.next(event));
    replayer.apply(event);  // stale depth
    TG_CHECK(replayer.stats().stale_skipped == 1);
    TG_CHECK(replayer.book().last_update_id() == 100);
    TG_CHECK(cursor.next(event));
    TG_CHECK(throws([&] { replayer.apply(event); }));
}

}  // namespace

int main() {
    int failed = 0;
    for (const auto& test : registry()) {
        try {
            test.function();
            std::printf("PASS  %s\n", test.name);
        } catch (const std::exception& error) {
            ++failed;
            std::printf("FAIL  %s\n      %s\n", test.name, error.what());
        }
    }
    std::printf("%zu tests, %d failed\n", registry().size(), failed);
    return failed == 0 ? 0 : 1;
}
