// tg_replay: validate a recording, replay it into the flat order book, and require
// every checkpoint in <recording>.l2chk to match. Prints the final book state.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <string>

#include "tickguard/replay/l2_reader.hpp"
#include "tickguard/replay/replayer.hpp"

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: tg_replay RECORDING.l2bin\n");
        return 2;
    }
    const std::string path = argv[1];
    try {
        const auto recording = tg::l2::binary::read_file(path);
        const auto checkpoint_bytes = tg::l2::binary::read_file(path + ".l2chk");

        const auto started = std::chrono::steady_clock::now();
        const tg::l2::binary::EventCursor header_reader(recording);  // validates layout + CRC
        const auto checkpoints =
            tg::l2::binary::parse_checkpoints(checkpoint_bytes, header_reader.header().created_unix_ns);
        const auto stats = tg::l2::replay_and_verify(recording, checkpoints);
        const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started);

        std::printf("events=%llu snapshots=%llu depth=%llu stale=%llu trades=%llu boundaries=%llu\n",
                    static_cast<unsigned long long>(stats.events),
                    static_cast<unsigned long long>(stats.snapshots),
                    static_cast<unsigned long long>(stats.depth_updates),
                    static_cast<unsigned long long>(stats.stale_skipped),
                    static_cast<unsigned long long>(stats.trades),
                    static_cast<unsigned long long>(stats.boundaries));
        std::printf("checkpoints_verified=%llu/%zu\n",
                    static_cast<unsigned long long>(stats.checkpoints_verified), checkpoints.size());
        std::printf("final_update_id=%llu final_state_hash=%016llx\n",
                    static_cast<unsigned long long>(stats.final_update_id),
                    static_cast<unsigned long long>(stats.final_state_hash));
        std::printf("wall_time_s=%.3f (validation + replay; informational only)\n", elapsed.count());
        std::printf("REPLAY OK\n");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "REPLAY FAILED: %s\n", error.what());
        return 1;
    }
}
