#include <catch2/catch_test_macros.hpp>

#include <any>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include "common/fixture.h"
#include "disp_internal.h"

using namespace doll::test;

namespace {

class ScopedEnv {
public:
    ScopedEnv(const char* key, const char* value) : key_(key) {
        if (const char* old = std::getenv(key)) saved_ = old;
        ::setenv(key, value, 1);
    }
    ~ScopedEnv() {
        if (saved_) ::setenv(key_.c_str(), saved_->c_str(), 1);
        else ::unsetenv(key_.c_str());
    }

private:
    std::string key_;
    std::optional<std::string> saved_;
};

}

TEST_CASE("01：post 任意线程到管道，按 pipe 投递", "[01]") {
    struct Fx {
        LoopFixture f;
        EventBox box{*f.d};
    };

    auto build_loop_with_event_box = [] {
        return std::make_unique<Fx>();
    };
    auto run_post_two_events_to_pipe = [](Fx& fx) {
        disp::post(*fx.f.d, mk_event(200, 1, fx.box.pipe()));
        disp::post(*fx.f.d, mk_event(201, 2, fx.box.pipe()));
    };
    auto expect_events_arrive_in_order = [](Fx& fx) {
        REQUIRE(fx.box.wait_count(2, ms(1000)));
        auto evs = fx.box.all();
        REQUIRE(evs[0].type == 200);
        REQUIRE(evs[1].type == 201);
    };

    auto fx = build_loop_with_event_box();
    run_post_two_events_to_pipe(*fx);
    expect_events_arrive_in_order(*fx);
}

TEST_CASE("01：同管道消费串行（单线程裁决的结构保证）", "[01]") {
    struct Fx {
        int kThreads = 4;
        int kPerThread = 25;
        LoopFixture f;
        std::atomic<int> active{0}, max_active{0}, seen{0};
        PipeId pipe = 0;
    };

    auto build_loop_with_concurrency_tracking_pipe = [] {
        auto fx = std::make_unique<Fx>();
        fx->pipe = disp::open_pipe(*fx->f.d, [p = fx.get()](const Event&) {
            int now = ++p->active;
            int prev = p->max_active.load();
            while (now > prev && !p->max_active.compare_exchange_weak(prev, now)) {}
            std::this_thread::sleep_for(ms(1));
            ++p->seen;
            --p->active;
        });
        return fx;
    };
    auto run_post_100_events_from_four_threads = [](Fx& fx) {
        std::vector<std::thread> ts;
        for (int t = 0; t < fx.kThreads; ++t)
            ts.emplace_back([&fx, t] {
                for (int i = 0; i < fx.kPerThread; ++i)
                    disp::post(*fx.f.d, mk_event(1, SourceId(t), fx.pipe));
            });
        for (auto& t : ts) t.join();
    };
    auto expect_serial_consumption_of_all_events = [](const Fx& fx) {
        REQUIRE(wait_until([&] { return fx.seen.load() == fx.kThreads * fx.kPerThread; }, ms(5000)));
        REQUIRE(fx.max_active.load() == 1);
    };

    auto fx = build_loop_with_concurrency_tracking_pipe();
    run_post_100_events_from_four_threads(*fx);
    expect_serial_consumption_of_all_events(*fx);
}

TEST_CASE("01：submit 代跑，fn 内 post 回流闭环", "[01]") {
    struct Fx {
        LoopFixture f;
        EventBox box{*f.d};
    };

    auto build_loop_with_event_box = [] {
        return std::make_unique<Fx>();
    };
    auto run_submit_task_posting_back = [](Fx& fx) {
        disp::submit(*fx.f.d, Task{[&fx] {
            disp::post(*fx.f.d, mk_event(550, 0, fx.box.pipe()));
        }});
    };
    auto expect_flowback_event_arrives = [](Fx& fx) {
        REQUIRE(fx.box.wait_type(550, ms(1000)));
    };

    auto fx = build_loop_with_event_box();
    run_submit_task_posting_back(*fx);
    expect_flowback_event_arrives(*fx);
}

TEST_CASE("01：submit_op + eventfd 唤醒 → kTypeWake 翻事件", "[01]") {
    struct Fx {
        LoopFixture f;
        EventBox box{*f.d};
        int efd = -1;
        uint64_t buf = 0;
        OpCtx op{};
        ssize_t write_bytes = -1;

        ~Fx() { if (efd >= 0) ::close(efd); }
    };

    auto build_loop_with_eventfd_wake_op = [] {
        auto fx = std::make_unique<Fx>();
        fx->efd = ::eventfd(0, EFD_NONBLOCK);
        REQUIRE(fx->efd >= 0);
        fx->op.kind = IoKind::kEventFdWake;
        fx->op.fd = fx->efd;
        fx->op.source = 9;
        fx->op.pipe = fx->box.pipe();
        fx->op.buf = &fx->buf;
        fx->op.len = sizeof(fx->buf);
        return fx;
    };
    auto run_submit_wake_op_then_signal_eventfd = [](Fx& fx) {
        disp::submit_op(*fx.f.d, fx.op);
        uint64_t one = 1;
        fx.write_bytes = ::write(fx.efd, &one, sizeof(one));
    };
    auto expect_wake_event_from_source_9 = [](Fx& fx) {
        REQUIRE(fx.write_bytes == ssize_t(sizeof(uint64_t)));
        REQUIRE(fx.box.wait_type(kTypeWake, ms(2000)));
        auto evs = fx.box.all();
        REQUIRE(evs[0].type == EventType(kTypeWake));
        REQUIRE(evs[0].source == 9);
    };

    auto fx = build_loop_with_eventfd_wake_op();
    run_submit_wake_op_then_signal_eventfd(*fx);
    expect_wake_event_from_source_9(*fx);
}

