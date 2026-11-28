// tg_inject: make the model process fail on a schedule (QNX only).
// Every --interval-ms it sends the next fault in turn (slow, garbage, hang) as a
// pulse to tg_model, for --duration-ms. At --crash-at-ms (0 = never) it makes the
// model crash instead, then waits for the supervisor to restart it and reconnects.

#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <time.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "tickguard/ipc/model_protocol.hpp"
#include "tickguard/rt/realtime.hpp"
#include "tickguard/time/clock.hpp"

namespace {

using tg::ipc::Fault;

std::uint64_t parse_u64(const char* text) {
    char* end = nullptr;
    const auto value = std::strtoull(text, &end, 10);
    if (end == text || *end != '\0') {
        throw std::invalid_argument(std::string("not a number: ") + text);
    }
    return value;
}

void sleep_ms(std::uint64_t ms) {
    timespec request{static_cast<time_t>(ms / 1000), static_cast<long>((ms % 1000) * 1'000'000)};
    while (nanosleep(&request, &request) == -1 && errno == EINTR) {
    }
}

}  // namespace

int main(int argc, char** argv) {
    try {
        std::uint64_t duration_ms = 5'000;
        std::uint64_t interval_ms = 50;
        std::uint64_t start_delay_ms = 300;
        std::uint64_t crash_at_ms = 0;
        bool crashed = false;
        int hang_ms = 20;
        int slow_ms = 10;
        int garbage_replies = 40;
        int priority = 40;
        int cpu = -1;
        bool verbose = false;
        for (int index = 1; index < argc; ++index) {
            const std::string_view arg = argv[index];
            const bool has_value = index + 1 < argc;
            if (arg == "--duration-ms" && has_value) {
                duration_ms = parse_u64(argv[++index]);
            } else if (arg == "--interval-ms" && has_value) {
                interval_ms = parse_u64(argv[++index]);
            } else if (arg == "--crash-at-ms" && has_value) {
                crash_at_ms = parse_u64(argv[++index]);
            } else if (arg == "--start-delay-ms" && has_value) {
                start_delay_ms = parse_u64(argv[++index]);
            } else if (arg == "--hang-ms" && has_value) {
                hang_ms = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--slow-ms" && has_value) {
                slow_ms = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--garbage-replies" && has_value) {
                garbage_replies = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--priority" && has_value) {
                priority = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--cpu" && has_value) {
                cpu = static_cast<int>(parse_u64(argv[++index]));
            } else if (arg == "--verbose") {
                verbose = true;
            } else {
                std::fprintf(stderr,
                             "usage: tg_inject [--duration-ms N] [--interval-ms N] [--crash-at-ms N] [--start-delay-ms N] [--hang-ms N]\n"
                             "                 [--slow-ms N] [--garbage-replies N] [--priority N] [--cpu N] [--verbose]\n");
                return 2;
            }
        }
        if (interval_ms == 0) {
            throw std::invalid_argument("--interval-ms must be positive");
        }
        if (cpu >= 0) {
            tg::rt::pin_to_cpu(static_cast<unsigned>(cpu));
        }
        if (priority > 0) {
            tg::rt::set_fifo_priority(priority);
        }

        const std::vector<Fault> cycle{Fault::slow, Fault::garbage, Fault::hang};
        std::uint64_t sent[8] = {};
        std::uint64_t skipped = 0;
        int first_open_errno = 0;
        int first_pulse_errno = 0;
        int coid = -1;
        sleep_ms(start_delay_ms);
        const auto start = tg::clock::now();
        std::uint64_t round = 0;
        for (;;) {
            const double elapsed_ms = tg::clock::interval_ns(start, tg::clock::now()) / 1e6;
            if (elapsed_ms >= static_cast<double>(duration_ms)) {
                break;
            }
            const bool crash_now = crash_at_ms != 0 && !crashed && elapsed_ms >= static_cast<double>(crash_at_ms);
            const Fault fault = crash_now ? Fault::crash : cycle.at(round % cycle.size());
            if (coid == -1) {
                coid = name_open(tg::ipc::ModelName, 0);  // after a crash: the restarted model
                if (coid == -1 && first_open_errno == 0) {
                    first_open_errno = errno;
                }
            }
            const int value = fault == Fault::hang ? hang_ms
                              : fault == Fault::slow ? slow_ms
                              : fault == Fault::garbage ? garbage_replies
                                                        : 0;
            const auto say = [&](const char* what) {
                if (verbose) {
                    std::printf("tg_inject: [%5.1f s] %s\n", elapsed_ms / 1e3, what);
                    std::fflush(stdout);
                }
            };
            if (fault == Fault::crash && coid != -1) {
                say("crash the model");  // before the pulse, so this line comes before the model's own
            }
            if (coid == -1 || MsgSendPulse(coid, -1, _PULSE_CODE_MINAVAIL + static_cast<int>(fault), value) == -1) {
                if (coid != -1 && first_pulse_errno == 0) {
                    first_pulse_errno = errno;
                }
                ++skipped;  // model not (yet) back: try again next round
                say("the model is not back yet, nothing to send");
                if (coid != -1) {
                    name_close(coid);
                    coid = -1;
                }
            } else {
                ++sent[static_cast<int>(fault)];
                char line[96];
                if (fault == Fault::crash) {
                    line[0] = '\0';  // already said
                } else if (fault == Fault::hang) {
                    std::snprintf(line, sizeof(line), "freeze the model for %d ms", value);
                } else if (fault == Fault::slow) {
                    std::snprintf(line, sizeof(line), "slow the model down for %d ms", value);
                } else {
                    std::snprintf(line, sizeof(line), "make the model answer garbage %d times", value);
                }
                if (line[0] != '\0') {
                    say(line);
                }
                if (fault == Fault::crash) {
                    crashed = true;
                    name_close(coid);
                    coid = -1;
                } else {
                    ++round;
                }
            }
            sleep_ms(interval_ms);
        }
        if (coid == -1) {
            coid = name_open(tg::ipc::ModelName, 0);
        }
        if (coid != -1) {
            MsgSendPulse(coid, -1, _PULSE_CODE_MINAVAIL + static_cast<int>(Fault::heal), 0);
            name_close(coid);
        }
        std::printf("tg_inject: faults injected: crash=%llu hang=%llu slow=%llu garbage=%llu (skipped %llu while the model "
                    "was restarting)\n",
                    static_cast<unsigned long long>(sent[static_cast<int>(Fault::crash)]),
                    static_cast<unsigned long long>(sent[static_cast<int>(Fault::hang)]),
                    static_cast<unsigned long long>(sent[static_cast<int>(Fault::slow)]),
                    static_cast<unsigned long long>(sent[static_cast<int>(Fault::garbage)]),
                    static_cast<unsigned long long>(skipped));
        if (first_open_errno != 0 || first_pulse_errno != 0) {
            std::printf("tg_inject: first reconnect failure: name_open %s, MsgSendPulse %s\n",
                        first_open_errno != 0 ? std::strerror(first_open_errno) : "ok",
                        first_pulse_errno != 0 ? std::strerror(first_pulse_errno) : "ok");
        }
        std::printf("tg_inject: fault parameters: hang %d ms, 50 us per answer for %d ms, %d nonsense replies\n",
                    hang_ms, slow_ms, garbage_replies);
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "tg_inject: %s\n", error.what());
        return 1;
    }
}
