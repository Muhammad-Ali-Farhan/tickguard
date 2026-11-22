// Real-time helpers, and on QNX the kernel behaviour the priority-inversion
// experiment depends on: a message receiver runs at the sender's priority unless
// its channel was created with _NTO_CHF_FIXED_PRIORITY.

#include <pthread.h>
#include <sched.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>

#include "test_framework.hpp"
#include "tickguard/rt/realtime.hpp"

#if defined(__QNX__)
#include <sys/neutrino.h>
#endif

TG_TEST(current_priority_reads_the_calling_thread) {
    int priority = -1;
    std::thread worker([&] { priority = tg::rt::current_priority(); });
    worker.join();
    TG_CHECK(priority >= 0);
}

#if !defined(__QNX__)
TG_TEST(pin_to_cpu_restricts_the_thread_to_one_cpu) {
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    TG_CHECK(sched_getaffinity(0, sizeof(allowed), &allowed) == 0);
    unsigned first = 0;
    while (first < 32 && !CPU_ISSET(first, &allowed)) {
        ++first;
    }
    TG_CHECK(first < 32);

    bool only_that_cpu = false;
    int running_on = -1;
    std::thread worker([&] {
        tg::rt::pin_to_cpu(first);
        cpu_set_t now;
        CPU_ZERO(&now);
        pthread_getaffinity_np(pthread_self(), sizeof(now), &now);
        only_that_cpu = CPU_COUNT(&now) == 1 && CPU_ISSET(first, &now);
        running_on = sched_getcpu();
    });
    worker.join();
    TG_CHECK(only_that_cpu);
    TG_CHECK(running_on == static_cast<int>(first));
}
#endif

TG_TEST(pin_to_cpu_rejects_out_of_range_index) {
    TG_CHECK(tg::test::throws([] { tg::rt::pin_to_cpu(32); }));
}

#if defined(__QNX__)
namespace {

// A server thread at FIFO 10 receives one message from a client thread at FIFO 30
// and replies with the priority it was running at while holding the message.
int priority_while_serving(bool fixed_priority) {
    unsigned flags = _NTO_CHF_PRIVATE;  // this process only; no public-channel ability needed
    if (fixed_priority) {
        flags |= _NTO_CHF_FIXED_PRIORITY;
    }
    const int chid = ChannelCreate(flags);
    if (chid == -1) {
        throw std::runtime_error(std::string("ChannelCreate failed: ") + std::strerror(errno));
    }

    std::string server_error;
    std::thread server([&] {
        try {
            tg::rt::set_fifo_priority(10);
            std::uint32_t request = 0;
            const auto rcvid = MsgReceive(chid, &request, sizeof(request), nullptr);
            if (rcvid <= 0) {
                throw std::runtime_error("MsgReceive did not return a message");
            }
            const int served = tg::rt::current_priority();
            MsgReply(rcvid, EOK, &served, sizeof(served));
        } catch (const std::exception& error) {
            server_error = error.what();
        }
    });

    int served = -1;
    std::string client_error;
    std::thread client([&] {
        try {
            tg::rt::set_fifo_priority(30);
            const int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
            if (coid == -1) {
                throw std::runtime_error(std::string("ConnectAttach failed: ") + std::strerror(errno));
            }
            const std::uint32_t request = 1;
            if (MsgSend(coid, &request, sizeof(request), &served, sizeof(served)) == -1) {
                throw std::runtime_error(std::string("MsgSend failed: ") + std::strerror(errno));
            }
            ConnectDetach(coid);
        } catch (const std::exception& error) {
            client_error = error.what();
        }
    });
    client.join();
    server.join();
    ChannelDestroy(chid);
    if (!server_error.empty() || !client_error.empty()) {
        throw std::runtime_error("server: " + server_error + " client: " + client_error);
    }
    return served;
}

}  // namespace

TG_TEST(qnx_receiver_inherits_the_sender_priority) {
    TG_CHECK(priority_while_serving(false) == 30);
}

TG_TEST(qnx_fixed_priority_channel_keeps_the_receiver_priority) {
    TG_CHECK(priority_while_serving(true) == 10);
}
#endif