TEST_CASE("01：submit_op + timerfd 到期 → kTypeTimeout，过期计数透传", "[01]") {
    struct Fx {
        LoopFixture f;
        EventBox box{*f.d};
        int tfd = -1;
        uint64_t expirations = 0;
        OpCtx op{};

        ~Fx() { if (tfd >= 0) ::close(tfd); }
    };

    auto build_loop_with_armed_timerfd_wait_op = [] {
        auto fx = std::make_unique<Fx>();
        fx->tfd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
        REQUIRE(fx->tfd >= 0);
        itimerspec its{};
        its.it_value.tv_nsec = 20'000'000;
        REQUIRE(::timerfd_settime(fx->tfd, 0, &its, nullptr) == 0);
        fx->op.kind = IoKind::kTimerWait;
        fx->op.fd = fx->tfd;
        fx->op.source = kInternalWakeSource;
        fx->op.pipe = fx->box.pipe();
        fx->op.buf = &fx->expirations;
        fx->op.len = sizeof(fx->expirations);
        return fx;
    };
    auto run_submit_timerfd_wait_op = [](Fx& fx) {
        disp::submit_op(*fx.f.d, fx.op);
    };
    auto expect_single_timeout_event = [](Fx& fx) {
        REQUIRE(fx.box.wait_type(kTypeTimeout, ms(2000)));
        REQUIRE(fx.box.count(kTypeTimeout) == 1);
    };

    auto fx = build_loop_with_armed_timerfd_wait_op();
    run_submit_timerfd_wait_op(*fx);
    expect_single_timeout_event(*fx);
}

TEST_CASE("01：作废单的迟到完成不产事件，结账照常（丢弃计数）", "[01]") {
    struct Fx {
        LoopFixture f;
        EventBox box{*f.d};
        int efd = -1;
        uint64_t buf = 0;
        OpCtx op{};
        ssize_t write_bytes = -1;

        ~Fx() { if (efd >= 0) ::close(efd); }
    };

    auto build_cancelled_op_on_eventfd = [] {
        auto fx = std::make_unique<Fx>();
        fx->efd = ::eventfd(0, EFD_NONBLOCK);
        fx->op.kind = IoKind::kEventFdWake;
        fx->op.fd = fx->efd;
        fx->op.source = 9;
        fx->op.pipe = fx->box.pipe();
        fx->op.buf = &fx->buf;
        fx->op.len = sizeof(fx->buf);
        fx->op.cancelled = true;
        return fx;
    };
    auto run_submit_cancelled_op_then_signal_eventfd = [](Fx& fx) {
        disp::submit_op(*fx.f.d, fx.op);
        uint64_t one = 1;
        fx.write_bytes = ::write(fx.efd, &one, sizeof(one));
    };
    auto expect_late_completion_dropped_without_event = [](Fx& fx) {
        REQUIRE(fx.write_bytes == ssize_t(sizeof(uint64_t)));
        REQUIRE(wait_until([&] { return disp::late_drop_count(*fx.f.d) >= 1; }, ms(2000)));
        REQUIRE(fx.box.all().empty());
    };

    auto fx = build_cancelled_op_on_eventfd();
    run_submit_cancelled_op_then_signal_eventfd(*fx);
    expect_late_completion_dropped_without_event(*fx);
}

TEST_CASE("01：背压——kDropCount 满水位丢弃并计数", "[01]") {
    struct Fx {
        EventDef row{1002, kBiz, Qos::kDropCount};
        DispatcherPtr d = disp::create();
        EventBox box{*d};

        ~Fx() { disp::stop(*d); }
    };

    auto build_dispatcher_without_loop = [] {
        return std::make_unique<Fx>();
    };
    auto run_post_events_past_high_water = [](Fx& fx) {
        for (size_t i = 0; i < disp::kQueueHighWater + 100; ++i)
            disp::post(*fx.d, mk_event(1002, 0, fx.box.pipe(), &fx.row));
    };
    auto expect_drops_counted_and_queue_capped = [](const Fx& fx) {
        REQUIRE(disp::drop_count(*fx.d) >= 100);
        REQUIRE(disp::queue_len(*fx.d) <= disp::kQueueHighWater);
    };

    auto fx = build_dispatcher_without_loop();
    run_post_events_past_high_water(*fx);
    expect_drops_counted_and_queue_capped(*fx);
}

