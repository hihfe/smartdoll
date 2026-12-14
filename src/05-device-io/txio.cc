// ===== txio.cc：05 事务侧实现 =====
// 资源聚合体 TxnIo + 账本 IoTicket + DeviceShell 注入缝 + 门面。
// 事务单：ticket 登记 + 看门狗 → defer 提交 01 线程池 → 完成 settle + 投 450/451；
// 订阅：tmr::every 到点发起一次读（设备忙则丢拍），事件型设备投 452；
// 超时/不可恢复错误：置死设备 + 403，之后拒新单。
// 封装靠文件边界：应用层只 include txio.h（白盒见 txio_internal.h）。

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "txio.h"
#include "txio_internal.h"
#include "with.h"

namespace {

constexpr uint64_t kMinTimeoutNs = 1'000'000;   // 1ms：deadline 已过时也留一点窗口，避免立即自杀

void on_event(TxnIo&, const Event&);
void wait_tickets_empty(TxnIo&);
void cancel_all(TxnIo&);

enum class TicketKind : uint8_t { kRead, kCommand, kWatch };

// 事务/订阅档案：ticket/settle 协议要求 .id/.inflight/.th
struct IoTicket {
    IoId        id = 0;
    DeviceId    dev = 0;
    uint32_t    channel = 0;
    uint32_t    action = 0;
    PipeId      reply = 0;
    TicketKind  kind = TicketKind::kRead;
    bool        is_event = false;     // 事件型读：产物投 452
    uint64_t    period_ns = 0;        // kWatch：订阅周期
    uint64_t    watchdog_ns = 0;      // 看门狗阈值（超时上报 stall）
    TimerHandle th = 0;               // 看门狗 / 订阅定时器句柄
    int         inflight = 0;
    bool        cancelled = false;
};

struct TicketTable {
    using entry_type = IoTicket;
    using id_type = IoId;

    IoId alloc_id() {
        std::lock_guard lk(mu);
        return next_id++;
    }
    IoTicket& insert(IoTicket entry) {
        std::lock_guard lk(mu);
        return entries.emplace(entry.id, std::move(entry)).first->second;
    }
    IoTicket* find(IoId id) {
        std::lock_guard lk(mu);
        auto it = entries.find(id);
        return it == entries.end() ? nullptr : &it->second;
    }
    void erase(IoTicket& entry) {
        std::lock_guard lk(mu);
        entries.erase(entry.id);
    }
    void mark_cancelled(IoId id) {
        std::lock_guard lk(mu);
        auto it = entries.find(id);
        if (it != entries.end()) it->second.cancelled = true;
    }
    size_t size() const {
        std::lock_guard lk(mu);
        return entries.size();
    }
    std::vector<IoTicket> snapshot() const {
        std::lock_guard lk(mu);
        std::vector<IoTicket> out;
        out.reserve(entries.size());
        for (const auto& [_, entry] : entries) out.push_back(entry);
        return out;
    }

    mutable std::mutex mu;
    std::unordered_map<IoId, IoTicket> entries;
    IoId next_id = 1;
    std::atomic<size_t> late_drops{0};
};

struct DeviceRec {
    DeviceId        id = 0;
    DeviceSpec      spec{};
    DeviceShellPtr  shell;
    PipeId          events = 0;
    std::atomic<bool> dead{false};
    std::atomic<bool> busy{false};    // 同设备事务串行
};

Event timer_template(DeviceId dev, PipeId pipe, IoId id) {
    Event ev{};
    ev.type = kTypeTxTimer;
    ev.source = dev;
    ev.pipe = pipe;
    ev.ts_ns = 0;
    ev.payload = txio::TxTimerPayload{id};
    ev.def = &kTypeTxTimer;
    return ev;
}

OpPolicy row_for(const DeviceSpec& spec, bool is_event) {
    if (is_event) return kOpEventIo;
    OpPolicy row = kOpTxIo;
    if (spec.watchdog_ns != 0) row.timeout_ns = spec.watchdog_ns;
    return row;
}

}  // namespace

