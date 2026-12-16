#pragma once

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
            if (errno == EINTR) continue;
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

}