TEST_CASE("01：stop 后门面一律拒绝（live）；stop 排空照投", "[01]") {
    struct Fx {
        DispatcherPtr d = disp::create();
        EventBox box{*d};
        OpCtx op{};
        bool drained = false;
        bool task_ran = false;
        PipeId opened_after_stop = 1;
    };

    auto build_dispatcher_with_event_box = [] {
        auto fx = std::make_unique<Fx>();
        fx->op.kind = IoKind::kEventFdWake;
        fx->op.fd = -1;
        return fx;
    };
    auto run_stop_then_reject_all_facades = [](Fx& fx) {
        disp::post(*fx.d, mk_event(1, 0, fx.box.pipe()));
        const PipeId old_pipe = fx.box.pipe();
        disp::stop(*fx.d);
        fx.drained = fx.box.wait_count(1, ms(1000));

        fx.opened_after_stop = disp::open_pipe(*fx.d, [](const Event&) {});
        disp::close_pipe(*fx.d, old_pipe);
        disp::post(*fx.d, mk_event(1, 0, old_pipe));
        disp::submit(*fx.d, Task{[&fx] { fx.task_ran = true; }});
        disp::submit_op(*fx.d, fx.op);
    };
    auto expect_drained_then_facades_rejected = [](const Fx& fx) {
        REQUIRE(fx.drained);
        REQUIRE(fx.box.all().size() == 1);
        REQUIRE(fx.opened_after_stop == kNoPipe);
        REQUIRE(disp::queue_len(*fx.d) == 0);
        REQUIRE_FALSE(fx.task_ran);
    };

    auto fx = build_dispatcher_with_event_box();
    run_stop_then_reject_all_facades(*fx);
    expect_drained_then_facades_rejected(*fx);
}

TEST_CASE("01：管道消费者向另一管道连投事件保持顺序", "[01]") {
    struct Fx {
        LoopFixture f;
        EventBox sink{*f.d};
        PipeId source = kNoPipe;
        uint32_t rounds = 500;
        std::vector<std::pair<uint32_t, uint32_t>> observed;
        bool all_in_order = true;
    };

    auto build_two_pipes = [] {
        auto fx = std::make_unique<Fx>();
        const PipeId sink = fx->sink.pipe();
        Dispatcher* d = fx->f.d.get();
        fx->source = disp::open_pipe(*d, [sink, d](const Event& ev) {
            if (ev.type != 999) return;
            for (uint32_t i = 0; i < 2; ++i) {
                Event out{};
                out.type = 1000 + i;
                out.source = 0;
                out.pipe = sink;
                out.ts_ns = clock_ns();
                out.payload = i;
                out.def = nullptr;
                disp::post(*d, std::move(out));
            }
        });
        return fx;
    };
    auto run_rounds = [](Fx& fx) {
        for (uint32_t round = 0; round < fx.rounds; ++round) {
            Event trigger{};
            trigger.type = 999;
            trigger.pipe = fx.source;
            trigger.ts_ns = clock_ns();
            disp::post(*fx.f.d, std::move(trigger));
            if (!fx.sink.wait_count(2u * (round + 1), ms(1000))) {
                fx.all_in_order = false;
                return;
            }
            const auto all = fx.sink.all();
            const uint32_t first = std::any_cast<uint32_t>(all[2u * round].payload);
            const uint32_t second = std::any_cast<uint32_t>(all[2u * round + 1].payload);
            fx.observed.emplace_back(first, second);
            if (first != 0 || second != 1) fx.all_in_order = false;
        }
    };
    auto expect_order = [](const Fx& fx) {
        REQUIRE(fx.all_in_order);
        REQUIRE(fx.observed.size() == fx.rounds);
    };

    auto fx = build_two_pipes();
    run_rounds(*fx);
    expect_order(*fx);
}

TEST_CASE("01：两跳管道转发保持事件顺序", "[01]") {
    struct Fx {
        LoopFixture f;
        EventBox sink{*f.d};
        PipeId source = kNoPipe;
        PipeId relay = kNoPipe;
        uint32_t rounds = 2000;
        bool ordered = true;
    };

    auto build_chain = [] {
        auto fx = std::make_unique<Fx>();
        const PipeId sink = fx->sink.pipe();
        Dispatcher* d = fx->f.d.get();
        fx->relay = disp::open_pipe(*d, [sink, d](const Event& ev) {
            if (ev.type != 1000 && ev.type != 1001) return;
            Event out = ev;
            out.pipe = sink;
            disp::post(*d, std::move(out));
        });
        const PipeId relay = fx->relay;
        fx->source = disp::open_pipe(*d, [relay, d](const Event& ev) {
            if (ev.type != 999) return;
            for (uint32_t i = 0; i < 2; ++i) {
                Event out{};
                out.type = 1000 + i;
                out.pipe = relay;
                out.ts_ns = clock_ns();
                out.payload = i;
                disp::post(*d, std::move(out));
            }
        });
        return fx;
    };
    auto run_chain = [](Fx& fx) {
        for (uint32_t round = 0; round < fx.rounds; ++round) {
            Event trigger{};
            trigger.type = 999;
            trigger.pipe = fx.source;
            trigger.ts_ns = clock_ns();
            disp::post(*fx.f.d, std::move(trigger));
            if (!fx.sink.wait_count(2u * (round + 1), ms(1000))) {
                fx.ordered = false;
                return;
            }
            const auto all = fx.sink.all();
            if (std::any_cast<uint32_t>(all[2u * round].payload) != 0 ||
                std::any_cast<uint32_t>(all[2u * round + 1].payload) != 1)
                fx.ordered = false;
        }
    };
    auto expect_ordered = [](const Fx& fx) { REQUIRE(fx.ordered); };

    auto fx = build_chain();
    run_chain(*fx);
    expect_ordered(*fx);
}

