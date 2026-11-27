// Messages between the strategy and the model process (tg_model), and the fault
// pulses the injector (tg_inject) sends to the model.

#pragma once

#include <array>
#include <cstdint>

namespace tg::ipc {

inline constexpr const char* ModelName = "tickguard_model";
inline constexpr std::uint16_t ModelMessageType = 0x4002;  // above _IO_MAX, like the gate's

struct ModelRequest {
    std::uint16_t type{ModelMessageType};
    std::uint16_t subtype{0};
    std::uint32_t reserved{0};
    std::uint64_t sequence{0};
    std::array<std::int32_t, 7> features{};
    std::uint32_t pad{0};
};
static_assert(sizeof(ModelRequest) == 48);

struct ModelReply {
    std::uint64_t sequence{0};
    std::uint32_t label{0};  // 0 down, 1 flat, 2 up; anything else is invalid
    std::int32_t lots{1};    // size the model asks for, in lots
};
static_assert(sizeof(ModelReply) == 16);

// Fault pulses: code = _PULSE_CODE_MINAVAIL + offset, value = parameter.
enum class Fault : int {
    crash = 2,    // exit immediately (value ignored)
    hang = 3,     // the next request is never answered; block for value ms first
    slow = 4,     // busy-wait 50 us before every answer for the next value milliseconds
    garbage = 5,  // the next value replies are nonsense (impossible label or huge size)
    heal = 6,     // clear any fault
};

inline constexpr const char* fault_name(Fault fault) noexcept {
    switch (fault) {
        case Fault::crash: return "crash";
        case Fault::hang: return "hang";
        case Fault::slow: return "slow";
        case Fault::garbage: return "garbage";
        case Fault::heal: return "heal";
    }
    return "?";
}

}  // namespace tg::ipc
