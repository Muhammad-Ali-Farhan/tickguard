// Monotonic timestamp source.
// QNX: ClockCycles(), a free-running counter shared by all processes on the
//      machine, so timestamps taken in different processes are comparable.
//      Its rate comes from the system page (qtime->cycles_per_sec).
// Linux: clock_gettime(CLOCK_MONOTONIC) in nanoseconds (rate = 1e9 ticks/s).

#pragma once

#include <cstdint>
#include <ctime>

#if defined(__QNX__)
#include <sys/neutrino.h>
#include <sys/syspage.h>
#endif

namespace tg::clock {

using Ticks = std::uint64_t;

inline Ticks now() noexcept {
#if defined(__QNX__)
    return ClockCycles();
#else
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<Ticks>(ts.tv_sec) * 1'000'000'000ULL + static_cast<Ticks>(ts.tv_nsec);
#endif
}

inline std::uint64_t ticks_per_second() noexcept {
#if defined(__QNX__)
    return SYSPAGE_ENTRY(qtime)->cycles_per_sec;
#else
    return 1'000'000'000ULL;
#endif
}

inline double ns_per_tick() noexcept {
    static const double value = 1e9 / static_cast<double>(ticks_per_second());
    return value;
}

// Convert a tick difference to nanoseconds (for reporting; double keeps ~15
// significant digits, far more than any interval measured here needs).
inline double to_ns(Ticks delta) noexcept {
    return static_cast<double>(delta) * ns_per_tick();
}

// Signed interval (to - from) in nanoseconds. Timestamps read on different CPUs
// can be slightly out of step (notably under virtualization), so `to` may appear
// a few ticks earlier than `from`; the result is then a small negative number
// instead of an unsigned wrap-around to ~1.8e19.
inline double interval_ns(Ticks from, Ticks to) noexcept {
    return static_cast<double>(static_cast<std::int64_t>(to - from)) * ns_per_tick();
}

}  // namespace tg::clock