TEST_CASE("01：DOLL_DISP_BACKEND 取值非法时 create 抛清晰错误", "[01]") {
    struct Fx {
        bool threw = false;
        std::string message;
    };

    auto build_env_with_unknown_backend_mode = [] { return std::make_unique<Fx>(); };
    auto run_create_with_unknown_backend_mode = [](Fx& fx) {
        ScopedEnv env{"DOLL_DISP_BACKEND", "bogus"};
        try {
            (void)disp::create();
        } catch (const std::exception& e) {
            fx.threw = true;
            fx.message = e.what();
        }
    };
    auto expect_error_names_valid_modes = [](const Fx& fx) {
        REQUIRE(fx.threw);
        REQUIRE(fx.message.find("auto|uring|epoll") != std::string::npos);
    };

    auto fx = build_env_with_unknown_backend_mode();
    run_create_with_unknown_backend_mode(*fx);
    expect_error_names_valid_modes(*fx);
}

TEST_CASE("01：DOLL_DISP_BACKEND=uring 强制默认后端时 create 成功", "[01]") {
    struct Fx {
        bool created = false;
        std::string message;
    };

    auto build_env_forced_to_uring = [] { return std::make_unique<Fx>(); };
    auto run_create_with_forced_uring = [](Fx& fx) {
        ScopedEnv env{"DOLL_DISP_BACKEND", "uring"};
        try {
            auto d = disp::create();
            fx.created = true;
        } catch (const std::exception& e) {
            fx.message = e.what();
        }
    };
    auto expect_uring_reactor_created = [](const Fx& fx) {
        REQUIRE(fx.created);
        REQUIRE(fx.message.empty());
    };

    auto fx = build_env_forced_to_uring();
    run_create_with_forced_uring(*fx);
    expect_uring_reactor_created(*fx);
}

TEST_CASE("01：DOLL_DISP_BACKEND=epoll 强制老内核后端时 create 成功", "[01]") {
    struct Fx {
        bool created = false;
        std::string message;
    };

    auto build_env_forced_to_epoll = [] { return std::make_unique<Fx>(); };
    auto run_create_with_forced_epoll = [](Fx& fx) {
        ScopedEnv env{"DOLL_DISP_BACKEND", "epoll"};
        try {
            auto d = disp::create();
            fx.created = true;
        } catch (const std::exception& e) {
            fx.message = e.what();
        }
    };
    auto expect_epoll_reactor_created = [](const Fx& fx) {
        REQUIRE(fx.created);
        REQUIRE(fx.message.empty());
    };

    auto fx = build_env_forced_to_epoll();
    run_create_with_forced_epoll(*fx);
    expect_epoll_reactor_created(*fx);
}

TEST_CASE("01：cancel_fd 跨线程代交——在飞读单静默收口且同 fd 可再挂", "[01]") {
    struct Fx {
        int a = -1;
        int b = -1;
        int probe_fd = -1;
        LoopFixture f;
        EventBox box{*f.d};
        std::array<char, 16> buf{};
        std::array<char, 8> probe_buf{};
        OpCtx cancelled_op{};
        OpCtx rearm_op{};
        OpCtx probe_op{};
        bool no_event_after_cancel = false;
        bool probe_seen = false;
        ssize_t peer_wrote = -1;
        bool got_read = false;
        size_t events = 0;
        size_t late_drops_after = size_t(-1);

        ~Fx() {
            if (a >= 0) ::close(a);
            if (b >= 0) ::close(b);
            if (probe_fd >= 0) ::close(probe_fd);
        }
    };

    auto build_loop_with_socketpair_and_probe = [] {
        auto fx = std::make_unique<Fx>();
        int fds[2] = {-1, -1};
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        fx->a = fds[0];
        fx->b = fds[1];
        fx->probe_fd = ::eventfd(0, EFD_NONBLOCK);
        REQUIRE(fx->probe_fd >= 0);
        fx->cancelled_op.kind = IoKind::kSocketRead;
        fx->cancelled_op.fd = fx->a;
        fx->cancelled_op.source = 9;
        fx->cancelled_op.pipe = fx->box.pipe();
        fx->cancelled_op.buf = fx->buf.data();
        fx->cancelled_op.len = fx->buf.size();
        fx->probe_op.kind = IoKind::kEventFdWake;
        fx->probe_op.fd = fx->probe_fd;
        fx->probe_op.source = 77;
        fx->probe_op.pipe = fx->box.pipe();
        fx->probe_op.buf = fx->probe_buf.data();
        fx->probe_op.len = fx->probe_buf.size();
        return fx;
    };
    auto run_submit_cancel_then_rearm_with_probe = [](Fx& fx) {
        disp::submit_op(*fx.f.d, fx.cancelled_op);
        disp::cancel_fd(*fx.f.d, fx.a);
        fx.no_event_after_cancel = !fx.box.wait_count(1, ms(100));
        fx.rearm_op = fx.cancelled_op;
        disp::submit_op(*fx.f.d, fx.rearm_op);
        disp::submit_op(*fx.f.d, fx.probe_op);
        const uint64_t one = 1;
        (void)::write(fx.probe_fd, &one, sizeof(one));
        fx.probe_seen = fx.box.wait_count(1, ms(1000));
        fx.peer_wrote = ::write(fx.b, "hello", 5);
        fx.got_read = fx.box.wait_count(2, ms(1000));
        fx.events = fx.box.all().size();
        fx.late_drops_after = disp::late_drop_count(*fx.f.d);
    };
    auto expect_silent_cancel_and_rearmed_read = [](const Fx& fx) {
        REQUIRE(fx.no_event_after_cancel);
        REQUIRE(fx.probe_seen);
        REQUIRE(fx.peer_wrote == 5);
        REQUIRE(fx.got_read);
        REQUIRE(fx.events == 2);
        size_t read_done = 0, wake = 0;
        for (const auto& ev : fx.box.all()) {
            if (ev.type == EventType(kTypeIoReadDone)) ++read_done;
            if (ev.type == EventType(kTypeWake)) ++wake;
        }
        REQUIRE(wake == 1);
        REQUIRE(read_done == 1);
        REQUIRE(fx.late_drops_after == 0);
    };

    auto fx = build_loop_with_socketpair_and_probe();
    run_submit_cancel_then_rearm_with_probe(*fx);
    expect_silent_cancel_and_rearmed_read(*fx);
}

