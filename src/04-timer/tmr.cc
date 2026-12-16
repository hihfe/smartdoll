#include <boost/heap/d_ary_heap.hpp>

#include <sys/timerfd.h>
#include <unistd.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "disp.h"
#include "log.h"
#include "tmr.h"
#include "tmr_internal.h"
#include "with.h"

namespace {

class TimerFd {
    int fd_ = -1;

public:
    bool init() {
        fd_ = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
        return fd_ >= 0;
    }
    void rebuild() {
        if (fd_ >= 0) ::close(fd_);
        init();
    }
    void set(uint64_t abs_ns) {
        itimerspec its{};
        its.it_value.tv_sec = time_t(abs_ns / 1'000'000'000);
        its.it_value.tv_nsec = long(abs_ns % 1'000'000'000);
        ::timerfd_settime(fd_, TFD_TIMER_ABSTIME, &its, nullptr);
    }
    void clear() {
        itimerspec its{};
        ::timerfd_settime(fd_, 0, &its, nullptr);
    }
    int fd() const { return fd_; }
    ~TimerFd() {
        if (fd_ >= 0) ::close(fd_);
    }
};

struct HeapItem {
    uint64_t    due_ns;
    TimerHandle id;
};
struct HeapItemCmp {
    bool operator()(const HeapItem& a, const HeapItem& b) const { return a.due_ns > b.due_ns; }
};

class TimerHeap {
public:
    using Heap = boost::heap::d_ary_heap<HeapItem, boost::heap::arity<2>,
                                        boost::heap::compare<HeapItemCmp>,
                                        boost::heap::mutable_<true>>;
    using Handle = Heap::handle_type;

    Handle push(uint64_t due_ns, TimerHandle id) { return h_.push(HeapItem{due_ns, id}); }
    void   erase(Handle handle) { h_.erase(handle); }
    void   pop() { h_.pop(); }
    const HeapItem& top() const { return h_.top(); }
    bool   empty() const { return h_.empty(); }
    uint64_t top_deadline() const { return h_.top().due_ns; }

private:
    Heap h_;
};

}

struct TimerEntry {
    TimerHeap::Handle heap;
    bool       in_heap = false;
    TimerSpec  spec;
    Event      tpl;
    uint64_t   next_ns = 0;
    uint64_t   seq = 0;
    bool       paused = false;
    uint64_t   paused_at_ns = 0;
};

class Timer {
public:
    explicit Timer(Dispatcher& dispatcher) : d(dispatcher) {}

    PipeId      inbox = kNoPipe;
    Dispatcher& d;
    std::mutex  mu;
    TimerFd     tfd;
    TimerHeap   heap;
    std::unordered_map<TimerHandle, TimerEntry> entries;
    std::unordered_map<GroupId, std::vector<TimerHandle>> groups;
    TimerHandle next = 1;
    size_t      late_cancels = 0;
    OpCtx       wait;
    uint64_t    expirations_buf = 0;
    std::atomic<bool> wait_inflight{false};
    std::atomic<bool> running{true};

