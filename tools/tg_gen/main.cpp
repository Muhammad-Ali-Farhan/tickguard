// tg_gen: write a deterministic synthetic L2 recording (<out>.l2bin + <out>.l2bin.l2chk).
// Same arguments => byte-identical files on every platform.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <string_view>

#include "tickguard/replay/l2_reader.hpp"
#include "tickguard/sim/synthetic_market.hpp"

namespace {

std::uint64_t fnv1a64(const std::vector<std::byte>& bytes) noexcept {
    std::uint64_t hash = 14'695'981'039'346'656'037ULL;
    for (const auto byte : bytes) {
        hash ^= static_cast<std::uint64_t>(std::to_integer<unsigned char>(byte));
        hash *= 1'099'511'628'211ULL;
    }
    return hash;
}

void usage() {
    std::fprintf(stderr,
                 "usage: tg_gen --output PATH.l2bin [--seed N] [--events N]\n"
                 "              [--checkpoint-interval N] [--gap-interval N]\n"
                 "              [--signal-strength PERMILLE (0-500, default 300; 0 = pure noise)]\n");
}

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
        tg::sim::SyntheticConfig config;
        std::string output;
        for (int index = 1; index < argc; ++index) {
            const std::string_view arg = argv[index];
            const bool has_value = index + 1 < argc;
            if (arg == "--output" && has_value) {
                output = argv[++index];
            } else if (arg == "--seed" && has_value) {
                config.seed = parse_u64(argv[++index]);
            } else if (arg == "--events" && has_value) {
                config.events = parse_u64(argv[++index]);
            } else if (arg == "--checkpoint-interval" && has_value) {
                config.checkpoint_interval = parse_u64(argv[++index]);
            } else if (arg == "--gap-interval" && has_value) {
                config.gap_interval = parse_u64(argv[++index]);
            } else if (arg == "--signal-strength" && has_value) {
                config.signal_strength_permille = parse_u64(argv[++index]);
            } else {
                usage();
                return 2;
            }
        }
        if (output.empty()) {
            usage();
            return 2;
        }

        tg::sim::SyntheticMarket market(config);
        const auto& recording = market.generate();
        tg::l2::binary::write_file(output, recording.events());
        tg::l2::binary::write_file(output + ".l2chk", recording.checkpoints());

        std::printf("wrote %s (%zu bytes, %llu events)\n", output.c_str(), recording.events().size(),
                    static_cast<unsigned long long>(recording.event_count()));
        std::printf("wrote %s.l2chk (%zu bytes)\n", output.c_str(), recording.checkpoints().size());
        std::printf("signal_strength_permille=%llu\n",
                    static_cast<unsigned long long>(config.signal_strength_permille));
        std::printf("seed=%llu recording_fnv1a64=%016llx checkpoints_fnv1a64=%016llx\n",
                    static_cast<unsigned long long>(config.seed),
                    static_cast<unsigned long long>(fnv1a64(recording.events())),
                    static_cast<unsigned long long>(fnv1a64(recording.checkpoints())));
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "tg_gen: %s\n", error.what());
        return 1;
    }
}