TEST_CASE("01：读单 EOF——对端关闭，IoReadDone 带 0 字节", "[01]") {
    struct Fx {
        int a = -1;
        int b = -1;
        LoopFixture f;
        EventBox box{*f.d};
        std::array<char, 16> buf{};
        OpCtx op{};
        bool got_read = false;
        size_t eof_bytes = size_t(-1);

        ~Fx() {
            if (a >= 0) ::close(a);
            if (b >= 0) ::close(b);
        }
    };

    auto build_loop_with_socketpair = [] {
        auto fx = std::make_unique<Fx>();
        int fds[2] = {-1, -1};
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        fx->a = fds[0];
        fx->b = fds[1];
        fx->op.kind = IoKind::kSocketRead;
        fx->op.fd = fx->a;
        fx->op.source = 11;
        fx->op.pipe = fx->box.pipe();
        fx->op.buf = fx->buf.data();
        fx->op.len = fx->buf.size();
        return fx;
    };
    auto run_submit_read_then_close_peer = [](Fx& fx) {
        disp::submit_op(*fx.f.d, fx.op);
        ::close(fx.b);
        fx.b = -1;
        fx.got_read = fx.box.wait_type(kTypeIoReadDone, ms(1000));
        if (fx.got_read) {
            for (const auto& ev : fx.box.all())
                if (ev.type == EventType(kTypeIoReadDone))
                    fx.eof_bytes = std::any_cast<IoResult>(ev.payload).bytes;
        }
    };
    auto expect_zero_byte_read_done = [](const Fx& fx) {
        REQUIRE(fx.got_read);
        REQUIRE(fx.eof_bytes == 0);
    };

    auto fx = build_loop_with_socketpair();
    run_submit_read_then_close_peer(*fx);
    expect_zero_byte_read_done(*fx);
}

TEST_CASE("01：关闭 fd 带在飞单——cancel_fd 在 close 后仍能收口", "[01]") {
    struct Fx {
        int a = -1;
        int b = -1;
        int probe_fd = -1;
        LoopFixture f;
        EventBox box{*f.d};
        std::array<char, 16> buf{};
        std::array<char, 16> new_buf{};
        std::array<char, 8> probe_buf{};
        OpCtx closed_op{};
        OpCtx probe_op{};
        OpCtx new_op{};
        int closed_fd = -1;
        bool armed_before_close = false;
        bool probe_after_cancel = false;
        bool new_read_done = false;

        ~Fx() {
            if (a >= 0) ::close(a);
            if (b >= 0) ::close(b);
            if (probe_fd >= 0) ::close(probe_fd);
        }
    };

    auto build_loop_with_socketpair_and_probe = [] {
        auto fx = std::make_unique<Fx>();
        int fds[2] = {-1, -1};
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        fx->a = fds[0];
        fx->b = fds[1];
        fx->probe_fd = ::eventfd(0, EFD_NONBLOCK);
        REQUIRE(fx->probe_fd >= 0);
        fx->closed_op.kind = IoKind::kSocketRead;
        fx->closed_op.fd = fx->a;
        fx->closed_op.source = 12;
        fx->closed_op.pipe = fx->box.pipe();
        fx->closed_op.buf = fx->buf.data();
        fx->closed_op.len = fx->buf.size();
        fx->probe_op.kind = IoKind::kEventFdWake;
        fx->probe_op.fd = fx->probe_fd;
        fx->probe_op.source = 78;
        fx->probe_op.pipe = fx->box.pipe();
        fx->probe_op.buf = fx->probe_buf.data();
        fx->probe_op.len = fx->probe_buf.size();
        return fx;
    };
    auto run_close_then_cancel_then_probe_then_new_fd = [](Fx& fx) {
        auto wake_count = [&] {
            size_t n = 0;
            for (const auto& ev : fx.box.all())
                if (ev.type == EventType(kTypeWake)) ++n;
            return n;
        };
        disp::submit_op(*fx.f.d, fx.closed_op);
        disp::submit_op(*fx.f.d, fx.probe_op);
        const uint64_t one = 1;
        (void)::write(fx.probe_fd, &one, sizeof(one));
        fx.armed_before_close = wait_until([&] { return wake_count() >= 1; }, ms(1000));
        fx.closed_fd = fx.a;
        ::close(fx.a);
        fx.a = -1;
        disp::cancel_fd(*fx.f.d, fx.closed_fd);
        disp::submit_op(*fx.f.d, fx.probe_op);
        (void)::write(fx.probe_fd, &one, sizeof(one));
        fx.probe_after_cancel = wait_until([&] { return wake_count() >= 2; }, ms(1000));
        int fds[2] = {-1, -1};
        (void)::socketpair(AF_UNIX, SOCK_STREAM, 0, fds);
        fx.a = fds[0];
        fx.b = fds[1];
        fx.new_op = fx.closed_op;
        fx.new_op.fd = fx.a;
        fx.new_op.source = 13;
        fx.new_op.buf = fx.new_buf.data();
        disp::submit_op(*fx.f.d, fx.new_op);
        (void)::write(fx.b, "hello", 5);
        fx.new_read_done = wait_until(
            [&] {
                for (const auto& ev : fx.box.all())
                    if (ev.type == EventType(kTypeIoReadDone) &&
                        std::any_cast<IoResult>(ev.payload).bytes == 5)
                        return true;
                return false;
            },
            ms(1000));
    };
    auto expect_stale_slot_cleared_and_new_fd_works = [](const Fx& fx) {
        REQUIRE(fx.armed_before_close);
        REQUIRE(fx.probe_after_cancel);
        REQUIRE(fx.new_read_done);
    };

    auto fx = build_loop_with_socketpair_and_probe();
    run_close_then_cancel_then_probe_then_new_fd(*fx);
    expect_stale_slot_cleared_and_new_fd_works(*fx);
}