    bool stopped() const { return !running.load(); }
};

namespace tmr {

uint64_t next_due(const TimerSpec& spec, uint64_t due_ns) {
    return due_ns + (spec.kind == TimerSpec::kEvery ? spec.every_ns : 0);
}

bool should_skip(const TimerSpec& spec, uint64_t due_ns, uint64_t now_ns, uint64_t expirations) {
    if (spec.kind != TimerSpec::kEvery || spec.every_ns == 0) return false;
    return expirations > 1 || now_ns >= due_ns + spec.every_ns;
}

uint64_t skip_beats(const TimerSpec& spec, uint64_t due_ns, uint64_t now_ns) {
    if (spec.kind != TimerSpec::kEvery || spec.every_ns == 0 || now_ns < due_ns) return due_ns;
    uint64_t k = (now_ns - due_ns) / spec.every_ns + 1;
    return due_ns + k * spec.every_ns;
}

Event deliver_template(const Event& tpl, uint64_t now_ns) {
    Event out = tpl;
    out.ts_ns = now_ns;
    return out;
}

Event make_fire_event(const TimerFire& f, uint64_t now_ns) {
    return Event{kTypeTimerFire, kInternalWakeSource, kNoPipe, now_ns, f, &kTypeTimerFire};
}

static void reschedule_locked(Timer& t) {
    if (t.heap.empty()) t.tfd.clear();
    else t.tfd.set(t.heap.top_deadline());
}

static void group_remove_locked(Timer& t, GroupId group, TimerHandle h) {
    if (!group) return;
    auto it = t.groups.find(group);
    if (it == t.groups.end()) return;
    auto& v = it->second;
    for (auto i = v.begin(); i != v.end(); ++i)
        if (*i == h) { v.erase(i); break; }
    if (v.empty()) t.groups.erase(it);
}

static bool cancel_locked(Timer& t, TimerHandle h) {
    auto it = t.entries.find(h);
    if (it == t.entries.end()) { t.late_cancels++; return false; }
    if (it->second.in_heap) t.heap.erase(it->second.heap);
    group_remove_locked(t, it->second.spec.group, h);
    t.entries.erase(it);
    return true;
}

static bool pause_locked(Timer& t, TimerHandle h) {
    auto it = t.entries.find(h);
    if (it == t.entries.end() || it->second.paused) return false;
    if (it->second.in_heap) { t.heap.erase(it->second.heap); it->second.in_heap = false; }
    it->second.paused = true;
    it->second.paused_at_ns = clock_ns();
    return true;
}

static bool resume_locked(Timer& t, TimerHandle h) {
    auto it = t.entries.find(h);
    if (it == t.entries.end() || !it->second.paused) return false;
    TimerEntry& e = it->second;
    uint64_t now = clock_ns();
    if (e.spec.kind == TimerSpec::kAt) {
        e.next_ns += now - e.paused_at_ns;
    } else {
        e.seq += (now - e.paused_at_ns) / e.spec.every_ns;
        e.next_ns = now + e.spec.every_ns;
    }
    e.paused = false;
    e.heap = t.heap.push(e.next_ns, h);
    e.in_heap = true;
    return true;
}

static void fire_one(Timer& t, const TimerFire& f, uint64_t now_ns) {
    auto it = t.entries.find(f.handle);
    if (it == t.entries.end()) return;
    TimerEntry& e = it->second;
    disp::post(t.d, deliver_template(e.tpl, now_ns));
    if (e.spec.kind == TimerSpec::kAt) {
        doll::log::markf("tmr", "fire", "handle=%llu type=%u due_ns=%llu",
                         (unsigned long long)f.handle, unsigned(e.tpl.type),
                         (unsigned long long)f.due_ns);
        group_remove_locked(t, e.spec.group, f.handle);
        t.entries.erase(it);
    } else {
        e.next_ns = next_due(e.spec, e.next_ns);
        e.heap = t.heap.push(e.next_ns, f.handle);
        e.in_heap = true;
    }
}

static void rearm_wait(Timer& t);

Aspect heap(Timer& t) {
    return Aspect{
        &t,
        [](void* state) -> Outcome {
            static_cast<Timer*>(state)->mu.lock();
            return Outcome::kEnter;
        },
        [](void* state) {
            Timer* timer = static_cast<Timer*>(state);
            std::lock_guard lk(timer->mu, std::adopt_lock);
            reschedule_locked(*timer);
        },
        "heap",
    };
}

void fire_due(Timer& t, uint64_t now_ns, uint64_t expirations) {
    struct RearmOnExit {
        Timer& t;
        ~RearmOnExit() { rearm_wait(t); }
    } rearm_on_exit{t};
    with(live(t), heap(t), [&] {
        while (!t.heap.empty() && t.heap.top().due_ns <= now_ns) {
            HeapItem top = t.heap.top();
            t.heap.pop();
            auto it = t.entries.find(top.id);
            if (it == t.entries.end()) continue;
            TimerEntry& e = it->second;
            e.in_heap = false;
            if (should_skip(e.spec, e.next_ns, now_ns, expirations)) {
                uint64_t new_due = skip_beats(e.spec, e.next_ns, now_ns);
                e.seq += (new_due - e.next_ns) / e.spec.every_ns;
                e.next_ns = new_due;
                e.heap = t.heap.push(new_due, top.id);
                e.in_heap = true;
                continue;
            }
            e.seq += 1;
            TimerFire fire{top.id, e.seq, e.next_ns, now_ns};
            fire_one(t, std::any_cast<TimerFire>(make_fire_event(fire, now_ns).payload), now_ns);
        }
    });
}

void on_timer_event(Timer& t, const Event& ev) {
    with(ev, {
        {kTypeTimeout, [&](const Event& e) {
            t.wait_inflight = false;
            fire_due(t, clock_ns(), std::any_cast<uint64_t>(e.payload));
        }},
        {kTypeError, [&](const Event&) {
            t.wait_inflight = false;
            with(heap(t), [&] {
                disp::cancel_fd(t.d, t.tfd.fd());
                t.tfd.rebuild();
                t.wait.fd = t.tfd.fd();
            });
            rearm_wait(t);
        }},
    });
}

static void rearm_wait(Timer& t) {
    if (t.wait_inflight.exchange(true)) return;
    disp::submit_op(t.d, t.wait);
}

TimerPtr create(Dispatcher& d) {
    TimerPtr t(new Timer(d));
    t->tfd.init();
    t->inbox = disp::open_pipe(d, [raw = t.get()](const Event& ev) { on_timer_event(*raw, ev); });
    OpCtx wait_op{};
    wait_op.kind = IoKind::kTimerWait;
    wait_op.fd = t->tfd.fd();
    wait_op.source = kInternalWakeSource;
    wait_op.pipe = t->inbox;
    wait_op.buf = &t->expirations_buf;
    wait_op.len = sizeof(t->expirations_buf);
    wait_op.row = &kOpTimerfdRead;
    t->wait = wait_op;
    rearm_wait(*t);
    return t;
}

TimerHandle arm(Timer& t, TimerSpec spec, Event tpl) {
    return with(live(t), heap(t), [&]() -> TimerHandle {
        TimerHandle h = t.next++;
        TimerEntry e;
        e.spec = spec;
        e.tpl = std::move(tpl);
        e.next_ns = spec.kind == TimerSpec::kAt ? spec.at_ns : clock_ns() + spec.every_ns;
        e.heap = t.heap.push(e.next_ns, h);
        e.in_heap = true;
        t.entries.emplace(h, std::move(e));
        if (spec.group) t.groups[spec.group].push_back(h);
        return h;
    });
}

bool cancel(Timer& t, TimerHandle h) {
    return with(live(t), heap(t), [&] { return cancel_locked(t, h); });
}

bool pause(Timer& t, TimerHandle h) {
    return with(live(t), heap(t), [&] { return pause_locked(t, h); });
}

bool resume(Timer& t, TimerHandle h) {
    return with(live(t), heap(t), [&] { return resume_locked(t, h); });
}

bool cancel_group(Timer& t, GroupId g) {
    return with(live(t), heap(t), [&] {
        auto it = t.groups.find(g);
        if (it == t.groups.end() || it->second.empty()) return false;
        auto handles = it->second;
        for (TimerHandle h : handles) cancel_locked(t, h);
        return true;
    });
}

bool pause_group(Timer& t, GroupId g) {
    return with(live(t), heap(t), [&] {
        auto it = t.groups.find(g);
        if (it == t.groups.end() || it->second.empty()) return false;
        for (TimerHandle h : it->second) pause_locked(t, h);
        return true;
    });
}

bool resume_group(Timer& t, GroupId g) {
    return with(live(t), heap(t), [&] {
        auto it = t.groups.find(g);
        if (it == t.groups.end() || it->second.empty()) return false;
        for (TimerHandle h : it->second) resume_locked(t, h);
        return true;
    });
}

void stop(Timer& t) {
    if (!t.running.exchange(false)) return;
    disp::cancel_fd(t.d, t.tfd.fd());
    with(heap(t), [&] {
        t.tfd.clear();
        while (!t.heap.empty()) t.heap.pop();
        t.entries.clear();
        t.groups.clear();
    });
    disp::close_pipe(t.d, t.inbox);
}

bool armed(Timer& t, TimerHandle h) {
    std::lock_guard lk(t.mu);
    return t.entries.find(h) != t.entries.end();
}

uint64_t seq_of(Timer& t, TimerHandle h) {
    std::lock_guard lk(t.mu);
    auto it = t.entries.find(h);
    return it == t.entries.end() ? 0 : it->second.seq;
}

size_t cancel_late_count(Timer& t) {
    std::lock_guard lk(t.mu);
    return t.late_cancels;
}

}

namespace tmr {
TimerHandle at(Timer& t, uint64_t abs_ns, Event tpl) {
    return arm(t, TimerSpec{TimerSpec::kAt, abs_ns, 0, 0}, std::move(tpl));
}
TimerHandle after(Timer& t, uint64_t delay_ns, Event tpl) {
    return arm(t, TimerSpec{TimerSpec::kAt, clock_ns() + delay_ns, 0, 0}, std::move(tpl));
}
TimerHandle every(Timer& t, uint64_t iv_ns, Event tpl) {
    return arm(t, TimerSpec{TimerSpec::kEvery, 0, iv_ns, 0}, std::move(tpl));
}
}

void TimerDeleter::operator()(Timer* p) const {
    if (p) {
        tmr::stop(*p);
        delete p;
    }
}
