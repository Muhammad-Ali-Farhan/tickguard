// Real-time setup for the calling thread (QNX and Linux, POSIX API).

#pragma once

#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>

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

// Lock current and future pages in RAM so page faults cannot add latency.
inline void lock_memory() {
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        throw std::runtime_error(std::string("mlockall failed: ") + std::strerror(errno));
    }
}

}  // namespace tg::rt
