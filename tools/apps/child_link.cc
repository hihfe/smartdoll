#include "child_link.h"

#include <cerrno>
#include <cstdlib>

#include <nlohmann/json.hpp>

namespace doll::app {
namespace {

bool parse_fd(const char* name, int& out) {
    const char* text = std::getenv(name);
    if (text == nullptr || *text == '\0') return false;
    char* end = nullptr;
    errno = 0;
    const long value = std::strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value < 0) return false;
    out = int(value);
    return true;
}

}  // namespace

bool read_ring_fds(RingFds& out) {
    return parse_fd("DOLL_RING_TX_MEMFD", out.tx_memfd) &&
           parse_fd("DOLL_RING_TX_EFD", out.tx_efd) &&
           parse_fd("DOLL_RING_RX_MEMFD", out.rx_memfd) &&
           parse_fd("DOLL_RING_RX_EFD", out.rx_efd);
}

PeerId join_hub(Ipc& ipc, const std::string& sock, PipeId events, std::string_view role,
                const std::function<void(PeerId)>& before_hello) {
    RingFds fds;
    if (!read_ring_fds(fds)) return 0;
    const PeerId hub = ipc::connect(ipc, sock, events);
    if (hub == 0) return 0;
    if (!ipc::adopt_data_rings(ipc, hub, fds.tx_memfd, fds.tx_efd, fds.rx_memfd, fds.rx_efd))
        return 0;
    if (before_hello) before_hello(hub);
    IpcMessage hello{};
    hello.body = nlohmann::json{{"hello", std::string(role)}}.dump();
    ipc::notify(ipc, hub, std::move(hello));
    return hub;
}

}  // namespace doll::app
