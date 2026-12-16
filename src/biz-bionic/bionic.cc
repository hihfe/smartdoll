#include "bionic_internal.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "dlg.h"
#include "with.h"

namespace bionic {

namespace {

using json = nlohmann::json;

Action make_configure(SvcId svc, const char* verb, const char* args) {
    Action action{};
    action.kind = kActBioConfigure;
    action.bio = SvcReq{svc, verb, args, 0};
    return action;
}

Action make_trigger(SvcId svc, const char* verb, const char* args) {
    Action action{};
    action.kind = kActBioTrigger;
    action.bio = SvcReq{svc, verb, args, 0};
    return action;
}

Action make_enter(uint8_t mode) {
    Action action{};
    action.kind = kActEnterMode;
    action.mode = mode;
    return action;
}

Action make_say(uint8_t reason) {
    Action action{};
    action.kind = kActSay;
    action.reason = reason;
    return action;
}

BehaviorRow make_behavior(Trigger when, std::vector<Action> then) {
    BehaviorRow row{};
    row.when = when;
    row.then = std::move(then);
    return row;
}

const ModeRow* find_mode_row(const Bionic& b, uint8_t mode) {
    for (const auto& row : b.modes)
        if (row.mode == mode) return &row;
    return nullptr;
}

template <class T>
T read_uint(const json& object, const char* key, T fallback) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer()) return fallback;
    if (it->is_number_unsigned()) return static_cast<T>(it->get<uint64_t>());
    const int64_t value = it->get<int64_t>();
    if (value < 0) return fallback;
    return static_cast<T>(value);
}

std::string read_string(const json& object, const char* key, std::string fallback = {}) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return fallback;
    return it->get<std::string>();
}

std::string encode_notify(const Event& ev) {
    json body;
    body["ev"] = ev.type;
    body["ts"] = ev.ts_ns;
    if (ev.type == kTypeBionicSay) {
        const auto& say = std::any_cast<const BionicSay&>(ev.payload);
        body["reason"] = say.reason;
        body["text"] = say.text;
        body["t_ns"] = say.t_ns;
    } else if (ev.type == kTypeBionicMode) {
        const auto& mode = std::any_cast<const BionicMode&>(ev.payload);
        body["mode"] = mode.mode;
        body["t_ns"] = mode.t_ns;
    } else if (ev.type == kTypeBionicModeTimer) {
        const auto& timer = std::any_cast<const BionicModeTimer&>(ev.payload);
        body["mode"] = timer.mode;
        body["t_ns"] = timer.t_ns;
    }
    return body.dump();
}

void send_notify_locked(Bionic& b, const Event& ev) {
    if (b.hub == 0) {
        ++b.dropped_notifies;
        return;
    }
    IpcMessage message{};
    message.body = encode_notify(ev);
    ipc::notify(b.ipc, b.hub, std::move(message));
    ++b.sent_notifies;
}

void request_say_locked(Bionic& b, uint8_t reason, std::string text) {
    if (!b.live.load(std::memory_order_acquire)) return;
    const uint64_t now = clock_ns();
    const Event ev = to_event(BionicSay{reason, std::move(text), now}, b.inbox, now);
    send_notify_locked(b, ev);
}

void enter_mode_locked(Bionic& b, uint8_t mode);

void dispatch_notify_json(Bionic& b, const std::string& body) {
    const json parsed = json::parse(body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
        ++b.dropped_events;
        return;
    }
    const auto ev_it = parsed.find("ev");
    if (ev_it == parsed.end() || !ev_it->is_number_integer()) {
        ++b.dropped_events;
        return;
    }
    const int event_id = ev_it->get<int>();
    const uint64_t ts = read_uint<uint64_t>(parsed, "ts", read_uint<uint64_t>(parsed, "t_ns", 0));
    if (event_id == int(kTypeDlgState)) {
        DlgStateInfo info{};
        info.session = read_uint<uint64_t>(parsed, "session", 0);
        info.state = read_uint<uint8_t>(parsed, "state", kDlgIdle);
        info.turn_seq = read_uint<uint32_t>(parsed, "turn_seq", 0);
        info.t_ns = ts;
        on_dlg_state(b, info);
        return;
    }
    if (event_id == int(kTypeDlgCue)) {
        DlgCue cue{};
        cue.session = read_uint<uint64_t>(parsed, "session", 0);
        cue.kind = read_uint<uint8_t>(parsed, "kind", kCueKeyword);
        cue.phrase = read_string(parsed, "phrase");
        cue.t_ns = ts;
        on_dlg_cue(b, cue);
        return;
    }
    ++b.dropped_events;
}

