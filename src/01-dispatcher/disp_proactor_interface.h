#pragma once

// ===== disp_proactor_interface.h：01 事件后端内部接口（Proactor） =====
// 两种后端（io_uring / epoll）只在本接口后面实现；库类型（SQE/CQE、epoll_event）
// 不出各自翻译单元，disp.cc 只见本文件。结构/契约/不变量见 doc/epoll-backend.md。
// 命名口径：接口是 Proactor（提交操作 → 收完成项）；io_uring 原生 Proactor，
// epoll 用 Reactor 的就绪机制适配出同一套完成项语义（读写在后端 wait 内完成）。
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "disp.h"

namespace disp::detail {

struct Completion {          // 完成项归一：res ≥0 = 字节数，<0 = -errno
    int64_t res;
    OpCtx*  op;              // 票根：指向 OpTable 内条目（地址稳定；后端不拥有）
    bool    silent = false;  // 关闭收口：只结账，不翻事件
};

class Proactor {              // 事件后端：挂单 / 等完成 / 关闭收口
public:
    virtual ~Proactor() = default;
    virtual bool   arm(OpCtx& op) = 0;                      // 挂一张申请单（SQ 满/同向占用/fd 无效等失败返回 false）
    virtual size_t wait(std::vector<Completion>& out) = 0;  // 提交已挂单，阻塞到 ≥1 完成，追加到 out
    virtual size_t cancel_fd(int fd, std::vector<Completion>& out) {   // 关闭前收口：在飞单合成 silent 完成项
        (void)fd;
        (void)out;
        return 0;                                           // 默认空实现：io_uring 由内核完成项收口
    }
    virtual const char* name() const = 0;                   // 诊断用：不参与业务分支
};

std::unique_ptr<Proactor> make_uring();   // 不可用（无 liburing / 建环失败）返回 nullptr
std::unique_ptr<Proactor> make_epoll();   // 不可用返回 nullptr（P1 占位，P2 落地）

}  // namespace disp::detail
