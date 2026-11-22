// tg_kill: engage or release the risk gate's kill switch with a QNX pulse.
//   tg_kill          engage (every order is rejected until resumed)
//   tg_kill resume   release

#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "tickguard/ipc/gate_protocol.hpp"

int main(int argc, char** argv) {
    int offset = tg::ipc::KillPulseOffset;
    if (argc == 2 && std::string_view(argv[1]) == "resume") {
        offset = tg::ipc::ResumePulseOffset;
    } else if (argc != 1) {
        std::fprintf(stderr, "usage: tg_kill [resume]\n");
        return 2;
    }
    const int coid = name_open(tg::ipc::GateName, 0);
    if (coid == -1) {
        std::fprintf(stderr, "tg_kill: name_open(%s) failed: %s\n", tg::ipc::GateName, std::strerror(errno));
        return 1;
    }
    if (MsgSendPulse(coid, -1, _PULSE_CODE_MINAVAIL + offset, 0) == -1) {
        std::fprintf(stderr, "tg_kill: MsgSendPulse failed: %s\n", std::strerror(errno));
        name_close(coid);
        return 1;
    }
    name_close(coid);
    std::printf("tg_kill: %s pulse sent\n", offset == tg::ipc::KillPulseOffset ? "kill" : "resume");
    return 0;
}