TEST_CASE("01：取消迟到——完成后 cancel 不产生重复事件与迟到计数", "[01]") {
    struct Fx {
        int a = -1;
        int b = -1;
        int probe_fd = -1;
        LoopFixture f;
        EventBox box{*f.d};
        std::array<char, 16> buf{};
        std::array<char, 8> probe_buf{};
        OpCtx op{};
        OpCtx probe_op{};
        bool got_read = false;
        bool probe_seen = false;
        size_t read_events = 0;
        size_t late_drops = size_t(-1);

        ~Fx() {
            if (a >= 0) ::close(a);
            if (b >= 0) ::close(b);
            if (probe_fd >= 0) ::close(probe_fd);
        }
    };

    auto build_loop_with_socketpair_and_probe = [] {
        auto fx = std::make_unique<Fx>();
        int fds[2] = {-1, -1};
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        fx->a = fds[0];
        fx->b = fds[1];
        fx->probe_fd = ::eventfd(0, EFD_NONBLOCK);
        REQUIRE(fx->probe_fd >= 0);
        fx->op.kind = IoKind::kSocketRead;
        fx->op.fd = fx->a;
        fx->op.source = 14;
        fx->op.pipe = fx->box.pipe();
        fx->op.buf = fx->buf.data();
        fx->op.len = fx->buf.size();
        fx->probe_op.kind = IoKind::kEventFdWake;
        fx->probe_op.fd = fx->probe_fd;
        fx->probe_op.source = 79;
        fx->probe_op.pipe = fx->box.pipe();
        fx->probe_op.buf = fx->probe_buf.data();
        fx->probe_op.len = fx->probe_buf.size();
        return fx;
    };
    auto run_complete_then_late_cancel_with_probe = [](Fx& fx) {
        disp::submit_op(*fx.f.d, fx.op);
        (void)::write(fx.b, "hello", 5);
        fx.got_read = fx.box.wait_type(kTypeIoReadDone, ms(1000));
        disp::cancel_fd(*fx.f.d, fx.a);
        disp::submit_op(*fx.f.d, fx.probe_op);
        const uint64_t one = 1;
        (void)::write(fx.probe_fd, &one, sizeof(one));
        fx.probe_seen = fx.box.wait_count(2, ms(1000));
        for (const auto& ev : fx.box.all())
            if (ev.type == EventType(kTypeIoReadDone)) ++fx.read_events;
        fx.late_drops = disp::late_drop_count(*fx.f.d);
    };
    auto expect_single_read_and_no_late_drop = [](const Fx& fx) {
        REQUIRE(fx.got_read);
        REQUIRE(fx.probe_seen);
        REQUIRE(fx.read_events == 1);
        REQUIRE(fx.late_drops == 0);
    };

    auto fx = build_loop_with_socketpair_and_probe();
    run_complete_then_late_cancel_with_probe(*fx);
    expect_single_read_and_no_late_drop(*fx);
}

