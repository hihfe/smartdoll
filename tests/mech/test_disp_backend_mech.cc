// 01 事件后端机制测（白盒：disp_proactor_interface.h）：epoll 后端的 arm/wait/cancel_fd 契约——
// 基础收发、EOF、大帧短写、同 fd 全双工、取消收口、完成后移出 interest（无空转）。
// 全部用例为 Arrange-Act-Assert 三段式，每段一个具名函数（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include "common/fixture.h"
#include "disp_proactor_interface.h"

using doll::test::ms;
using doll::test::wait_until;

namespace {

constexpr size_t kBigPayloadBytes = 1u << 20;   // 大帧用例载荷（远大于小发送缓冲）

void require_epoll_reactor(std::unique_ptr<disp::detail::Proactor>& slot) {
    slot = disp::detail::make_epoll();
    REQUIRE(slot);
}

void require_socketpair(int& a, int& b) {
    int fds[2] = {-1, -1};
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    a = fds[0];
    b = fds[1];
}

}  // namespace

TEST_CASE("01：epoll 后端基础收发——socketpair 读写各交一个完成项", "[01]") {
    struct Fx {
        int a = -1;
        int b = -1;
        std::unique_ptr<disp::detail::Proactor> proactor;
        std::vector<disp::detail::Completion> out;
        std::array<char, 32> rd_buf{};
        std::array<char, 8> wr_buf{'w', 'o', 'r', 'l', 'd'};
        OpCtx rd_op{};
        OpCtx wr_op{};
        bool rd_armed = false;
        bool wr_armed = false;
        ssize_t peer_wrote = -1;

        ~Fx() {
            if (a >= 0) ::close(a);
            if (b >= 0) ::close(b);
        }
    };

    auto build_epoll_reactor_with_socketpair = [] {
        auto fx = std::make_unique<Fx>();
        require_socketpair(fx->a, fx->b);
        require_epoll_reactor(fx->proactor);
        fx->rd_op.kind = IoKind::kSocketRead;
        fx->rd_op.fd = fx->a;
        fx->rd_op.buf = fx->rd_buf.data();
        fx->rd_op.len = fx->rd_buf.size();
        fx->wr_op.kind = IoKind::kSocketWrite;
        fx->wr_op.fd = fx->a;
        fx->wr_op.buf = fx->wr_buf.data();
        fx->wr_op.len = 5;
        return fx;
    };
    auto run_read_then_write_rounds = [](Fx& fx) {
        fx.rd_armed = fx.proactor->arm(fx.rd_op);
        if (!fx.rd_armed) return;
        fx.peer_wrote = ::write(fx.b, "hello", 5);
        fx.proactor->wait(fx.out);
        fx.wr_armed = fx.proactor->arm(fx.wr_op);
        if (!fx.wr_armed) return;
        fx.proactor->wait(fx.out);
    };
    auto expect_one_read_and_one_write_completion = [](const Fx& fx) {
        REQUIRE(fx.rd_armed);
        REQUIRE(fx.wr_armed);
        REQUIRE(fx.peer_wrote == 5);
        REQUIRE(fx.out.size() == 2);
        REQUIRE(fx.out[0].op == &fx.rd_op);
        REQUIRE(fx.out[0].res == 5);
        REQUIRE(fx.out[1].op == &fx.wr_op);
        REQUIRE(fx.out[1].res == 5);
    };

    auto fx = build_epoll_reactor_with_socketpair();
    run_read_then_write_rounds(*fx);
    expect_one_read_and_one_write_completion(*fx);
}

