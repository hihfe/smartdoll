#pragma once

// ===== pollany.h：多路等待薄壳（纯头文件：syscall 封装，非切面、不占模块号） =====
// 收编散在各模块的 poll + EINTR 重试 + stop 唤醒样板；只管「等到什么」，不管就绪后做什么。
// 语义：
//   · poll 被信号打断（EINTR）内部重试，不向调用方上报；
//   · stop_fd 有 revents（停机唤醒）→ kStop，优先于其余 fd；
//   · 超时 → kTimeout；poll 其他错误 → kError，errno 保留供调用方读取；
//   · 其余 fd 就绪 → kReady，由调用方自查 revents（含 POLLNVAL / POLLHUP）。
// 契约：stop_fd >= 0 时必须已出现在 fds 中（本函数只检查其 revents，不另行追加），
//       stop_fd < 0 表示无停机路径。详见 doc/with.md「与 RAII / 库薄壳 / 纯函数分工」。

#include <poll.h>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <span>

namespace pollany {

enum class Result { kReady, kTimeout, kStop, kError };

inline Result any(std::span<::pollfd> fds, int stop_fd, int timeout_ms) {
    assert(stop_fd < 0 ||
           std::any_of(fds.begin(), fds.end(),
                       [stop_fd](const ::pollfd& fd) { return fd.fd == stop_fd; }));
    for (;;) {
        const int ready = ::poll(fds.data(), nfds_t(fds.size()), timeout_ms);
        if (ready < 0) {
            if (errno == EINTR) continue;   // 信号打断：重试，不误判失败
            return Result::kError;
        }
        if (ready == 0) return Result::kTimeout;
        if (stop_fd >= 0) {
            for (const ::pollfd& fd : fds)
                if (fd.fd == stop_fd && fd.revents != 0) return Result::kStop;
        }
        return Result::kReady;
    }
}

}  // namespace pollany
