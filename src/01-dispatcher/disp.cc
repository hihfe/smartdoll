#include <moodycamel/concurrentqueue.h>
#include <BS_thread_pool.hpp>

#include <sys/eventfd.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <any>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "disp.h"
#include "disp_proactor_interface.h"
#include "disp_internal.h"
#include "with.h"

namespace {

class MpmcQueue {
    moodycamel::ConcurrentQueue<Event> events_;

public:
    bool enqueue(Event&& event) { return events_.enqueue(std::move(event)); }
    bool enqueue(moodycamel::ProducerToken& token, Event&& event) {
        return events_.enqueue(token, std::move(event));
    }
    std::unique_ptr<moodycamel::ProducerToken> make_token() {
        return std::make_unique<moodycamel::ProducerToken>(events_);
    }
    bool try_dequeue(Event& event) { return events_.try_dequeue(event); }
    size_t size_approx() const { return events_.size_approx(); }
};

class ThreadPool {

    BS::thread_pool pool_{std::max(2u, std::thread::hardware_concurrency())};

public:
    void push(std::function<void()> task) { pool_.push_task(std::move(task)); }
};

}

namespace {

struct Pipe {
    PipeId      id = 0;
    Consumer    fn;
    std::mutex  mu;
    std::condition_variable cv;
    std::vector<Event> q;
    bool scheduled = false;
    bool draining = false;
    bool closed = false;
};

}

struct OpTable {
    using entry_type = OpCtx;
    using id_type = uint64_t;

    std::mutex mu;
    std::unordered_map<OpCtx*, std::unique_ptr<OpCtx>> by_ptr;
    uint64_t next_id = 1;
    size_t late_drops = 0;

    uint64_t alloc_id() {
        std::lock_guard lk(mu);
        return next_id++;
    }
    OpCtx& insert(OpCtx entry) {
        auto owned = std::make_unique<OpCtx>(std::move(entry));
        OpCtx* raw = owned.get();
        std::lock_guard lk(mu);
        by_ptr.emplace(raw, std::move(owned));
        return *raw;
    }
    OpCtx* find(const OpCtx* key) {
        std::lock_guard lk(mu);
        auto it = by_ptr.find(const_cast<OpCtx*>(key));
        return it == by_ptr.end() ? nullptr : it->second.get();
    }
    void erase(OpCtx& e) {
        std::lock_guard lk(mu);
        by_ptr.erase(&e);
    }
};

class Dispatcher {
public:

    std::unique_ptr<disp::detail::Proactor> proactor;
    ThreadPool pool;
    OpTable    ops;
    int        wake_fd = -1;
    uint64_t   wake_buf = 0;
    OpCtx      wake_op;
    std::atomic<bool> running{true};
    std::thread::id loop_id{};
    std::mutex mu;
    std::unordered_map<PipeId, std::shared_ptr<Pipe>> pipes;
    PipeId     next_pipe = 1;
    std::atomic<size_t> dropped{0};
    std::atomic<size_t> blocked_producers{0};
    std::mutex lanes_mu;
    std::condition_variable space_cv;
    std::unordered_map<PipeId, std::deque<Event>> lanes;
    size_t queued = 0;

    void evict_oldest_keep_latest_locked(PipeId pipe) {
        auto victim = lanes.end();
        if (auto it = lanes.find(pipe); it != lanes.end() && !it->second.empty()) {
            victim = it;
        } else {
            for (auto it = lanes.begin(); it != lanes.end(); ++it) {
                if (!it->second.empty()) { victim = it; break; }
            }
        }
        if (victim == lanes.end() || victim->second.empty()) return;
        victim->second.pop_front();
        --queued;
        dropped.fetch_add(1);
    }

    void wait_for_space_locked(std::unique_lock<std::mutex>& lk) {
        blocked_producers.fetch_add(1);
        space_cv.wait(lk, [&] {
            return !running.load() || queued < disp::kQueueHighWater;
        });
        blocked_producers.fetch_sub(1);
    }