TEST_CASE("01：多 fd 同时在飞——两张读单各自完成互不串单", "[01]") {
    struct Fx {
        int a = -1;
        int b = -1;
        int c = -1;
        int d = -1;
        LoopFixture f;
        EventBox box{*f.d};
        std::array<char, 16> buf1{};
        std::array<char, 16> buf2{};
        OpCtx op1{};
        OpCtx op2{};
        size_t read_events = 0;
        std::array<std::array<char, 16>, 2> contents{};
        std::array<SourceId, 2> sources{};

        ~Fx() {
            for (int fd : {a, b, c, d})
                if (fd >= 0) ::close(fd);
        }
    };

    auto build_loop_with_two_socketpairs = [] {
        auto fx = std::make_unique<Fx>();
        int f1[2] = {-1, -1};
        int f2[2] = {-1, -1};
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, f1) == 0);
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, f2) == 0);
        fx->a = f1[0];
        fx->b = f1[1];
        fx->c = f2[0];
        fx->d = f2[1];
        fx->op1.kind = IoKind::kSocketRead;
        fx->op1.fd = fx->a;
        fx->op1.source = 21;
        fx->op1.pipe = fx->box.pipe();
        fx->op1.buf = fx->buf1.data();
        fx->op1.len = fx->buf1.size();
        fx->op2 = fx->op1;
        fx->op2.fd = fx->c;
        fx->op2.source = 22;
        fx->op2.buf = fx->buf2.data();
        return fx;
    };
    auto run_two_reads_from_two_fds = [](Fx& fx) {
        disp::submit_op(*fx.f.d, fx.op1);
        disp::submit_op(*fx.f.d, fx.op2);
        (void)::write(fx.b, "AAAA", 4);
        (void)::write(fx.d, "BBBB", 4);
        fx.read_events = 0;
        const bool ok = fx.box.wait_count(2, ms(1000));
        if (!ok) return;
        for (const auto& ev : fx.box.all()) {
            if (ev.type != EventType(kTypeIoReadDone)) continue;
            if (fx.read_events >= 2) break;
            const auto io = std::any_cast<IoResult>(ev.payload);
            fx.sources[fx.read_events] = ev.source;
            std::memcpy(fx.contents[fx.read_events].data(),
                        (ev.source == 21 ? fx.buf1.data() : fx.buf2.data()), io.bytes);
            ++fx.read_events;
        }
    };
    auto expect_two_reads_with_matching_payload = [](const Fx& fx) {
        REQUIRE(fx.read_events == 2);
        REQUIRE(fx.sources[0] != fx.sources[1]);
        for (size_t i = 0; i < 2; ++i) {
            const char* want = fx.sources[i] == 21 ? "AAAA" : "BBBB";
            REQUIRE(std::strncmp(fx.contents[i].data(), want, 4) == 0);
        }
    };

    auto fx = build_loop_with_two_socketpairs();
    run_two_reads_from_two_fds(*fx);
    expect_two_reads_with_matching_payload(*fx);
}

TEST_CASE("01：stop 收尾——队列排空，停后不再上环", "[01]") {
    struct Fx {
        int a = -1;
        int b = -1;
        LoopFixture f;
        EventBox box{*f.d};
        std::array<char, 16> buf{};
        OpCtx op{};
        size_t queue_after_stop = size_t(-1);
        size_t queue_after_post = size_t(-1);

        ~Fx() {
            if (a >= 0) ::close(a);
            if (b >= 0) ::close(b);
        }
    };

    auto build_loop_with_socketpair = [] {
        auto fx = std::make_unique<Fx>();
        int fds[2] = {-1, -1};
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        fx->a = fds[0];
        fx->b = fds[1];
        fx->op.kind = IoKind::kSocketRead;
        fx->op.fd = fx->a;
        fx->op.source = 15;
        fx->op.pipe = fx->box.pipe();
        fx->op.buf = fx->buf.data();
        fx->op.len = fx->buf.size();
        return fx;
    };
    auto run_submit_then_stop_then_post = [](Fx& fx) {
        disp::submit_op(*fx.f.d, fx.op);
        disp::stop(*fx.f.d);
        fx.queue_after_stop = disp::queue_len(*fx.f.d);
        disp::post(*fx.f.d, mk_event(900, 0, fx.box.pipe()));
        fx.queue_after_post = disp::queue_len(*fx.f.d);
    };
    auto expect_queue_drained_and_late_post_rejected = [](const Fx& fx) {
        REQUIRE(fx.queue_after_stop == 0);
        REQUIRE(fx.queue_after_post == 0);
    };

    auto fx = build_loop_with_socketpair();
    run_submit_then_stop_then_post(*fx);
    expect_queue_drained_and_late_post_rejected(*fx);
}

TEST_CASE("01：keep-latest 满水位丢旧留新并计数", "[01]") {
    struct Fx {
        DispatcherPtr d = disp::create();
        EventDef row{1004, kBiz, Qos::kKeepLatest};
        PipeId pipe = kNoPipe;
        std::vector<uint32_t> seen;
        std::mutex mu;
        std::thread loop;
        size_t dropped = 0;
        bool drained = false;
    };

    auto build_dispatcher_with_bounded_sink = [] {
        auto fx = std::make_unique<Fx>();
        fx->pipe = disp::open_pipe(*fx->d, [raw = fx.get()](const Event& ev) {
            std::lock_guard lk(raw->mu);
            raw->seen.push_back(std::any_cast<uint32_t>(ev.payload));
        });
        for (uint32_t i = 0; i <= uint32_t(disp::kQueueHighWater); ++i)
            disp::post(*fx->d, Event{i + 2000, i, fx->pipe, 0, i, &fx->row});
        return fx;
    };
    auto run_loop_until_drained = [](Fx& fx) {
        fx.dropped = disp::drop_count(*fx.d);
        fx.loop = std::thread([raw = &fx] { disp::run(*raw->d); });
        fx.drained = wait_until(
            [&] {
                std::lock_guard lk(fx.mu);
                return fx.seen.size() == disp::kQueueHighWater;
            },
            ms(3000));
        disp::stop(*fx.d);
        if (fx.loop.joinable()) fx.loop.join();
    };
    auto expect_oldest_evicted_newest_kept = [](const Fx& fx) {
        REQUIRE(fx.drained);
        REQUIRE(fx.dropped == 1u);
        REQUIRE(fx.seen.size() == disp::kQueueHighWater);
        REQUIRE(fx.seen.front() == 1u);
        REQUIRE(fx.seen.back() == uint32_t(disp::kQueueHighWater));
    };

    auto fx = build_dispatcher_with_bounded_sink();
    run_loop_until_drained(*fx);
    expect_oldest_evicted_newest_kept(*fx);
}