bool take_payload(const Event& ev, auto& out) {
    using T = std::decay_t<decltype(out)>;
    if (const auto* payload = std::any_cast<T>(&ev.payload)) {
        out = *payload;
        return true;
    }
    return false;
}

}

std::vector<ModeRow> make_default_mode_table() {
    std::vector<ModeRow> modes;
    modes.push_back(ModeRow{
        kModeAwake,
        {make_configure(kSvcTemp, "target", R"({"celsius":37.0,"window":0.5})"),
         make_configure(kSvcMotion, "scale", R"({"scale":1.0})"),
         make_trigger(kSvcBreath, "curve", R"({"curve":"calm"})"),
         make_trigger(kSvcHeart, "rate", R"({"name":"calm"})")},
        std::nullopt});
    modes.push_back(ModeRow{
        kModeSleep,
        {make_configure(kSvcTemp, "target", R"({"celsius":36.5,"window":0.5})"),
         make_configure(kSvcMotion, "scale", R"({"scale":0.5})"),
         make_trigger(kSvcBreath, "curve", R"({"curve":"sleepy"})"),
         make_trigger(kSvcHeart, "rate", R"({"name":"sleepy"})")},
        std::nullopt});
    modes.push_back(ModeRow{
        kModeQuiet,
        {make_configure(kSvcMotion, "scale", R"({"scale":0.3})"),
         make_trigger(kSvcBreath, "curve", R"({"curve":"calm"})"),
         make_trigger(kSvcHeart, "rate", R"({"name":"calm"})")},
        std::nullopt});
    modes.push_back(ModeRow{
        kModeScared,
        {make_configure(kSvcMotion, "scale", R"({"scale":1.2})"),
         make_trigger(kSvcBreath, "curve", R"({"curve":"excited"})"),
         make_trigger(kSvcHeart, "rate", R"({"name":"scared"})")},
        ModeExit{3000, kModeAwake}});
    modes.push_back(ModeRow{
        kModeComfort,
        {make_configure(kSvcMotion, "scale", R"({"scale":1.1})"),
         make_trigger(kSvcBreath, "curve", R"({"curve":"calm"})"),
         make_trigger(kSvcHeart, "rate", R"({"name":"calm"})")},
        ModeExit{3000, kModeAwake}});
    return modes;
}

std::vector<BehaviorRow> make_default_behavior_table() {
    constexpr uint32_t kMaskSleepQuiet = (1u << kModeSleep) | (1u << kModeQuiet);
    constexpr uint32_t kMaskAwake = 1u << kModeAwake;
    constexpr uint32_t kMaskScared = 1u << kModeScared;
    constexpr uint32_t kMaskComfort = 1u << kModeComfort;
    std::vector<BehaviorRow> table;
    table.push_back(make_behavior(
        Trigger{kTrigTouch, 1, kTouchDown, kMaskSleepQuiet},
        {make_enter(kModeScared),
         make_trigger(kSvcMotion, "play", R"({"name":"scared"})"),
         make_say(kSayScared)}));
    table.push_back(make_behavior(
        Trigger{kTrigTouch, 2, kTouchDown, kMaskSleepQuiet},
        {make_enter(kModeScared),
         make_trigger(kSvcMotion, "play", R"({"name":"shiver"})"),
         make_say(kSayScared)}));
    table.push_back(make_behavior(
        Trigger{kTrigTouch, 0, kTouchDown, kMaskAwake},
        {make_enter(kModeComfort),
         make_trigger(kSvcMotion, "play", R"({"name":"pat"})"),
         make_say(kSayHappy)}));
    table.push_back(make_behavior(Trigger{kTrigTouch, 0, kTouchDown, kMaskScared}, {}));
    table.push_back(make_behavior(Trigger{kTrigTouch, 0, kTouchDown, kMaskComfort}, {}));
    table.push_back(make_behavior(
        Trigger{kTrigModeTimer, kModeScared, 0, kMaskScared}, {make_enter(kModeAwake)}));
    table.push_back(make_behavior(
        Trigger{kTrigModeTimer, kModeComfort, 0, kMaskComfort}, {make_enter(kModeAwake)}));
    return table;
}