    void enqueue(Event&& ev, Qos qos) {
        std::unique_lock lk(lanes_mu);
        if (qos == Qos::kKeepLatest && queued >= disp::kQueueHighWater)
            evict_oldest_keep_latest_locked(ev.pipe);
        if (qos == Qos::kBlock && queued >= disp::kQueueHighWater &&
            std::this_thread::get_id() != loop_id) {
            wait_for_space_locked(lk);
            if (!running.load()) return;
        }
        lanes[ev.pipe].push_back(std::move(ev));
        ++queued;
    }

    bool stopped() const { return !running.load(); }
    ~Dispatcher() {
        if (wake_fd >= 0) ::close(wake_fd);
    }
};

void DispatcherDeleter::operator()(Dispatcher* p) const { delete p; }

uint64_t clock_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

namespace disp {

std::optional<Event> translate(const Cqe& cqe, const OpCtx& ctx, uint64_t now_ns) {
    if (cqe.res < 0)
        return Event{kTypeError, ctx.source, ctx.pipe, now_ns,
                     IoResult{-int32_t(cqe.res), 0}, &kTypeError};
    switch (ctx.kind) {
    case IoKind::kEventFdWake:
        if (ctx.source == kInternalWakeSource)
            return std::nullopt;
        return Event{kTypeWake, ctx.source, ctx.pipe, now_ns, {}, &kTypeWake};
    case IoKind::kTimerWait: {
        uint64_t expirations = uint64_t(cqe.res);
        if (cqe.res == int64_t(sizeof(uint64_t)) && ctx.buf)
            expirations = *static_cast<const uint64_t*>(ctx.buf);
        return Event{kTypeTimeout, ctx.source, ctx.pipe, now_ns, expirations, &kTypeTimeout};
    }
    case IoKind::kSocketRead:
    case IoKind::kDeviceIo:
        return Event{kTypeIoReadDone, ctx.source, ctx.pipe, now_ns,
                     IoResult{0, size_t(cqe.res)}, &kTypeIoReadDone};
    case IoKind::kSocketWrite:
        return Event{kTypeIoWriteDone, ctx.source, ctx.pipe, now_ns,
                     IoResult{0, size_t(cqe.res)}, &kTypeIoWriteDone};
    }
    return std::nullopt;
}

bool should_drop(const Event& ev, size_t qlen) {
    Qos qos = ev.def ? ev.def->qos : Qos::kBlock;
    switch (qos) {
    case Qos::kBlock:      return false;
    case Qos::kDropCount:  return qlen >= kQueueHighWater;
    case Qos::kKeepLatest: return false;
    }
    return false;
}

size_t blocked_producer_count(Dispatcher& d) {
    return d.blocked_producers.load();
}

size_t queue_len(Dispatcher& d) {
    return with(live(d), [&]() -> size_t {
        std::lock_guard lk(d.lanes_mu);
        return d.queued;
    });
}
size_t late_drop_count(Dispatcher& d) {
    std::lock_guard lk(d.ops.mu);
    return d.ops.late_drops;
}
size_t drop_count(Dispatcher& d) { return d.dropped.load(); }

static void drain_pipe(std::shared_ptr<Pipe> pipe);
static void cancel_now(Dispatcher& d, int fd);
static void handle_completions(Dispatcher& d, const std::vector<detail::Completion>& completions,
                               uint64_t now_ns);

void enqueue_event(Dispatcher& d, Event&& ev) {
    Qos qos = ev.def ? ev.def->qos : Qos::kBlock;
    bool ok = with(backpressure(d, ev), [&] {
        d.enqueue(std::move(ev), qos);
        return true;
    });
    if (!ok) d.dropped++;
}

static void submit_now(Dispatcher& d, OpCtx op) {
    const OpPolicy& row = op.row ? *op.row : kOpUringIo;
    with(ticket(d.ops, std::move(op), row, nullptr, 0, Event{}), [&](OpCtx& ctx) {
        const bool fd_open = ::fcntl(ctx.fd, F_GETFD) >= 0;

        if (fd_open && d.proactor->arm(ctx)) return;

        if (::fcntl(ctx.fd, F_GETFD) < 0) {
            doll::log::markf("disp", "arm_abandoned", "fd=%d kind=%d", ctx.fd, int(ctx.kind));
            std::vector<detail::Completion> completions;
            completions.push_back(detail::Completion{-EBADF, &ctx, true});
            handle_completions(d, completions, clock_ns());
            return;
        }
        std::vector<detail::Completion> completions;
        completions.push_back(detail::Completion{-EBUSY, &ctx, false});
        handle_completions(d, completions, clock_ns());
    });
}

void submit_op(Dispatcher& d, OpCtx op) {
    with(live(d), [&] {
        if (std::this_thread::get_id() == d.loop_id) submit_now(d, std::move(op));
        else post(d, Event{kTypeSubmitOp, kInternalWakeSource, kNoPipe, clock_ns(),
                           std::move(op), &kTypeSubmitOp});
    });
}

void cancel_fd(Dispatcher& d, int fd) {
    with(live(d), [&] {
        if (std::this_thread::get_id() == d.loop_id) cancel_now(d, fd);
        else post(d, Event{kTypeCancelFd, kInternalWakeSource, kNoPipe, clock_ns(),
                           fd, &kTypeCancelFd});
    });
}

void post(Dispatcher& d, Event ev) {
    with(live(d), [&] {
        enqueue_event(d, std::move(ev));
        uint64_t one = 1;
        (void)::write(d.wake_fd, &one, sizeof(one));
    });
}

void submit(Dispatcher& d, Task t) {
    with(live(d), [&] {
        d.pool.push(std::move(t.fn));
    });
}

PipeId open_pipe(Dispatcher& d, Consumer fn) {
    return with(live(d), [&]() -> PipeId {
        std::lock_guard lk(d.mu);
        PipeId id = d.next_pipe++;
        auto pipe = std::make_shared<Pipe>();
        pipe->id = id;
        pipe->fn = std::move(fn);
        d.pipes.emplace(id, std::move(pipe));
        return id;
    });
}

void close_pipe(Dispatcher& d, PipeId id) {
    with(live(d), [&] {
        std::shared_ptr<Pipe> pipe;
        {
            std::lock_guard lk(d.mu);
            auto it = d.pipes.find(id);
            if (it == d.pipes.end()) return;
            pipe = it->second;
            d.pipes.erase(it);
        }
        std::unique_lock lk(pipe->mu);
        pipe->closed = true;
        pipe->cv.wait(lk, [&] { return !pipe->draining; });
    });
}

static std::vector<Event> take_queued_events(Dispatcher& d) {
    std::vector<Event> batch;
    {
        std::lock_guard lk(d.lanes_mu);
        size_t total = 0;
        for (auto& [_, lane] : d.lanes) total += lane.size();
        if (total == 0) return batch;
        batch.reserve(total);
        for (auto& [_, lane] : d.lanes) {
            for (auto& ev : lane) batch.push_back(std::move(ev));
            lane.clear();
        }
        d.queued = 0;
    }
    d.space_cv.notify_all();
    return batch;
}

static void route_queued_event(Dispatcher& d, Event& ev) {
    if (ev.type == EventType(kTypeSubmitOp)) {
        if (d.running.load()) submit_now(d, std::any_cast<OpCtx>(ev.payload));
        return;
    }
    if (ev.type == EventType(kTypeCancelFd)) {
        if (d.running.load()) cancel_now(d, std::any_cast<int>(ev.payload));
        return;
    }
    std::shared_ptr<Pipe> pipe;
    {
        std::lock_guard lk(d.mu);
        auto it = d.pipes.find(ev.pipe);
        if (it != d.pipes.end()) pipe = it->second;
    }
    if (!pipe) { d.dropped++; return; }
    bool schedule = false;
    {
        std::lock_guard lk(pipe->mu);
        if (pipe->closed) { d.dropped++; return; }
        pipe->q.push_back(std::move(ev));
        schedule = !pipe->scheduled;
        if (schedule) pipe->scheduled = true;
    }
    if (schedule) d.pool.push([pipe] { drain_pipe(pipe); });
}

void dispatch_to_pipes(Dispatcher& d) {
    for (;;) {
        auto batch = take_queued_events(d);
        if (batch.empty()) return;
        for (Event& ev : batch) route_queued_event(d, ev);
    }
}

static void drain_pipe(std::shared_ptr<Pipe> pipe) {
    for (;;) {
        std::vector<Event> batch;
        {
            std::unique_lock lk(pipe->mu);
            if (pipe->closed) { pipe->scheduled = false; return; }
            batch.swap(pipe->q);
            pipe->draining = true;
        }
        for (auto& ev : batch) pipe->fn(ev);
        {
            std::unique_lock lk(pipe->mu);
            pipe->draining = false;
            pipe->cv.notify_all();
            if (pipe->closed || pipe->q.empty()) { pipe->scheduled = false; return; }
        }
    }
}

static void cancel_now(Dispatcher& d, int fd) {
    std::vector<detail::Completion> completions;
    (void)d.proactor->cancel_fd(fd, completions);
    handle_completions(d, completions, clock_ns());
}

static void handle_completions(Dispatcher& d, const std::vector<detail::Completion>& completions,
                               uint64_t now_ns) {
    for (const auto& completion : completions) {
        auto* op = completion.op;
        if (!op) continue;
        const OpPolicy& row = op->row ? *op->row : kOpUringIo;
        if (completion.silent) {
            with(settle(d.ops, op, row, nullptr), [&](OpCtx&) {});
            continue;
        }
        Cqe cqe{completion.res, uint64_t(op)};
        if (op->kind == IoKind::kEventFdWake && op->source == kInternalWakeSource) {
            with(settle(d.ops, op, row, nullptr), rearm(d, *op), [&](OpCtx& ctx) {
                (void)translate(cqe, ctx, now_ns);
            });
        } else {
            with(settle(d.ops, op, row, nullptr), [&](OpCtx& ctx) {
                if (auto ev = translate(cqe, ctx, now_ns)) enqueue_event(d, std::move(*ev));
            });
        }
    }
}

void run(Dispatcher& d) {
    d.loop_id = std::this_thread::get_id();
    std::vector<detail::Completion> completions;
    while (d.running.load()) {
        completions.clear();
        d.proactor->wait(completions);
        uint64_t now_ns = clock_ns();
        handle_completions(d, completions, now_ns);
        dispatch_to_pipes(d);
    }
    dispatch_to_pipes(d);
}

static std::unique_ptr<detail::Proactor> select_proactor() {
    const char* forced = std::getenv("DOLL_DISP_BACKEND");
    const std::string mode = forced ? forced : "auto";
    if (mode != "auto" && mode != "uring" && mode != "epoll")
        throw std::runtime_error("disp: DOLL_DISP_BACKEND 取值须为 auto|uring|epoll，得到: " + mode);
    if (mode != "epoll") {
        if (auto proactor = detail::make_uring()) return proactor;
        if (mode == "uring")
            throw std::runtime_error("disp: DOLL_DISP_BACKEND=uring 但 io_uring 不可用");
    }
    if (auto proactor = detail::make_epoll()) return proactor;
    if (mode == "epoll")
        throw std::runtime_error("disp: DOLL_DISP_BACKEND=epoll 但 epoll 后端不可用");
    throw std::runtime_error("disp: 无可用事件后端（DOLL_DISP_BACKEND=auto：io_uring 与 epoll 均不可用）");
}

DispatcherPtr create() {
    auto proactor = select_proactor();
    auto d = DispatcherPtr(new Dispatcher());
    d->proactor = std::move(proactor);
    d->wake_fd = ::eventfd(0, EFD_NONBLOCK);
    d->wake_op = OpCtx{.kind = IoKind::kEventFdWake, .fd = d->wake_fd,
                       .source = kInternalWakeSource, .pipe = kNoPipe,
                       .buf = &d->wake_buf, .len = sizeof(d->wake_buf)};
    submit_now(*d, d->wake_op);
    return d;
}

void stop(Dispatcher& d) {
    if (!d.running.exchange(false)) return;
    uint64_t one = 1;
    (void)::write(d.wake_fd, &one, sizeof(one));
    d.space_cv.notify_all();
    dispatch_to_pipes(d);
}

}
