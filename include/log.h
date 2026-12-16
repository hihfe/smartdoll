#pragma once

#include <fcntl.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>

#include "trace.h"

namespace doll::log {

inline bool enabled() {
    const char* value = std::getenv("DOLL_LOG_FILE");
    return value != nullptr && *value != '\0';
}

inline std::string format_detail(const char* fmt, va_list args) {
    char detail[256] = {};
    if (fmt != nullptr) std::vsnprintf(detail, sizeof detail, fmt, args);
    return detail;
}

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

}