TEST_CASE("01：epoll 后端 EOF——对端关闭时 read 完成 0 字节透传", "[01]") {
    struct Fx {
        int a = -1;
        int b = -1;
        std::unique_ptr<disp::detail::Proactor> proactor;
        std::vector<disp::detail::Completion> out;
        std::array<char, 16> rd_buf{};
        OpCtx rd_op{};
        bool armed = false;

        ~Fx() {
            if (a >= 0) ::close(a);
            if (b >= 0) ::close(b);
        }
    };

    auto build_reactor_with_armed_read_endpoint = [] {
        auto fx = std::make_unique<Fx>();
        require_socketpair(fx->a, fx->b);
        require_epoll_reactor(fx->proactor);
        fx->rd_op.kind = IoKind::kSocketRead;
        fx->rd_op.fd = fx->a;
        fx->rd_op.buf = fx->rd_buf.data();
        fx->rd_op.len = fx->rd_buf.size();
        return fx;
    };
    auto run_arm_read_then_close_peer = [](Fx& fx) {
        fx.armed = fx.proactor->arm(fx.rd_op);
        if (!fx.armed) return;
        ::close(fx.b);
        fx.b = -1;
        fx.proactor->wait(fx.out);
    };
    auto expect_zero_byte_completion = [](const Fx& fx) {
        REQUIRE(fx.armed);
        REQUIRE(fx.out.size() == 1);
        REQUIRE(fx.out[0].op == &fx.rd_op);
        REQUIRE(fx.out[0].res == 0);
    };

    auto fx = build_reactor_with_armed_read_endpoint();
    run_arm_read_then_close_peer(*fx);
    expect_zero_byte_completion(*fx);
}

TEST_CASE("01：epoll 后端大帧短写——EAGAIN 后续写，写完才报完成", "[01]") {
    struct Fx {
        int a = -1;
        int b = -1;
        std::unique_ptr<disp::detail::Proactor> proactor;
        std::vector<disp::detail::Completion> out;
        std::vector<uint8_t> payload;
        std::vector<uint8_t> drain_buf = std::vector<uint8_t>(16 * 1024);
        OpCtx wr_op{};
        bool armed = false;
        size_t rounds = 0;
        size_t drained = 0;

        ~Fx() {
            if (a >= 0) ::close(a);
            if (b >= 0) ::close(b);
        }
    };

    auto build_reactor_with_tiny_sndbuf = [] {
        auto fx = std::make_unique<Fx>();
        require_socketpair(fx->a, fx->b);
        int sndbuf = 4096;
        REQUIRE(::setsockopt(fx->a, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) == 0);
        fx->payload.resize(kBigPayloadBytes);
        for (size_t i = 0; i < fx->payload.size(); ++i)
            fx->payload[i] = uint8_t((i * 31 + 7) & 0xFF);
        fx->wr_op.kind = IoKind::kSocketWrite;
        fx->wr_op.fd = fx->a;
        fx->wr_op.buf = fx->payload.data();
        fx->wr_op.len = fx->payload.size();
        require_epoll_reactor(fx->proactor);
        return fx;
    };
    auto run_write_until_complete_with_peer_drains = [](Fx& fx) {
        fx.armed = fx.proactor->arm(fx.wr_op);
        if (!fx.armed) return;
        while (fx.out.empty() && fx.rounds < 4096) {
            fx.proactor->wait(fx.out);   // 部分写：本批可能 0 项，pending 与 offset 保留
            ++fx.rounds;
            if (!fx.out.empty()) break;
            const ssize_t got = ::read(fx.b, fx.drain_buf.data(), fx.drain_buf.size());
            if (got > 0) fx.drained += size_t(got);
        }
    };
    auto expect_single_full_length_completion = [](const Fx& fx) {
        REQUIRE(fx.armed);
        REQUIRE(fx.rounds > 1);          // 小发送缓冲：必然经历 EAGAIN 后的续写
        REQUIRE(fx.out.size() == 1);
        REQUIRE(fx.out[0].op == &fx.wr_op);
        REQUIRE(fx.out[0].res == int64_t(fx.payload.size()));
        REQUIRE(fx.drained > 0);
    };

    auto fx = build_reactor_with_tiny_sndbuf();
    run_write_until_complete_with_peer_drains(*fx);
    expect_single_full_length_completion(*fx);
}