TEST_CASE("01：kBlock 满水位阻塞投递方，排空后放行", "[01]") {
    struct Fx {
        DispatcherPtr d = disp::create();
        EventDef row{1005, kBiz, Qos::kBlock};
        PipeId pipe = kNoPipe;
        std::atomic<size_t> seen{0};
        std::atomic<bool> producer_done{false};
        bool blocked_observed = false;
        bool released = false;
        std::thread producer;
        std::thread loop;
    };

    auto build_full_blocking_queue = [] {
        auto fx = std::make_unique<Fx>();
        fx->pipe = disp::open_pipe(*fx->d, [raw = fx.get()](const Event&) {
            raw->seen.fetch_add(1, std::memory_order_relaxed);
        });
        for (size_t i = 0; i < disp::kQueueHighWater; ++i)
            disp::post(*fx->d, Event{2000, 0, fx->pipe, 0, uint32_t(i), &fx->row});
        return fx;
    };
    auto run_loop_to_release_blocked_producer = [](Fx& fx) {
        fx.producer = std::thread([raw = &fx] {
            disp::post(*raw->d, Event{2000, 0, raw->pipe, 0, uint32_t(disp::kQueueHighWater),
                                      &raw->row});
            raw->producer_done.store(true, std::memory_order_release);
        });
        fx.blocked_observed = wait_until(
            [&] { return disp::blocked_producer_count(*fx.d) == 1; }, ms(2000));
        fx.loop = std::thread([raw = &fx] { disp::run(*raw->d); });
        fx.released = wait_until(
            [&] {
                return fx.producer_done.load(std::memory_order_acquire) &&
                       fx.seen.load(std::memory_order_relaxed) == disp::kQueueHighWater + 1;
            },
            ms(5000));
        fx.producer.join();
        disp::stop(*fx.d);
        if (fx.loop.joinable()) fx.loop.join();
    };
    auto expect_blocked_then_released = [](const Fx& fx) {
        REQUIRE(fx.blocked_observed);
        REQUIRE(fx.released);
        REQUIRE(fx.producer_done.load());
        REQUIRE(fx.seen.load() == disp::kQueueHighWater + 1);
    };

    auto fx = build_full_blocking_queue();
    run_loop_to_release_blocked_producer(*fx);
    expect_blocked_then_released(*fx);
}

TEST_CASE("01：同 fd 重复挂读单不抛异常，第二张合成 kTypeError", "[01]") {
    struct Fx {
        ScopedEnv epoll{"DOLL_DISP_BACKEND", "epoll"};
        int read_fd = -1;
        int write_fd = -1;
        LoopFixture f;
        EventBox box{*f.d};
        std::array<char, 16> buf1{};
        std::array<char, 16> buf2{};
        OpCtx op1{};
        OpCtx op2{};
        bool got_read = false;
        bool got_error = false;
        size_t read_count = 0;
        size_t error_count = 0;

        ~Fx() {
            if (read_fd >= 0) ::close(read_fd);
            if (write_fd >= 0) ::close(write_fd);
        }
    };

    auto build_two_read_ops_on_same_fd = [] {
        auto fx = std::make_unique<Fx>();
        int fds[2] = {-1, -1};
        REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
        fx->read_fd = fds[0];
        fx->write_fd = fds[1];
        fx->op1.kind = IoKind::kSocketRead;
        fx->op1.fd = fx->read_fd;
        fx->op1.source = 31;
        fx->op1.pipe = fx->box.pipe();
        fx->op1.buf = fx->buf1.data();
        fx->op1.len = fx->buf1.size();
        fx->op2 = fx->op1;
        fx->op2.source = 32;
        fx->op2.buf = fx->buf2.data();
        return fx;
    };
    auto run_double_arm_same_fd_then_complete = [](Fx& fx) {
        disp::submit_op(*fx.f.d, fx.op1);
        disp::submit_op(*fx.f.d, fx.op2);
        fx.got_error = fx.box.wait_type(kTypeError, ms(1000));
        (void)::write(fx.write_fd, "hi", 2);
        fx.got_read = fx.box.wait_type(kTypeIoReadDone, ms(1000));
        for (const auto& ev : fx.box.all()) {
            if (ev.type == EventType(kTypeIoReadDone)) ++fx.read_count;
            if (ev.type == EventType(kTypeError)) ++fx.error_count;
        }
    };
    auto expect_second_arm_reported_as_error = [](const Fx& fx) {
        REQUIRE(fx.got_error);
        REQUIRE(fx.got_read);
        REQUIRE(fx.error_count == 1u);
        REQUIRE(fx.read_count == 1u);
    };

    auto fx = build_two_read_ops_on_same_fd();
    run_double_arm_same_fd_then_complete(*fx);
    expect_second_arm_reported_as_error(*fx);
}
