// ===== disp_epoll.cc：epoll 后端（Proactor 的老内核实现） =====
// 内部用 Reactor 的就绪机制（epoll_wait）适配出完成项语义（读写在后端 wait 内完成）；
// P1 占位：接口与选择逻辑已就位，收发表 / arm / wait / cancel_fd 按
// doc/epoll-backend.md 与计划 §9 在 P2 落地；占位期 make_epoll 恒返回空，
// DOLL_DISP_BACKEND=epoll 由 disp.cc 的选择器给出明确错误。
#include "disp_backend.h"

namespace disp::detail {

std::unique_ptr<Proactor> make_epoll() { return nullptr; }

}  // namespace disp::detail