TEST_CASE("01：epoll 后端 cancel_fd——在飞单合成 -EBADF silent 完成项并移出", "[01]") {
    struct Fx {
        int a = -1;
        int b = -1;
        std::unique_ptr<disp::detail::Proactor> proactor;
        std::vector<disp::detail::Completion> out;
        std::array<char, 16> rd_buf{};
        OpCtx rd_op{};
        OpCtx rearm_op{};
        bool armed = false;
        size_t first_cancel = 0;
        size_t second_cancel = size_t(-1);
        bool rearm_ok = false;
        size_t third_cancel = 0;

        ~Fx() {
            if (a >= 0) ::close(a);
            if (b >= 0) ::close(b);
        }
    };

    auto build_reactor_with_armed_read = [] {
        auto fx = std::make_unique<Fx>();
        require_socketpair(fx->a, fx->b);
        require_epoll_reactor(fx->proactor);
        for (OpCtx* op : {&fx->rd_op, &fx->rearm_op}) {
            op->kind = IoKind::kSocketRead;
            op->fd = fx->a;
            op->buf = fx->rd_buf.data();
            op->len = fx->rd_buf.size();
        }
        return fx;
    };
    auto run_cancel_then_rearm_then_cancel = [](Fx& fx) {
        fx.armed = fx.proactor->arm(fx.rd_op);
        if (!fx.armed) return;
        fx.first_cancel = fx.proactor->cancel_fd(fx.a, fx.out);   // 收口在飞读单
        fx.second_cancel = fx.proactor->cancel_fd(fx.a, fx.out);  // 已移出 → 0
        fx.rearm_ok = fx.proactor->arm(fx.rearm_op);              // 取消后可重新挂单
        fx.third_cancel = fx.proactor->cancel_fd(fx.a, fx.out);
    };
    auto expect_silent_ebadf_completion_and_rearm = [](const Fx& fx) {
        REQUIRE(fx.armed);
        REQUIRE(fx.first_cancel == 1);
        REQUIRE(fx.second_cancel == 0);
        REQUIRE(fx.rearm_ok);
        REQUIRE(fx.third_cancel == 1);
        REQUIRE(fx.out.size() == 2);
        REQUIRE(fx.out[0].op == &fx.rd_op);
        REQUIRE(fx.out[0].res == -EBADF);
        REQUIRE(fx.out[0].silent);
        REQUIRE(fx.out[1].op == &fx.rearm_op);
        REQUIRE(fx.out[1].res == -EBADF);
        REQUIRE(fx.out[1].silent);
    };

    auto fx = build_reactor_with_armed_read();
    run_cancel_then_rearm_then_cancel(*fx);
    expect_silent_ebadf_completion_and_rearm(*fx);
}

TEST_CASE("01：epoll 后端同 fd 全双工——读/写两张在飞单并存", "[01]") {
    struct Fx {
        int a = -1;
        int b = -1;
        std::unique_ptr<disp::detail::Proactor> proactor;
        std::vector<disp::detail::Completion> out;
        std::array<char, 16> rd_buf{};
        std::array<char, 8> wr_buf{'p', 'i', 'n', 'g'};
        OpCtx rd_op{};
        OpCtx wr_op{};
        bool rd_armed = false;
        bool wr_armed = false;
        ssize_t peer_wrote = -1;
        size_t rounds = 0;

        ~Fx() {
            if (a >= 0) ::close(a);
            if (b >= 0) ::close(b);
        }
    };

    auto build_reactor_with_two_direction_ops = [] {
        auto fx = std::make_unique<Fx>();
        require_socketpair(fx->a, fx->b);
        require_epoll_reactor(fx->proactor);
        fx->rd_op.kind = IoKind::kSocketRead;
        fx->rd_op.fd = fx->a;
        fx->rd_op.buf = fx->rd_buf.data();
        fx->rd_op.len = fx->rd_buf.size();
        fx->wr_op.kind = IoKind::kSocketWrite;
        fx->wr_op.fd = fx->a;
        fx->wr_op.buf = fx->wr_buf.data();
        fx->wr_op.len = 4;
        return fx;
    };
    auto run_arm_both_directions_then_exchange = [](Fx& fx) {
        fx.rd_armed = fx.proactor->arm(fx.rd_op);
        fx.wr_armed = fx.proactor->arm(fx.wr_op);   // 同 fd 另一方向：interest 合并
        if (!fx.rd_armed || !fx.wr_armed) return;
        fx.peer_wrote = ::write(fx.b, "pong", 4);
        while (fx.out.size() < 2 && fx.rounds < 64) {
            fx.proactor->wait(fx.out);
            ++fx.rounds;
        }
    };
    auto expect_read_and_write_both_completed = [](const Fx& fx) {
        REQUIRE(fx.rd_armed);
        REQUIRE(fx.wr_armed);
        REQUIRE(fx.peer_wrote == 4);
        REQUIRE(fx.out.size() == 2);
        int64_t read_res = -1, write_res = -1;
        for (const auto& completion : fx.out) {
            if (completion.op == &fx.rd_op) read_res = completion.res;
            if (completion.op == &fx.wr_op) write_res = completion.res;
        }
        REQUIRE(read_res == 4);
        REQUIRE(write_res == 4);
    };

    auto fx = build_reactor_with_two_direction_ops();
    run_arm_both_directions_then_exchange(*fx);
    expect_read_and_write_both_completed(*fx);
}