// ===== 资源聚合体（应用层只见前向声明） =====
class TxnIo {
public:
    TxnIo(Dispatcher& dispatcher, Timer& timer_service, Ipc& ipc_endpoint)
        : d(dispatcher), timer(timer_service), ip(ipc_endpoint) {
        inbox = disp::open_pipe(d, [this](const Event& ev) { on_event(*this, ev); });
    }
    ~TxnIo() { shutdown(); }

    bool stopped() const { return !live.load(std::memory_order_acquire); }

    void shutdown() {
        if (!live.exchange(false, std::memory_order_acq_rel)) return;
        cancel_all(*this);
        wait_tickets_empty(*this);
        {
            std::lock_guard lk(devices_mu);
            devices.clear();                 // shell 析构关闭设备
        }
        if (inbox != kNoPipe) {
            disp::close_pipe(d, inbox);
            inbox = kNoPipe;
        }
    }

    Dispatcher& d;
    Timer&      timer;
    Ipc&        ip;
    PipeId      inbox = kNoPipe;
    std::atomic<bool> live{true};

    mutable std::mutex devices_mu;
    std::unordered_map<DeviceId, std::shared_ptr<DeviceRec>> devices;
    DeviceId next_device = 1;

    TicketTable tickets;
    std::mutex done_mu;
    std::condition_variable done_cv;
    std::atomic<uint64_t> dropped_ops{0};
    std::atomic<uint64_t> dropped_ticks{0};
};

void TxnIoDeleter::operator()(TxnIo* p) const { delete p; }

