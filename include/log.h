#pragma once

// ===== log.h：关键信息日志（DOLL_LOG_FILE 开关，纯头文件） =====
// 只写日志文件，不参与业务、不改协议、不写分支；未设 DOLL_LOG_FILE（或设为空）时零输出。
// 各进程独立 O_APPEND 打开同一文件，每行一次 write()，行不撕裂；多进程可按时间戳合并。
// 行格式：[log] <monotonic_s> <pid> <who> <what> <detail>
// 时间戳复用 trace.h 的 steady_clock，与 [trace] 行同轴。
#include <fcntl.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>

#include "trace.h"

namespace doll::log {

// 每次读环境变量（日志点稀疏，getenv 开销可忽略）：测试可在同进程内切换开关。
inline bool enabled() {
    const char* value = std::getenv("DOLL_LOG_FILE");
    return value != nullptr && *value != '\0';
}

// 转换：明细格式化（纯函数，无系统调用）
inline std::string format_detail(const char* fmt, va_list args) {
    char detail[256] = {};
    if (fmt != nullptr) std::vsnprintf(detail, sizeof detail, fmt, args);
    return detail;
}

// 转换：整行格式化（纯函数，无系统调用）
inline std::string format_line(const char* who, const char* what, const std::string& detail) {
    char line[512] = {};
    if (detail.empty())
        std::snprintf(line, sizeof line, "[log] %.3fs %d %s %s\n",
                      double(trace::now_ns()) / 1e9, int(::getpid()), who, what);
    else
        std::snprintf(line, sizeof line, "[log] %.3fs %d %s %s %s\n",
                      double(trace::now_ns()) / 1e9, int(::getpid()), who, what,
                      detail.c_str());
    return line;
}

// 目标文件：路径变化时重开（O_APPEND 保证多进程追加不覆盖、进程内单次 write 不撕裂）。
// 打开失败静默降级为零输出，不影响业务。
inline int sink_fd() {
    static std::mutex lock;
    static std::string opened_path;
    static int fd = -1;
    const char* path = std::getenv("DOLL_LOG_FILE");
    if (path == nullptr || *path == '\0') return -1;
    std::lock_guard guard(lock);
    if (fd >= 0 && opened_path == path) return fd;
    if (fd >= 0) ::close(fd);
    fd = ::open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    opened_path = fd >= 0 ? path : "";
    return fd;
}

// 执行：单次 write 落盘（O_APPEND 下行不撕裂）
inline void write_line(const std::string& line) {
    const int fd = sink_fd();
    if (fd < 0) return;
    (void)::write(fd, line.data(), line.size());
}

inline void mark(const char* who, const char* what) {
    if (enabled()) write_line(format_line(who, what, ""));
}

inline void markf(const char* who, const char* what, const char* fmt, ...) {
    if (!enabled()) return;
    va_list args;
    va_start(args, fmt);
    const std::string detail = format_detail(fmt, args);
    va_end(args);
    write_line(format_line(who, what, detail));
}

}  // namespace doll::log