TEST_CASE("01：epoll 后端完成后移出 interest——无完成项不空转返回", "[01]") {
    struct Fx {
        int a = -1;
        int b = -1;
        int wake_fd = -1;
        std::unique_ptr<disp::detail::Proactor> proactor;
        std::vector<disp::detail::Completion> out;
        std::vector<disp::detail::Completion> wake_out;
        std::array<char, 8> wr_buf{'o', 'k'};
        std::array<char, 8> wake_buf{};
        OpCtx wr_op{};
        OpCtx wake_op{};
        bool wr_armed = false;
        bool wake_armed = false;
        bool wake_wrote = false;
        bool returned_early = false;
        bool waiter_finished = false;
        std::atomic<bool> waiter_done{false};
        std::atomic<bool> waiter_empty{false};
        std::thread waiter;

        ~Fx() {
            if (waiter.joinable()) waiter.join();
            if (a >= 0) ::close(a);
            if (b >= 0) ::close(b);
            if (wake_fd >= 0) ::close(wake_fd);
        }
    };

    auto build_reactor_with_write_op_and_wake_eventfd = [] {
        auto fx = std::make_unique<Fx>();
        require_socketpair(fx->a, fx->b);
        fx->wake_fd = ::eventfd(0, EFD_NONBLOCK);
        REQUIRE(fx->wake_fd >= 0);
        require_epoll_reactor(fx->proactor);
        fx->wr_op.kind = IoKind::kSocketWrite;
        fx->wr_op.fd = fx->a;
        fx->wr_op.buf = fx->wr_buf.data();
        fx->wr_op.len = 2;
        fx->wake_op.kind = IoKind::kEventFdWake;
        fx->wake_op.fd = fx->wake_fd;
        fx->wake_op.buf = fx->wake_buf.data();
        fx->wake_op.len = sizeof(fx->wake_buf);
        return fx;
    };
    auto run_write_completion_then_probe_for_spurious_return = [](Fx& fx) {
        fx.wr_armed = fx.proactor->arm(fx.wr_op);
        if (!fx.wr_armed) return;
        fx.proactor->wait(fx.out);                 // 写完成：fd 应被移出 interest
        if (fx.out.empty()) return;
        fx.wake_armed = fx.proactor->arm(fx.wake_op);
        if (!fx.wake_armed) return;
        fx.waiter = std::thread([&fx] {
            const size_t got = fx.proactor->wait(fx.wake_out);
            fx.waiter_empty = (got == 0);
            fx.waiter_done = true;
        });
        fx.returned_early = wait_until([&fx] { return fx.waiter_done.load(); }, ms(50));
        const uint64_t one = 1;
        fx.wake_wrote = ::write(fx.wake_fd, &one, sizeof(one)) == ssize_t(sizeof(one));
        fx.waiter_finished = wait_until([&fx] { return fx.waiter_done.load(); }, ms(1000));
        if (fx.waiter.joinable()) fx.waiter.join();
    };
    auto expect_no_spurious_return_and_wake_completion = [](const Fx& fx) {
        REQUIRE(fx.wr_armed);
        REQUIRE(fx.wake_armed);
        REQUIRE(fx.out.size() == 1);
        REQUIRE(fx.out[0].op == &fx.wr_op);
        REQUIRE(fx.out[0].res == 2);
        REQUIRE_FALSE(fx.returned_early);          // 50ms 内返回 = 空转
        REQUIRE_FALSE(fx.waiter_empty.load());
        REQUIRE(fx.wake_wrote);
        REQUIRE(fx.waiter_finished);
        REQUIRE(fx.wake_out.size() == 1);
        REQUIRE(fx.wake_out[0].op == &fx.wake_op);
        REQUIRE(fx.wake_out[0].res == 8);
    };

    auto fx = build_reactor_with_write_op_and_wake_eventfd();
    run_write_completion_then_probe_for_spurious_return(*fx);
    expect_no_spurious_return_and_wake_completion(*fx);
}
