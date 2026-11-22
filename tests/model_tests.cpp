// Feature extractor and fixed-point model tests.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "test_framework.hpp"
#include "tickguard/book/l2_order_book.hpp"
#include "tickguard/model/features.hpp"
#include "tickguard/model/mlp.hpp"

#ifndef TG_TEST_DATA_DIR
#define TG_TEST_DATA_DIR "tests/data"
#endif

namespace {

namespace l2 = tg::l2;
namespace model = tg::model;
using model::TickSize;

l2::FlatOrderBook book_with(std::vector<l2::Level> bids, std::vector<l2::Level> asks) {
    l2::Snapshot snapshot;
    snapshot.last_update_id = 1;
    snapshot.bids = std::move(bids);
    snapshot.asks = std::move(asks);
    l2::FlatOrderBook book;
    book.install_snapshot(snapshot);
    return book;
}

// Where the golden file lives: TG_DATA_DIR at run time (e.g. on the QNX target),
// otherwise the source-tree path compiled in.
std::string golden_path() {
    const char* override_dir = std::getenv("TG_DATA_DIR");
    return std::string(override_dir != nullptr ? override_dir : TG_TEST_DATA_DIR) + "/model_golden.csv";
}

TG_TEST(features_are_exact_integers) {
    // bid 100 @ 3 lots... ask 102 @ 1 lot: spread 2 ticks, heavier bid side.
    const auto book = book_with({{100 * TickSize, 300}, {99 * TickSize, 100}, {98 * TickSize, 100}},
                                {{102 * TickSize, 100}, {103 * TickSize, 100}, {104 * TickSize, 100}});
    model::FeatureExtractor extractor;
    model::FeatureVector features{};
    TG_CHECK(!extractor.update(book, features));  // not enough history yet
    TG_CHECK(features[model::imbalance_l1] == 500);          // (300 - 100) / 400
    TG_CHECK(features[model::imbalance_l3] == 250);          // (500 - 300) / 800
    TG_CHECK(features[model::spread_ticks] == 2);
    TG_CHECK(features[model::microprice_offset] == 50);      // spread/2 * 0.5 = 0.5 tick
    TG_CHECK(features[model::momentum_10] == 0);
}

TG_TEST(features_become_valid_after_warmup_and_track_momentum) {
    model::FeatureExtractor extractor;
    model::FeatureVector features{};
    bool valid = false;
    for (int step = 0; step <= 50; ++step) {  // mid rises by one tick per update
        const std::int64_t bid = 1000 + step;
        const auto book = book_with({{bid * TickSize, 100}}, {{(bid + 1) * TickSize, 100}});
        valid = extractor.update(book, features);
        TG_CHECK(valid == (step == 50));
    }
    TG_CHECK(features[model::momentum_10] == 20);  // 10 ticks = 20 half-ticks
    TG_CHECK(features[model::momentum_50] == 50);  // 100 half-ticks, capped at 50
    extractor.reset();
    const auto book = book_with({{1000 * TickSize, 100}}, {{1001 * TickSize, 100}});
    TG_CHECK(!extractor.update(book, features));
}

TG_TEST(fixed_point_model_matches_python_reference_bit_for_bit) {
    std::ifstream file(golden_path());
    TG_CHECK(file.good());
    std::string line;
    std::getline(file, line);  // header
    std::size_t rows = 0;
    while (std::getline(file, line)) {
        std::stringstream fields(line);
        std::string cell;
        model::FeatureVector x{};
        for (auto& value : x) {
            std::getline(fields, cell, ',');
            value = static_cast<std::int32_t>(std::stol(cell));
        }
        std::int64_t expected[3];
        for (auto& value : expected) {
            std::getline(fields, cell, ',');
            value = std::stoll(cell);
        }
        std::getline(fields, cell, ',');
        const int expected_class = std::stoi(cell);

        const auto logits = model::Mlp::infer(x);
        for (std::size_t index = 0; index < 3; ++index) {
            TG_CHECK(logits.values[index] == expected[index]);
        }
        TG_CHECK(static_cast<int>(logits.argmax()) == expected_class);
        ++rows;
    }
    TG_CHECK(rows == 1000);
}

TG_TEST(argmax_ties_pick_the_lowest_class) {
    model::Logits logits;
    logits.values = {5, 5, 1};
    TG_CHECK(logits.argmax() == model::down);
    logits.values = {1, 7, 7};
    TG_CHECK(logits.argmax() == model::flat);
}

}  // namespace
