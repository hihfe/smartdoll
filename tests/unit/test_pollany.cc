// pollany 薄壳单测：fd 就绪 / 超时 / 停机唤醒 / 无停机路径 / poll 错误。
// 全部用例为 Arrange-Act-Assert 三段式（doc/testing.md）。

#include <catch2/catch_test_macros.hpp>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>

#include "pollany.h"

namespace {

volatile sig_atomic_t g_alarm_count = 0;

void count_alarm(int) { g_alarm_count = 1; }

// 一对管道 fd 的 RAII：夹具析构即关闭，用例崩在断言上也不泄漏。
struct PipePair {
    int read_fd = -1;
    int write_fd = -1;

    PipePair() = default;
    PipePair(const PipePair&) = delete;
    PipePair& operator=(const PipePair&) = delete;
    ~PipePair() {
        if (read_fd >= 0) ::close(read_fd);
        if (write_fd >= 0) ::close(write_fd);
    }

    void make() {
        int fds[2] = {-1, -1};
        REQUIRE(::pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0);
        read_fd = fds[0];
        write_fd = fds[1];
    }

    void write_byte() {
        const char byte = 'x';
        REQUIRE(::write(write_fd, &byte, 1) == 1);
    }
};

// eventfd 停机唤醒 fd 的 RAII。
struct StopFd {
    int fd = -1;

    StopFd() = default;
    StopFd(const StopFd&) = delete;
    StopFd& operator=(const StopFd&) = delete;
    ~StopFd() {
        if (fd >= 0) ::close(fd);
    }

    void make() {
        fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        REQUIRE(fd >= 0);
    }

    void wake() {
        const uint64_t one = 1;
        REQUIRE(::write(fd, &one, sizeof one) == ssize_t(sizeof one));
    }
};

}  // namespace

TEST_CASE("pollany：数据 fd 可读 → kReady 且 revents 标 POLLIN", "[pollany]") {
    struct Fx {
        PipePair pipe;
        std::array<::pollfd, 1> fds{};
        pollany::Result result{};
    };

    auto build_readable_pipe = [] {
        auto fx = std::make_unique<Fx>();
        fx->pipe.make();
        fx->pipe.write_byte();
        fx->fds[0] = {fx->pipe.read_fd, POLLIN, 0};
        return fx;
    };
    auto run_wait_readable = [](Fx& fx) {
        fx.result = pollany::any(fx.fds, -1, 1000);
    };
    auto expect_ready_with_pollin = [](const Fx& fx) {
        REQUIRE(fx.result == pollany::Result::kReady);
        REQUIRE((fx.fds[0].revents & POLLIN) != 0);
    };

    auto fx = build_readable_pipe();
    run_wait_readable(*fx);
    expect_ready_with_pollin(*fx);
}

TEST_CASE("pollany：无事件且超时到期 → kTimeout", "[pollany]") {
    struct Fx {
        PipePair pipe;
        std::array<::pollfd, 1> fds{};
        pollany::Result result{};
    };

    auto build_idle_pipe = [] {
        auto fx = std::make_unique<Fx>();
        fx->pipe.make();
        fx->fds[0] = {fx->pipe.read_fd, POLLIN, 0};
        return fx;
    };
    auto run_wait_with_short_timeout = [](Fx& fx) {
        fx.result = pollany::any(fx.fds, -1, 50);
    };
    auto expect_timeout = [](const Fx& fx) {
        REQUIRE(fx.result == pollany::Result::kTimeout);
    };

    auto fx = build_idle_pipe();
    run_wait_with_short_timeout(*fx);
    expect_timeout(*fx);
}

TEST_CASE("pollany：停机 fd 就绪 → kStop", "[pollany]") {
    struct Fx {
        StopFd stop;
        std::array<::pollfd, 1> fds{};
        pollany::Result result{};
    };

    auto build_woken_stop_fd = [] {
        auto fx = std::make_unique<Fx>();
        fx->stop.make();
        fx->stop.wake();
        fx->fds[0] = {fx->stop.fd, POLLIN, 0};
        return fx;
    };
    auto run_wait_with_stop_ready = [](Fx& fx) {
        fx.result = pollany::any(fx.fds, fx.stop.fd, 1000);
    };
    auto expect_stop = [](const Fx& fx) {
        REQUIRE(fx.result == pollany::Result::kStop);
    };

    auto fx = build_woken_stop_fd();
    run_wait_with_stop_ready(*fx);
    expect_stop(*fx);
}

TEST_CASE("pollany：停机 fd 未就绪、数据 fd 可读 → kReady", "[pollany]") {
    struct Fx {
        PipePair pipe;
        StopFd stop;
        std::array<::pollfd, 2> fds{};
        pollany::Result result{};
    };

    auto build_readable_pipe_with_idle_stop = [] {
        auto fx = std::make_unique<Fx>();
        fx->pipe.make();
        fx->pipe.write_byte();
        fx->stop.make();
        fx->fds[0] = {fx->pipe.read_fd, POLLIN, 0};
        fx->fds[1] = {fx->stop.fd, POLLIN, 0};
        return fx;
    };
    auto run_wait_with_idle_stop = [](Fx& fx) {
        fx.result = pollany::any(fx.fds, fx.stop.fd, 1000);
    };
    auto expect_data_ready_not_stop = [](const Fx& fx) {
        REQUIRE(fx.result == pollany::Result::kReady);
        REQUIRE((fx.fds[0].revents & POLLIN) != 0);
    };

    auto fx = build_readable_pipe_with_idle_stop();
    run_wait_with_idle_stop(*fx);
    expect_data_ready_not_stop(*fx);
}

TEST_CASE("pollany：信号打断 poll → 内部重试后仍拿到 kReady", "[pollany]") {
    struct Fx {
        PipePair pipe;
        std::array<::pollfd, 1> fds{};
        pollany::Result result{};
        int interrupts = 0;
        pthread_t main_thread{};
        struct sigaction old_action {};
        bool action_saved = false;

        ~Fx() {
            if (action_saved) ::sigaction(SIGALRM, &old_action, nullptr);
        }
    };

    auto build_signal_armed_pipe = [] {
        auto fx = std::make_unique<Fx>();
        fx->pipe.make();
        fx->fds[0] = {fx->pipe.read_fd, POLLIN, 0};
        fx->main_thread = ::pthread_self();
        g_alarm_count = 0;
        struct sigaction action {};
        action.sa_handler = count_alarm;
        sigemptyset(&action.sa_mask);
        action.sa_flags = 0;                       // 不设 SA_RESTART：poll 真的收 EINTR
        REQUIRE(::sigaction(SIGALRM, &action, &fx->old_action) == 0);
        fx->action_saved = true;
        return fx;
    };
    auto run_wait_across_interrupt = [](Fx& fx) {
        std::thread interrupter([&fx] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            ::pthread_kill(fx.main_thread, SIGALRM);   // 定向打断主线程的 poll
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            const char byte = 'x';
            (void)::write(fx.pipe.write_fd, &byte, 1);
        });
        fx.result = pollany::any(fx.fds, -1, 2000);
        interrupter.join();
        fx.interrupts = g_alarm_count;
    };
    auto expect_retried_after_interrupt = [](const Fx& fx) {
        REQUIRE(fx.interrupts == 1);               // 信号确已送达，EINTR 被内部消化
        REQUIRE(fx.result == pollany::Result::kReady);
    };

    auto fx = build_signal_armed_pipe();
    run_wait_across_interrupt(*fx);
    expect_retried_after_interrupt(*fx);
}