const BehaviorRow* lookup_behavior(const std::vector<BehaviorRow>& table, const Trigger& query,
                                   uint32_t mode_bit) {
    const BehaviorRow* best = nullptr;
    int best_score = -1;
    for (const auto& row : table) {
        const Trigger& when = row.when;
        if (when.source != query.source) continue;
        if (when.mode_mask != 0 && (when.mode_mask & mode_bit) == 0) continue;
        if (when.match != 0 && when.match != query.match) continue;
        if (when.kind != 0 && when.kind != query.kind) continue;
        const int score = (when.match != 0 ? 2 : 0) + (when.kind != 0 ? 1 : 0);
        if (score > best_score) {
            best = &row;
            best_score = score;
        }
    }
    return best;
}

const BehaviorRow* lookup_behavior(const Bionic& b, const Trigger& query) {
    const uint32_t mode_bit = query.mode_mask != 0 ? query.mode_mask : (1u << b.mode);
    return lookup_behavior(b.table, query, mode_bit);
}

Event to_event(const BionicSay& say, PipeId pipe, uint64_t now_ns) {
    Event ev{};
    ev.type = kTypeBionicSay;
    ev.source = 0;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = say;
    ev.def = &kTypeBionicSay;
    return ev;
}

Event to_event(const BionicMode& mode, PipeId pipe, uint64_t now_ns) {
    Event ev{};
    ev.type = kTypeBionicMode;
    ev.source = 0;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = mode;
    ev.def = &kTypeBionicMode;
    return ev;
}

Event to_event(const BionicModeTimer& timer, PipeId pipe, uint64_t now_ns) {
    Event ev{};
    ev.type = kTypeBionicModeTimer;
    ev.source = 0;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = timer;
    ev.def = &kTypeBionicModeTimer;
    return ev;
}

void on_touch(Bionic& b, const TouchPoint& point) {
    std::lock_guard lk(b.mu);
    if (!b.live.load(std::memory_order_acquire)) return;
    const Trigger query{kTrigTouch, point.part, point.kind, 1u << b.mode};
    const BehaviorRow* row = lookup_behavior(b, query);
    if (row == nullptr) {
        ++b.dropped_events;
        return;
    }
    execute(b, row->then);
}

void on_svc_state(Bionic& b, const SvcStateInfo& info) {
    std::lock_guard lk(b.mu);
    if (!b.live.load(std::memory_order_acquire)) return;
    if (info.svc >= 32) return;
    const uint32_t bit = 1u << info.svc;
    if (info.state == kSvcDegraded) b.degraded_mask |= bit;
    else if (info.state == kSvcUp) b.degraded_mask &= ~bit;
}

void on_svc_done(Bionic& b, const SvcResult&) {
    std::lock_guard lk(b.mu);
    ++b.done_events;
}

void on_dlg_state(Bionic& b, const DlgStateInfo& info) {
    std::lock_guard lk(b.mu);
    if (!b.live.load(std::memory_order_acquire)) return;
    const Trigger query{kTrigDlgState, info.state, 0, 1u << b.mode};
    const BehaviorRow* row = lookup_behavior(b, query);
    if (row == nullptr) {
        ++b.dropped_events;
        return;
    }
    execute(b, row->then);
}

