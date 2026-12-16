#include "disp_proactor_interface.h"

#include <fcntl.h>
#include <sys/epoll.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

namespace disp::detail {

namespace {

struct Pending {
    OpCtx* op = nullptr;
    size_t off = 0;
};

struct Slot {
    Pending rd;
    Pending wr;
    bool    added = false;
};

}

class EpollReactor final : public Proactor {
    static constexpr int kBatchEvents = 64;

    int epfd_ = -1;
    std::unordered_map<int, Slot> slots_;
    std::array<epoll_event, kBatchEvents> events_{};

    bool sync_fd(int fd) {
        auto it = slots_.find(fd);
        if (it == slots_.end()) return true;
        const uint32_t mask = (it->second.rd.op ? EPOLLIN : 0u) |
                              (it->second.wr.op ? EPOLLOUT : 0u);
        if (mask == 0) {
            if (it->second.added) (void)::epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr);
            slots_.erase(it);
            return true;
        }
        epoll_event ev{};
        ev.events = mask;
        ev.data.fd = fd;
        if (::epoll_ctl(epfd_, it->second.added ? EPOLL_CTL_MOD : EPOLL_CTL_ADD, fd, &ev) < 0)
            return false;
        it->second.added = true;
        return true;
    }

    void read_ready(int fd, std::vector<Completion>& out) {
        Slot& slot = slots_.at(fd);
        OpCtx* op = slot.rd.op;
        const ssize_t rc = ::read(fd, op->buf, op->len);
        if (rc >= 0) {
            slot.rd.op = nullptr;
            out.push_back(Completion{int64_t(rc), op});
        } else if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        } else {
            const int err = errno;
            slot.rd.op = nullptr;
            out.push_back(Completion{-int64_t(err), op});
        }
    }

    void write_ready(int fd, std::vector<Completion>& out) {
        Slot& slot = slots_.at(fd);
        OpCtx* op = slot.wr.op;
        while (slot.wr.off < op->len) {
            auto* next = static_cast<uint8_t*>(op->buf) + slot.wr.off;
            const ssize_t rc = ::write(fd, next, op->len - slot.wr.off);
            if (rc > 0) {
                slot.wr.off += size_t(rc);
                continue;
            }
            if (rc < 0 && errno == EINTR) continue;
            if (rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            const int err = rc < 0 ? errno : EIO;
            slot.wr.op = nullptr;
            slot.wr.off = 0;
            out.push_back(Completion{-int64_t(err), op});
            return;
        }
        slot.wr.op = nullptr;
        slot.wr.off = 0;
        out.push_back(Completion{int64_t(op->len), op});
    }

public:
    explicit EpollReactor(int epfd) : epfd_(epfd) {}
    ~EpollReactor() override {
        if (epfd_ >= 0) ::close(epfd_);
    }

    bool arm(OpCtx& op) override {
        if (op.fd < 0) return false;
        const int flags = ::fcntl(op.fd, F_GETFL, 0);
        if (flags < 0) return false;
        if (!(flags & O_NONBLOCK) && ::fcntl(op.fd, F_SETFL, flags | O_NONBLOCK) < 0)
            return false;
        Slot& slot = slots_[op.fd];
        Pending& pending = op.kind == IoKind::kSocketWrite ? slot.wr : slot.rd;
        if (pending.op) return false;
        pending.op = &op;
        pending.off = 0;
        if (sync_fd(op.fd)) return true;
        pending.op = nullptr;
        if (!slot.rd.op && !slot.wr.op) slots_.erase(op.fd);
        return false;
    }

    size_t wait(std::vector<Completion>& out) override {
        int ready;
        do {
            ready = ::epoll_wait(epfd_, events_.data(), kBatchEvents, -1);
        } while (ready < 0 && errno == EINTR);
        if (ready <= 0) return 0;
        const size_t before = out.size();
        for (int i = 0; i < ready; ++i) {
            const int fd = events_[i].data.fd;
            const uint32_t flags = events_[i].events;
            auto it = slots_.find(fd);
            if (it == slots_.end()) continue;
            const bool readable = it->second.rd.op &&
                                  (flags & (EPOLLIN | EPOLLHUP | EPOLLERR));
            const bool writable = it->second.wr.op &&
                                  (flags & (EPOLLOUT | EPOLLHUP | EPOLLERR));
            if (readable) read_ready(fd, out);
            if (writable) write_ready(fd, out);
            (void)sync_fd(fd);
        }
        return out.size() - before;
    }

    size_t cancel_fd(int fd, std::vector<Completion>& out) override {
        auto it = slots_.find(fd);
        if (it == slots_.end()) return 0;
        if (it->second.added) (void)::epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr);
        size_t cancelled = 0;
        if (it->second.rd.op) {
            out.push_back(Completion{-EBADF, it->second.rd.op, true});
            ++cancelled;
        }
        if (it->second.wr.op) {
            out.push_back(Completion{-EBADF, it->second.wr.op, true});
            ++cancelled;
        }
        slots_.erase(it);
        return cancelled;
    }

    const char* name() const override { return "epoll"; }
};

std::unique_ptr<Proactor> make_epoll() {
    const int epfd = ::epoll_create1(EPOLL_CLOEXEC);
    if (epfd < 0) return nullptr;
    return std::make_unique<EpollReactor>(epfd);
}

}
