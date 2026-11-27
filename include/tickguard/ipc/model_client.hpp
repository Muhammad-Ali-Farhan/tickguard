// The strategy's side of the model process (QNX only).
//
// Every request carries a kernel timeout (TimerTimeout) that ends at the event's
// deadline, minus a small guard left for the fallback. With the default timer
// tolerance the kernel rounds it up to the next clock tick (1 ms); timer_tolerance_ns
// asks for a tighter one, which measured about 20 us per call in the virtual machine,
// the whole budget (see scripts/diag_tolerance.sh). Whatever the model does -
// stall, run slow, crash - MsgSend() returns by then: with ETIMEDOUT, or with an
// error when the process is gone. Reconnecting after a crash (name_open) never
// happens on an event's budget: the strategy calls maintain() while it is idle.

#pragma once

#if defined(__QNX__)

#include <sys/dispatch.h>
#include <sys/neutrino.h>
#include <time.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>

#include "tickguard/ipc/model_protocol.hpp"
#include "tickguard/strategy/strategy.hpp"
#include "tickguard/time/clock.hpp"

namespace tg::ipc {

class RemoteModelClient {
public:
    struct Options {
        std::uint64_t guard_ns{2'000};               // left for the fallback after a timeout
        std::uint64_t timer_tolerance_ns{0};         // 0: kernel default (timers rounded to the tick)
        std::uint64_t reconnect_interval_ns{1'000'000};
    };

    explicit RemoteModelClient(const Options& options) : options_(options) {}
    RemoteModelClient(const RemoteModelClient&) = delete;
    RemoteModelClient& operator=(const RemoteModelClient&) = delete;
    ~RemoteModelClient() {
        if (coid_ != -1) {
            name_close(coid_);
        }
    }

    // Adapter for strategy::Strategy::set_remote().
    static strategy::RemoteStatus call(void* self, const model::FeatureVector& features,
                                       std::uint64_t deadline_ticks, strategy::RemoteAnswer& answer) {
        return static_cast<RemoteModelClient*>(self)->infer(features, deadline_ticks, answer);
    }

    // Off the hot path: reconnect if the model is down (throttled).
    void maintain() {
        if (coid_ != -1) {
            return;
        }
        const auto now = clock::now();
        if (last_attempt_ != 0 &&
            clock::interval_ns(last_attempt_, now) < static_cast<double>(options_.reconnect_interval_ns)) {
            return;
        }
        last_attempt_ = now;
        coid_ = name_open(ModelName, 0);
        if (coid_ != -1) {
            ++reconnects_;
            if (down_since_ != 0) {
                const double outage = clock::interval_ns(down_since_, clock::now());
                longest_outage_ns_ = outage > longest_outage_ns_ ? outage : longest_outage_ns_;
                down_since_ = 0;
            }
        } else {
            ++failed_reconnects_;
            last_errno_ = errno;
        }
    }

    [[nodiscard]] bool connected() const noexcept { return coid_ != -1; }
    [[nodiscard]] std::uint64_t reconnects() const noexcept { return reconnects_; }
    [[nodiscard]] std::uint64_t failed_reconnects() const noexcept { return failed_reconnects_; }
    [[nodiscard]] int last_errno() const noexcept { return last_errno_; }
    // Longest time from losing the model to talking to its replacement (0 if never lost).
    [[nodiscard]] double longest_outage_ns() const noexcept {
        return down_since_ != 0 ? std::max(longest_outage_ns_, clock::interval_ns(down_since_, clock::now()))
                                : longest_outage_ns_;
    }

    strategy::RemoteStatus infer(const model::FeatureVector& features, std::uint64_t deadline_ticks,
                                 strategy::RemoteAnswer& answer) {
        if (coid_ == -1) {
            return strategy::RemoteStatus::down;
        }
        ModelRequest request;
        request.sequence = ++sequence_;
        for (std::size_t index = 0; index < features.size(); ++index) {
            request.features[index] = features[index];
        }
        if (deadline_ticks != 0) {
            const double remaining = clock::interval_ns(clock::now(), deadline_ticks) -
                                     static_cast<double>(options_.guard_ns);
            if (remaining <= 0) {
                return strategy::RemoteStatus::late;
            }
            if (options_.timer_tolerance_ns != 0) {  // high-resolution timeout for this call
                const std::uint64_t tolerance = options_.timer_tolerance_ns;
                TimerTimeout(CLOCK_MONOTONIC, TIMER_TOLERANCE, nullptr, &tolerance, nullptr);
            }
            const auto timeout = static_cast<std::uint64_t>(remaining);
            TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, nullptr, &timeout, nullptr);
        }
        ModelReply reply;
        if (MsgSend(coid_, &request, sizeof(request), &reply, sizeof(reply)) == -1) {
            if (errno == ETIMEDOUT) {
                return strategy::RemoteStatus::timeout;
            }
            name_close(coid_);  // the model process is gone
            coid_ = -1;
            last_attempt_ = clock::now();
            down_since_ = last_attempt_;
            return strategy::RemoteStatus::down;
        }
        answer.label = reply.sequence == request.sequence ? reply.label : 0xFFFFFFFFU;  // mismatch = invalid
        answer.lots = reply.lots;
        return strategy::RemoteStatus::ok;
    }

private:
    Options options_;
    int coid_{-1};
    std::uint64_t sequence_{0};
    std::uint64_t last_attempt_{0};
    std::uint64_t reconnects_{0};
    std::uint64_t failed_reconnects_{0};
    int last_errno_{0};
    std::uint64_t down_since_{0};
    double longest_outage_ns_{0};
};

}  // namespace tg::ipc

#endif
