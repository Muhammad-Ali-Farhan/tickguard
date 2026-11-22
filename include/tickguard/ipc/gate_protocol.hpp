// Wire format between the strategy (client) and the risk gate (server).
// Plain fixed-layout structs copied by the kernel during MsgSend/MsgReply.

#pragma once

#include <cstdint>
#include <type_traits>

#include "tickguard/risk/risk_engine.hpp"

namespace tg::ipc {

// Registered under /dev/name/local/ by name_attach().
inline constexpr const char* GateName = "tickguard_gate";

// Application message types must lie above the system range 0.._IO_MAX (511).
inline constexpr std::uint16_t OrderMessageType = 0x4001;

// Pulse codes, as offsets from _PULSE_CODE_MINAVAIL.
inline constexpr int KillPulseOffset = 0;
inline constexpr int ResumePulseOffset = 1;

// OrderReply::gate_flags bits.
inline constexpr std::uint16_t GateFlagFixedPriority = 1;   // channel has _NTO_CHF_FIXED_PRIORITY
inline constexpr std::uint16_t GateFlagReportsPriority = 2; // served_priority is filled in

struct OrderRequest {
    std::uint16_t type{OrderMessageType};
    std::uint16_t side{0};            // risk::Side
    std::uint32_t reserved{0};
    std::uint64_t client_order_id{0};
    std::int64_t price{0};
    std::uint64_t quantity{0};
    std::uint64_t sent_ticks{0};      // client clock::now() just before sending
};

struct OrderReply {
    std::uint64_t client_order_id{0};
    std::uint32_t verdict{0};         // risk::Verdict
    std::uint16_t gate_flags{0};      // GateFlag* bits
    std::uint16_t served_priority{0}; // priority the gate thread ran at for this request
    std::uint64_t gate_received_ticks{0};
    std::uint64_t kill_engaged_ticks{0};  // 0 unless the kill switch is engaged
    std::int64_t position_after{0};
};

static_assert(std::is_trivially_copyable_v<OrderRequest> && sizeof(OrderRequest) == 40);
static_assert(std::is_trivially_copyable_v<OrderReply> && sizeof(OrderReply) == 40);

}  // namespace tg::ipc
