#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "ipc.h"

namespace doll::app {

struct RingFds {
    int tx_memfd = -1;
    int tx_efd = -1;
    int rx_memfd = -1;
    int rx_efd = -1;
};

bool read_ring_fds(RingFds& out);

PeerId join_hub(Ipc&, const std::string& sock, PipeId events, std::string_view role,
                const std::function<void(PeerId)>& before_hello = {});

}
