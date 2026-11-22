// tg_features: replay a recording and write one CSV row per depth event:
// the features the live strategy would see at that moment, plus the label
// (did the mid go down / stay / go up over the next H depth events?).
// Rows whose horizon crosses a gap/boundary are dropped, and features are only
// emitted once the extractor has enough history.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <string>
#include <string_view>

#include "tickguard/model/features.hpp"
#include "tickguard/replay/l2_reader.hpp"
#include "tickguard/replay/replayer.hpp"

namespace {

struct Pending {
    tg::model::FeatureVector features;
    std::int64_t mid{0};
    std::uint64_t depth_index{0};
};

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
        std::string input;
        std::string output;
        std::uint64_t horizon = 10;
        for (int index = 1; index < argc; ++index) {
            const std::string_view arg = argv[index];
            const bool has_value = index + 1 < argc;
            if (arg == "--input" && has_value) {
                input = argv[++index];
            } else if (arg == "--output" && has_value) {
                output = argv[++index];
            } else if (arg == "--horizon" && has_value) {
                horizon = parse_u64(argv[++index]);
            } else {
                input.clear();
                break;
            }
        }
        if (input.empty() || output.empty() || horizon == 0) {
            std::fprintf(stderr, "usage: tg_features --input REC.l2bin --output FEATURES.csv [--horizon N]\n");
            return 2;
        }

        const auto recording = tg::l2::binary::read_file(input);
        tg::l2::binary::EventCursor cursor(recording);
        tg::l2::binary::Event event;
        tg::l2::Replayer replayer;
        tg::model::FeatureExtractor extractor;
        std::deque<Pending> pending;
        std::uint64_t depth_index = 0;
        std::uint64_t rows = 0;
        std::uint64_t label_counts[tg::model::LabelCount] = {};

        std::FILE* csv = std::fopen(output.c_str(), "w");
        if (csv == nullptr) {
            throw std::runtime_error("Cannot write " + output);
        }
        for (std::size_t index = 0; index < tg::model::FeatureCount; ++index) {
            std::fprintf(csv, "%s,", tg::model::FeatureNames[index]);
        }
        std::fprintf(csv, "label,mid_move\n");

        while (cursor.next(event)) {
            replayer.apply(event);
            if (event.type == tg::l2::binary::EventType::boundary) {
                extractor.reset();
                pending.clear();  // their horizons would cross the gap
                continue;
            }
            if (event.type != tg::l2::binary::EventType::depth) {
                continue;
            }
            ++depth_index;
            const std::int64_t mid = tg::model::FeatureExtractor::mid_half_ticks(replayer.book());
            while (!pending.empty() && depth_index - pending.front().depth_index >= horizon) {
                const auto& row = pending.front();
                const std::int64_t move = mid - row.mid;
                const auto label = tg::model::label_from_move(move);
                for (const auto value : row.features) {
                    std::fprintf(csv, "%d,", value);
                }
                std::fprintf(csv, "%d,%lld\n", static_cast<int>(label), static_cast<long long>(move));
                ++label_counts[label];
                ++rows;
                pending.pop_front();
            }
            Pending row;
            if (extractor.update(replayer.book(), row.features)) {
                row.mid = mid;
                row.depth_index = depth_index;
                pending.push_back(row);
            }
        }
        std::fclose(csv);
        std::printf("wrote %s: %llu rows (horizon %llu depth events) down=%llu flat=%llu up=%llu\n", output.c_str(),
                    static_cast<unsigned long long>(rows), static_cast<unsigned long long>(horizon),
                    static_cast<unsigned long long>(label_counts[tg::model::down]),
                    static_cast<unsigned long long>(label_counts[tg::model::flat]),
                    static_cast<unsigned long long>(label_counts[tg::model::up]));
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "tg_features: %s\n", error.what());
        return 1;
    }
}