void on_dlg_cue(Bionic& b, const DlgCue& cue) {
    std::lock_guard lk(b.mu);
    if (!b.live.load(std::memory_order_acquire)) return;
    const Trigger query{kTrigDlgCue, cue.kind, 0, 1u << b.mode};
    const BehaviorRow* row = lookup_behavior(b, query);
    if (row == nullptr) {
        ++b.dropped_events;
        return;
    }
    execute(b, row->then);
}

void on_mode_timer(Bionic& b, const BionicModeTimer& timer) {
    std::lock_guard lk(b.mu);
    if (!b.live.load(std::memory_order_acquire)) return;
    if (timer.mode != b.timer_mode || timer.mode != b.mode) {
        ++b.dropped_events;
        return;
    }
    const uint8_t expired_mode = timer.mode;
    b.mode_timer = 0;
    b.timer_mode = 0;
    const Trigger query{kTrigModeTimer, expired_mode, 0, 1u << b.mode};
    const BehaviorRow* row = lookup_behavior(b, query);
    if (row != nullptr) {
        execute(b, row->then);
        return;
    }
    const ModeRow* current = find_mode_row(b, expired_mode);
    if (current == nullptr || !current->exit.has_value()) {
        ++b.dropped_events;
        return;
    }
    enter_mode_locked(b, current->exit->next_mode);
}

void execute_action(Bionic& b, const Action& action) {
    std::lock_guard lk(b.mu);
    if (!b.live.load(std::memory_order_acquire)) return;
    switch (action.kind) {
        case kActEnterMode:
            enter_mode_locked(b, action.mode);
            return;
        case kActBioConfigure:
        case kActBioTrigger: {
            const SvcId svc = action.bio.svc;
            if (svc < 32 && (b.degraded_mask & (1u << svc)) != 0) {
                ++b.skipped_actions;
                return;
            }
            SvcReq req = action.bio;
            req.seq = 0;
            if (action.kind == kActBioConfigure) (void)bio::configure(b.svc, req);
            else (void)bio::trigger(b.svc, req);
            return;
        }
        case kActSay:
            request_say_locked(b, action.reason, {});
            return;
        default:
            ++b.dropped_events;
            return;
    }
}

void execute(Bionic& b, const std::vector<Action>& actions) {
    std::lock_guard lk(b.mu);
    if (!b.live.load(std::memory_order_acquire)) return;
    for (const auto& action : actions) execute_action(b, action);
}

void enter_mode(Bionic& b, uint8_t mode) {
    std::lock_guard lk(b.mu);
    enter_mode_locked(b, mode);
}

void request_say(Bionic& b, uint8_t reason, std::string text) {
    std::lock_guard lk(b.mu);
    request_say_locked(b, reason, std::move(text));
}

void on_event(Bionic& b, const Event& ev) {
    if (!b.live.load(std::memory_order_acquire)) return;
    const bool handled = with(ev, {
        {kTypeTouch, [&](const Event& e) {
             TouchPoint point{};
             if (take_payload(e, point)) on_touch(b, point);
             else { std::lock_guard lk(b.mu); ++b.dropped_events; }
         }},
        {kTypeSvcState, [&](const Event& e) {
             SvcStateInfo info{};
             if (take_payload(e, info)) on_svc_state(b, info);
             else { std::lock_guard lk(b.mu); ++b.dropped_events; }
         }},
        {kTypeSvcDone, [&](const Event& e) {
             SvcResult result{};
             if (take_payload(e, result)) on_svc_done(b, result);
             else { std::lock_guard lk(b.mu); ++b.dropped_events; }
         }},
        {kTypeSvcError, [&](const Event&) {}},
        {kTypeTempReport, [&](const Event&) {}},
        {kTypeBionicModeTimer, [&](const Event& e) {
             BionicModeTimer timer{};
             if (take_payload(e, timer)) on_mode_timer(b, timer);
             else { std::lock_guard lk(b.mu); ++b.dropped_events; }
         }},
        {kTypeIpcNotify, [&](const Event& e) {
             if (const auto* view = std::any_cast<IpcMessageView>(&e.payload)) {
                 std::lock_guard lk(b.mu);
                 dispatch_notify_json(b, view->body);
             } else {
                 std::lock_guard lk(b.mu);
                 ++b.dropped_events;
             }
         }},
        {kTypeDlgState, [&](const Event& e) {
             DlgStateInfo info{};
             if (take_payload(e, info)) on_dlg_state(b, info);
             else { std::lock_guard lk(b.mu); ++b.dropped_events; }
         }},
        {kTypeDlgCue, [&](const Event& e) {
             DlgCue cue{};
             if (take_payload(e, cue)) on_dlg_cue(b, cue);
             else { std::lock_guard lk(b.mu); ++b.dropped_events; }
         }},
    });
    if (!handled) {
        std::lock_guard lk(b.mu);
        ++b.dropped_events;
    }
}

