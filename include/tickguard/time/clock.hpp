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

// Convert a tick difference to nanoseconds (for reporting; double keeps ~15
// significant digits, far more than any interval measured here needs).
inline double to_ns(Ticks delta) noexcept {
    static const double ns_per_tick = 1e9 / static_cast<double>(ticks_per_second());
    return static_cast<double>(delta) * ns_per_tick;
}

}  // namespace tg::clock