namespace {

std::shared_ptr<DeviceRec> find_device(TxnIo& io, DeviceId id) {
    std::lock_guard lk(io.devices_mu);
    auto it = io.devices.find(id);
    return it == io.devices.end() ? nullptr : it->second;
}

void wait_tickets_empty(TxnIo& io) {
    while (io.tickets.size() != 0) {
        std::unique_lock lk(io.done_mu);
        io.done_cv.wait_for(lk, std::chrono::milliseconds(1));
    }
}

void mark_dead(TxnIo& io, DeviceId dev, int32_t why, uint64_t stall_ns) {
    auto rec = find_device(io, dev);
    if (!rec) return;
    bool expected = false;
    if (!rec->dead.compare_exchange_strong(expected, true)) return;
    rec->busy.store(false, std::memory_order_release);
    disp::post(io.d, devio::make_device_dead(dev, why, stall_ns, clock_ns(), rec->events));
}

void finish_read(TxnIo& io, IoId id, DeviceId dev, int rc, double value,
                 uint32_t code, bool is_event) {
    OpPolicy row = is_event ? kOpEventIo : kOpTxIo;
    if (rc < 0 && txio::is_fatal_periph_error(rc)) {
        mark_dead(io, dev, rc, 0);                 // 置死即释放 busy：新单必须被拒
    } else {
        auto rec = find_device(io, dev);
        if (rec) rec->busy.store(false, std::memory_order_release);   // 壳已返回，先让位再投回执
    }
    with(settle(io.tickets, id, row, &io.timer), [&](IoTicket& tk) {
        const uint64_t now = clock_ns();
        if (is_event && rc > 0) {
            disp::post(io.d, txio::make_device_event(tk.dev, code, now, tk.reply));
        } else if (!is_event && rc >= 0) {
            disp::post(io.d, txio::make_sensor_sample(tk.dev, tk.channel, value, now, tk.reply));
        } else if (rc < 0 && !txio::is_fatal_periph_error(rc)) {
            io.dropped_ops.fetch_add(1, std::memory_order_relaxed);
        }
    });
}

void finish_command(TxnIo& io, IoId id, DeviceId dev, uint32_t action, int rc) {
    if (rc < 0 && txio::is_fatal_periph_error(rc)) {
        mark_dead(io, dev, rc, 0);                 // 置死即释放 busy
    } else {
        auto rec = find_device(io, dev);
        if (rec) rec->busy.store(false, std::memory_order_release);   // 壳已返回，先让位再投回执
    }
    with(settle(io.tickets, id, kOpTxIo, &io.timer), [&](IoTicket& tk) {
        const int32_t status = rc < 0 ? rc : 0;
        disp::post(io.d, txio::make_actuator_done(tk.dev, action, status, clock_ns(), tk.reply));
    });
}

bool acquire_device_slot(TxnIo& io, const std::shared_ptr<DeviceRec>& rec) {
    bool expected = false;
    if (rec->busy.compare_exchange_strong(expected, true)) return true;
    io.dropped_ops.fetch_add(1, std::memory_order_relaxed);
    return false;
}

IoTicket make_read_ticket(TxnIo& io, DeviceId dev, uint32_t channel, PipeId reply,
                          bool is_event) {
    IoTicket entry{};
    entry.dev = dev;
    entry.channel = channel;
    entry.reply = reply;
    entry.kind = TicketKind::kRead;
    entry.is_event = is_event;
    entry.id = io.tickets.alloc_id();
    return entry;
}

IoId submit_read(TxnIo& io, const std::shared_ptr<DeviceRec>& rec, IoTicket entry,
                 OpPolicy row) {
    const DeviceId dev = entry.dev;
    const uint32_t channel = entry.channel;
    const bool is_event = entry.is_event;
    const IoId id = entry.id;
    with(live(io),
         ticket(io.tickets, entry, row, &io.timer, row.timeout_ns,
                timer_template(dev, io.inbox, id)),
         defer(io.d),
         [&io, dev, channel, is_event, rec, id](IoTicket&) {
             int rc = 0;
             double value = 0;
             uint32_t code = 0;
             if (rec->dead.load(std::memory_order_acquire)) {
                 rc = -ENODEV;
             } else if (is_event) {
                 rc = rec->shell->poll_event(code);
             } else {
                 rc = rec->shell->sample(channel, value);
             }
             finish_read(io, id, dev, rc, value, code, is_event);   // id 提交前取好：延迟体不得引用表内条目
         });
    if (io.stopped()) rec->busy.store(false, std::memory_order_release);   // live 拒绝兜底
    return id;
}

IoId start_read(TxnIo& io, DeviceId dev, uint32_t channel, PipeId reply, bool is_event) {
    if (io.stopped()) return 0;
    auto rec = find_device(io, dev);
    if (!rec || rec->dead.load(std::memory_order_acquire)) return 0;
    if (!acquire_device_slot(io, rec)) return 0;

    IoTicket entry = make_read_ticket(io, dev, channel, reply, is_event);
    OpPolicy row = row_for(rec->spec, is_event);
    entry.watchdog_ns = row.timeout_ns;
    return submit_read(io, rec, std::move(entry), row);
}

void on_watchdog(TxnIo& io, IoId id) {
    with(settle(io.tickets, id, kOpTxIo, &io.timer), [&](IoTicket& tk) {
        mark_dead(io, tk.dev, -ETIMEDOUT, tk.watchdog_ns);
    });
}

void start_watch_read(TxnIo& io, const IoTicket& subscription) {
    auto rec = find_device(io, subscription.dev);
    if (!rec || rec->dead.load(std::memory_order_acquire)) {
        io.dropped_ticks.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (start_read(io, subscription.dev, subscription.channel, subscription.reply,
                   rec->spec.kind == kEvent) == 0) {
        io.dropped_ticks.fetch_add(1, std::memory_order_relaxed);
    }
}

void cancel_all(TxnIo& io) {
    auto entries = io.tickets.snapshot();
    for (const auto& entry : entries) {
        if (entry.kind == TicketKind::kWatch) {
            with(settle(io.tickets, entry.id, kOpEventIo, &io.timer), [](IoTicket&) {});
        } else {
            io.tickets.mark_cancelled(entry.id);
            if (entry.th) (void)tmr::cancel(io.timer, entry.th);
        }
    }
}

}  // namespace

// ===== 内脏纯函数 =====

namespace txio {

bool is_fatal_periph_error(int rc) {
    const int err = rc < 0 ? -rc : rc;
    return err == ENODEV || err == ENXIO || err == EBADF || err == EACCES;
}

uint64_t command_timeout_ns(const DeviceSpec& spec, const ActuatorCommand& cmd, uint64_t now_ns) {
    uint64_t timeout = spec.watchdog_ns != 0 ? spec.watchdog_ns : kOpTxIo.timeout_ns;
    if (cmd.deadline_ns != 0) {
        const uint64_t remaining = cmd.deadline_ns > now_ns ? cmd.deadline_ns - now_ns : 0;
        timeout = std::min(timeout, remaining);
    }
    return timeout != 0 ? timeout : kMinTimeoutNs;
}

Event make_sensor_sample(DeviceId dev, uint32_t channel, double value,
                         uint64_t now_ns, PipeId pipe) {
    Event ev{};
    ev.type = kTypeSensorSample;
    ev.source = dev;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = SensorSample{dev, channel, value, now_ns};
    ev.def = &kTypeSensorSample;
    return ev;
}

Event make_actuator_done(DeviceId dev, uint32_t action, int32_t status,
                         uint64_t now_ns, PipeId pipe) {
    Event ev{};
    ev.type = kTypeActuatorDone;
    ev.source = dev;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = ActuatorResult{dev, action, status};
    ev.def = &kTypeActuatorDone;
    return ev;
}

Event make_device_event(DeviceId dev, uint32_t code, uint64_t now_ns, PipeId pipe) {
    Event ev{};
    ev.type = kTypeDeviceEvent;
    ev.source = dev;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = DeviceEventInfo{dev, code, now_ns};
    ev.def = &kTypeDeviceEvent;
    return ev;
}

TxnInfo txn_info(TxnIo& io) {
    TxnInfo info{};
    {
        std::lock_guard lk(io.devices_mu);
        info.devices = io.devices.size();
    }
    info.tickets = io.tickets.size();
    info.late_drops = io.tickets.late_drops.load();
    info.dropped_ops = io.dropped_ops.load();
    info.dropped_ticks = io.dropped_ticks.load();
    return info;
}

// ===== 门面 =====

TxnIoPtr create(Dispatcher& d, Timer& t, Ipc& ip) {
    return TxnIoPtr(new TxnIo(d, t, ip));
}

DeviceFactory default_device_factory() {
#ifdef DOLL_WITH_PERIPHERY
    return [](const DeviceSpec& spec) -> DeviceShellPtr {
        return make_periphery_shell(spec);
    };
#else
    return {};   // 无 libperiphery/设备协议时不开真壳；测试与上层经 attach 注入
#endif
}

DeviceId attach(TxnIo& io, const DeviceSpec& spec, PipeId events, DeviceFactory factory) {
    return with(live(io), [&]() -> DeviceId {
        if (!factory) return 0;
        if (spec.kind != kTransaction && spec.kind != kEvent) return 0;
        if (spec.bus < kI2c || spec.bus > kGpio) return 0;
        DeviceShellPtr shell = factory(spec);
        if (!shell) return 0;
        auto rec = std::make_shared<DeviceRec>();
        {
            std::lock_guard lk(io.devices_mu);
            rec->id = io.next_device++;
            rec->spec = spec;
            rec->events = events;
            rec->shell = std::move(shell);
            io.devices.emplace(rec->id, rec);
        }
        return rec->id;
    });
}

IoId read(TxnIo& io, DeviceId dev, uint32_t channel, PipeId reply) {
    auto rec = find_device(io, dev);
    if (!rec) return 0;
    return start_read(io, dev, channel, reply, rec->spec.kind == kEvent);
}

IoId command(TxnIo& io, const ActuatorCommand& cmd, PipeId reply) {
    if (io.stopped()) return 0;
    auto rec = find_device(io, cmd.dev);
    if (!rec || rec->dead.load(std::memory_order_acquire)) return 0;
    bool expected = false;
    if (!rec->busy.compare_exchange_strong(expected, true)) {
        io.dropped_ops.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    IoTicket entry{};
    entry.dev = cmd.dev;
    entry.reply = reply;
    entry.action = cmd.action;
    entry.kind = TicketKind::kCommand;
    entry.id = io.tickets.alloc_id();
    OpPolicy row = kOpTxIo;
    row.timeout_ns = command_timeout_ns(rec->spec, cmd, clock_ns());
    entry.watchdog_ns = row.timeout_ns;

    with(live(io),
         ticket(io.tickets, entry, row, &io.timer, row.timeout_ns,
                timer_template(cmd.dev, io.inbox, entry.id)),
         defer(io.d),
         [&io, cmd, rec, id = entry.id](IoTicket&) {
             const int rc = rec->shell->command(cmd.action, cmd.arg);
             finish_command(io, id, cmd.dev, cmd.action, rc);   // id 提交前取好：延迟体不得引用表内条目
         });
    if (io.stopped()) rec->busy.store(false, std::memory_order_release);
    return entry.id;
}

IoId watch(TxnIo& io, DeviceId dev, uint32_t channel, uint64_t period_ns, PipeId reply) {
    if (io.stopped() || period_ns == 0) return 0;
    auto rec = find_device(io, dev);
    if (!rec || rec->dead.load(std::memory_order_acquire)) return 0;

    IoTicket entry{};
    entry.dev = dev;
    entry.channel = channel;
    entry.reply = reply;
    entry.kind = TicketKind::kWatch;
    entry.is_event = rec->spec.kind == kEvent;
    entry.period_ns = period_ns;
    entry.id = io.tickets.alloc_id();

    with(live(io),
         ticket(io.tickets, entry, kOpEventIo, &io.timer, 0, Event{}),
         [&io, dev, channel, period_ns](IoTicket& tk) {
             tk.period_ns = period_ns;
             tk.th = tmr::every(io.timer, period_ns, timer_template(dev, io.inbox, tk.id));
             (void)channel;
         });
    if (!io.tickets.find(entry.id)) return 0;
    return entry.id;
}

bool cancel(TxnIo& io, IoId id) {
    if (io.stopped()) return false;
    IoTicket snapshot{};
    {
        std::lock_guard lk(io.tickets.mu);
        auto it = io.tickets.entries.find(id);
        if (it == io.tickets.entries.end()) return false;
        it->second.cancelled = true;
        snapshot = it->second;
    }
    if (snapshot.th) (void)tmr::cancel(io.timer, snapshot.th);
    if (snapshot.kind == TicketKind::kWatch) {
        with(settle(io.tickets, id, kOpEventIo, &io.timer), [](IoTicket&) {});
    }
    return true;
}

void stop(TxnIo& io) { io.shutdown(); }

}  // namespace txio

// ===== 事件回流（TxnIo 内部；放在类外，供 lambda 前向调用） =====

namespace {

void on_event(TxnIo& io, const Event& ev) {
    if (io.stopped()) return;
    if (ev.type != kTypeTxTimer) return;
    const auto* payload = std::any_cast<txio::TxTimerPayload>(&ev.payload);
    if (!payload) return;
    auto* tk = io.tickets.find(payload->id);
    if (!tk) return;
    if (tk->kind == TicketKind::kWatch) {
        start_watch_read(io, *tk);
    } else {
        on_watchdog(io, payload->id);
    }
}

}  // namespace
