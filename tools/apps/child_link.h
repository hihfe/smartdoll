#pragma once

// ===== child_link.h：子进程接入 hub 的公共装配 =====
// 读 4 个继承环 fd（DOLL_RING_TX_MEMFD/TX_EFD/RX_MEMFD/RX_EFD）→ connect UDS →
// adopt_data_rings → 发 hello notify。hub 收到 hello 后绑定角色并安装自身环。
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

// 从环境变量读 4 个 fd；缺失或非法返回 false（错误信息由调用方报）。
bool read_ring_fds(RingFds& out);

// connect → adopt → before_hello(可选) → hello；成功返回 hub PeerId（>0）。
// before_hello 用于在 hub 放行请求前完成服务端装配（如 ai::serve）。
PeerId join_hub(Ipc&, const std::string& sock, PipeId events, std::string_view role,
                const std::function<void(PeerId)>& before_hello = {});

}  // namespace doll::app
