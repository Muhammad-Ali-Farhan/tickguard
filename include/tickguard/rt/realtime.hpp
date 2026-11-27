// Real-time setup for the calling thread (QNX and Linux, POSIX API).

#pragma once

#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

#if defined(__QNX__)
#include <sys/neutrino.h>
#endif

namespace tg::rt {

// Run the calling thread under SCHED_FIFO at the given priority.
inline void set_fifo_priority(int priority) {
    sched_param param{};
    param.sched_priority = priority;
    const int error = pthread_setschedparam(pthread_self(), SCHED_FIFO, &param);
    if (error != 0) {
        throw std::runtime_error("pthread_setschedparam(SCHED_FIFO, " + std::to_string(priority) +
                                 ") failed: " + std::strerror(error));
    }
}

// The priority the calling thread is running at right now. On QNX this is
// sched_curpriority, which includes priority inherited from a message sender;
// sched_priority is only the assigned priority.
inline int current_priority() {
    sched_param param{};
    int policy = 0;
    const int error = pthread_getschedparam(pthread_self(), &policy, &param);
    if (error != 0) {
        throw std::runtime_error(std::string("pthread_getschedparam failed: ") + std::strerror(error));
    }
#if defined(__QNX__)
    return param.sched_curpriority;
#else
    return param.sched_priority;
#endif
}

// Restrict the calling thread to one CPU.
inline void pin_to_cpu(unsigned cpu) {
    if (cpu >= 32) {
        throw std::invalid_argument("CPU index must be below 32.");
    }
#if defined(__QNX__)
    const auto runmask = static_cast<std::uintptr_t>(1u << cpu);
    if (ThreadCtl(_NTO_TCTL_RUNMASK, reinterpret_cast<void*>(runmask)) == -1) {
        throw std::runtime_error("ThreadCtl(_NTO_TCTL_RUNMASK, cpu " + std::to_string(cpu) +
                                 ") failed: " + std::strerror(errno));
    }
#else
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    const int error = pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
    if (error != 0) {
        throw std::runtime_error("pthread_setaffinity_np(cpu " + std::to_string(cpu) +
                                 ") failed: " + std::strerror(error));
    }
#endif
}

// The calling thread's current CPU mask (bit i = CPU i).
inline std::uint32_t current_runmask() {
#if defined(__QNX__)
    unsigned mask = 0;  // 0 = read without changing
    if (ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET, &mask) == -1) {
        throw std::runtime_error(std::string("ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET) failed: ") + std::strerror(errno));
    }
    return mask;
#else
    cpu_set_t set;
    CPU_ZERO(&set);
    if (pthread_getaffinity_np(pthread_self(), sizeof(set), &set) != 0) {
        throw std::runtime_error("pthread_getaffinity_np failed");
    }
    std::uint32_t mask = 0;
    for (unsigned cpu = 0; cpu < 32; ++cpu) {
        mask |= CPU_ISSET(cpu, &set) ? (1U << cpu) : 0U;
    }
    return mask;
#endif
}

// Allow the calling thread on a set of CPUs (bit i = CPU i). On QNX 8.0 a mask with
// more than one CPU must match a cluster defined by the system, such as all CPUs.
inline void set_runmask(std::uint32_t mask) {
    if (mask == 0) {
        throw std::invalid_argument("empty CPU mask");
    }
#if defined(__QNX__)
    if (ThreadCtl(_NTO_TCTL_RUNMASK, reinterpret_cast<void*>(static_cast<std::uintptr_t>(mask))) == -1) {
        throw std::runtime_error(std::string("ThreadCtl(_NTO_TCTL_RUNMASK) failed: ") + std::strerror(errno));
    }
#else
    cpu_set_t set;
    CPU_ZERO(&set);
    for (unsigned cpu = 0; cpu < 32; ++cpu) {
        if ((mask >> cpu) & 1U) {
            CPU_SET(cpu, &set);
        }
    }
    const int error = pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
    if (error != 0) {
        throw std::runtime_error(std::string("pthread_setaffinity_np failed: ") + std::strerror(error));
    }
#endif
}

// Lock current and future pages in RAM so page faults cannot add latency.
inline void lock_memory() {
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        throw std::runtime_error(std::string("mlockall failed: ") + std::strerror(errno));
    }
}

}  // namespace tg::rt