namespace {
void enter_mode_locked(Bionic& b, uint8_t mode) {
    if (!b.live.load(std::memory_order_acquire)) return;
    if (b.mode_timer != 0) {
        (void)tmr::cancel(b.tmr, b.mode_timer);
        b.mode_timer = 0;
    }
    b.timer_mode = 0;
    const ModeRow* row = find_mode_row(b, mode);
    if (row == nullptr) {
        ++b.dropped_events;
        return;
    }
    execute(b, row->enter);
    b.mode = mode;
    const uint64_t now = clock_ns();
    const Event mode_ev = to_event(BionicMode{mode, now}, b.inbox, now);
    send_notify_locked(b, mode_ev);
    if (row->exit.has_value()) {
        const uint64_t delay_ns = uint64_t(row->exit->ttl_ms) * 1'000'000ULL;
        const Event timer_ev = to_event(BionicModeTimer{mode, now}, b.inbox, now);
        const TimerHandle handle = tmr::after(b.tmr, delay_ns, timer_ev);
        if (handle != 0) {
            b.mode_timer = handle;
            b.timer_mode = mode;
        } else {
            ++b.dropped_events;
        }
    }
}
}

Bionic::Bionic(Bio& bio_service, Dispatcher& dispatcher, Timer& timer_service, Ipc& ipc_endpoint)
    : d(dispatcher), ipc(ipc_endpoint), tmr(timer_service), svc(bio_service),
      table(make_default_behavior_table()), modes(make_default_mode_table()) {}

Bionic::~Bionic() { stop(*this); }

void BionicDeleter::operator()(Bionic* b) const { delete b; }

BionicPtr create(Bio& svc, Dispatcher& d, Timer& t, Ipc& ipc, PipeId inbox_arg) {
    (void)inbox_arg;
    std::unique_ptr<Bionic> holder(new Bionic(svc, d, t, ipc));
    Bionic* raw = holder.get();
    raw->inbox = disp::open_pipe(d, [raw](const Event& ev) { on_event(*raw, ev); });
    return BionicPtr(holder.release());
}

void stop(Bionic& b) {
    PipeId inbox_id = kNoPipe;
    {
        std::lock_guard lk(b.mu);
        if (b.live.exchange(false, std::memory_order_acq_rel)) {
            if (b.mode_timer != 0) {
                (void)tmr::cancel(b.tmr, b.mode_timer);
                b.mode_timer = 0;
            }
            b.timer_mode = 0;
        }
        if (b.inbox != kNoPipe) {
            inbox_id = b.inbox;
            b.inbox = kNoPipe;
        }
    }
    if (inbox_id != kNoPipe) disp::close_pipe(b.d, inbox_id);
}

PipeId inbox(Bionic& b) { return b.inbox; }

void bind_hub(Bionic& b, PeerId hub) {
    std::lock_guard lk(b.mu);
    b.hub = hub;
}

uint64_t dropped_event_count(const Bionic& b) { return b.dropped_events; }
uint64_t done_event_count(const Bionic& b) { return b.done_events; }
uint64_t skipped_action_count(const Bionic& b) { return b.skipped_actions; }
uint64_t sent_notify_count(const Bionic& b) { return b.sent_notifies; }
uint64_t dropped_notify_count(const Bionic& b) { return b.dropped_notifies; }
uint8_t  current_mode(const Bionic& b) { return b.mode; }
uint32_t degraded_mask(const Bionic& b) { return b.degraded_mask; }

}
