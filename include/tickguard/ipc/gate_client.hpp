// How the strategy reaches the risk gate.
//   InlineGate: the RiskEngine in the strategy's own process (portable; Linux reference).
//   QnxGate:    the separate tg_gate process via MsgSend()/MsgReply() (QNX only).
// Both apply identical rules, so logic-mode results match between them.

#pragma once

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>

#include "tickguard/ipc/gate_protocol.hpp"
#include "tickguard/risk/risk_engine.hpp"
#include "tickguard/time/clock.hpp"

#if defined(__QNX__)
#include <sys/dispatch.h>
#include <sys/neutrino.h>
#endif

namespace tg::ipc {

class InlineGate {
public:
    explicit InlineGate(const risk::Limits& limits = {}) : engine_(limits) {}

    risk::Verdict submit(const risk::Order& order) noexcept {
        return engine_.check(order, static_cast<std::uint64_t>(clock::to_ns(clock::now())));
    }

private:
    risk::RiskEngine engine_;
};

#if defined(__QNX__)
class QnxGate {
public:
    QnxGate() {
        coid_ = name_open(GateName, 0);
        if (coid_ == -1) {
            throw std::runtime_error(std::string("name_open(") + GateName + "): " + std::strerror(errno) +
                                     " (is tg_gate running?)");
        }
    }
    QnxGate(const QnxGate&) = delete;
    QnxGate& operator=(const QnxGate&) = delete;
    ~QnxGate() { name_close(coid_); }

    risk::Verdict submit(const risk::Order& order) {
        OrderRequest request;
        request.client_order_id = ++next_id_;
        request.side = static_cast<std::uint16_t>(order.side);
        request.price = order.price;
        request.quantity = order.quantity;
        request.sent_ticks = clock::now();
        OrderReply reply;
        if (MsgSend(coid_, &request, sizeof(request), &reply, sizeof(reply)) == -1) {
            throw std::runtime_error(std::string("MsgSend to gate failed: ") + std::strerror(errno));
        }
        return static_cast<risk::Verdict>(reply.verdict);
    }

private:
    int coid_{-1};
    std::uint64_t next_id_{0};
};
#endif

}  // namespace tg::ipc
