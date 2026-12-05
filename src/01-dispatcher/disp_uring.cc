// ===== disp_uring.cc：io_uring 后端（Proactor 的默认实现） =====
// liburing 类型只住本翻译单元；DOLL_HAS_URING 未定义（无 liburing 的构建）时
// make_uring 返回空，由 disp.cc 的选择器退往后端或给出明确错误。
#include "disp_proactor_interface.h"

#ifdef DOLL_HAS_URING

#include <liburing.h>

namespace disp::detail {

namespace {

class Ring {                 // liburing 薄壳（RAII + 不可再拆的库封装，不出本翻译单元）
    io_uring ring_{};
    bool ok_ = false;

public:
    bool init(unsigned entries) {
        ok_ = io_uring_queue_init(entries, &ring_, 0) >= 0;
        return ok_;
    }
    io_uring_sqe* get_sqe() { return ok_ ? io_uring_get_sqe(&ring_) : nullptr; }

    template <class F>
    unsigned for_each_cqe(F&& visit) {
        unsigned head = 0, count = 0;
        struct io_uring_cqe* cqe;
        io_uring_for_each_cqe(&ring_, head, cqe) {
            visit(*cqe);
            ++count;
        }
        return count;
    }
    void advance(unsigned count) { io_uring_cq_advance(&ring_, count); }
    void submit_and_wait(unsigned count) { io_uring_submit_and_wait(&ring_, count); }
    ~Ring() {
        if (ok_) io_uring_queue_exit(&ring_);
    }
};

}  // namespace

class UringProactor final : public Proactor {
    Ring ring_;

public:
    bool init(unsigned entries) { return ring_.init(entries); }

    bool arm(OpCtx& op) override {
        io_uring_sqe* sqe = ring_.get_sqe();
        if (!sqe) return false;
        // 读写按 IO 形分派（timerfd/eventfd/读单统一 read 形；socket 写必须 write 形，否则变成收数据）
        if (op.kind == IoKind::kSocketWrite)
            io_uring_prep_write(sqe, op.fd, op.buf, op.len, 0);
        else
            io_uring_prep_read(sqe, op.fd, op.buf, op.len, 0);
        io_uring_sqe_set_data64(sqe, uint64_t(&op));     // 票根 = 表内条目指针
        return true;
    }

    size_t wait(std::vector<Completion>& out) override {
        ring_.submit_and_wait(1);                        // 提交已挂单，等 ≥1 完成
        unsigned harvested = ring_.for_each_cqe([&](const io_uring_cqe& cqe) {
            out.push_back(Completion{int64_t(cqe.res),
                                     reinterpret_cast<OpCtx*>(cqe.user_data)});
        });
        ring_.advance(harvested);                        // 收割完立刻归还槽位
        return harvested;
    }

    const char* name() const override { return "io_uring"; }
};

std::unique_ptr<Proactor> make_uring() {
    auto proactor = std::make_unique<UringProactor>();
    if (!proactor->init(256)) return nullptr;
    return proactor;
}

}  // namespace disp::detail

#else   // !DOLL_HAS_URING：无 liburing 的构建（老内核板子走 epoll）

namespace disp::detail {
std::unique_ptr<Proactor> make_uring() { return nullptr; }
}  // namespace disp::detail

#endif
