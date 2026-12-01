#pragma once

// ===== trace.h：链路计时观测（DOLL_TRACE 开关） =====
// 只写 stderr，不参与业务；未设 DOLL_TRACE（或设为 0）时零输出。
// 行格式：[trace] <monotonic_s> <组件> <步骤> +<相对耗时ms> <明细>
// 各进程共用 CLOCK_MONOTONIC（steady_clock），多进程日志可直接按时间戳合并。
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace doll::trace {

inline bool enabled() {
    static const bool on = [] {
        const char* value = std::getenv("DOLL_TRACE");
        return value != nullptr && *value != '\0' && *value != '0';
    }();
    return on;
}

inline uint64_t now_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
}

inline void mark(const char* who, const char* what, uint64_t t_ns, uint64_t since_ns = 0) {
    if (!enabled()) return;
    const double t_s = double(t_ns) / 1e9;
    if (since_ns != 0 && t_ns >= since_ns)
        std::fprintf(stderr, "[trace] %.3fs %s %s +%.1fms\n", t_s, who, what,
                     double(t_ns - since_ns) / 1e6);
    else
        std::fprintf(stderr, "[trace] %.3fs %s %s\n", t_s, who, what);
}

inline void markf(const char* who, const char* what, uint64_t t_ns, uint64_t since_ns,
                  const char* fmt, ...) {
    if (!enabled()) return;
    char detail[256] = {};
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(detail, sizeof detail, fmt, args);
    va_end(args);
    const double t_s = double(t_ns) / 1e9;
    if (since_ns != 0 && t_ns >= since_ns)
        std::fprintf(stderr, "[trace] %.3fs %s %s +%.1fms %s\n", t_s, who, what,
                     double(t_ns - since_ns) / 1e6, detail);
    else
        std::fprintf(stderr, "[trace] %.3fs %s %s %s\n", t_s, who, what, detail);
}

}  // namespace doll::trace
