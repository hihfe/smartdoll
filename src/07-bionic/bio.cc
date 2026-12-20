#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <nlohmann/json.hpp>

#include "bio.h"
#include "bio_internal.h"
#include "log.h"
#include "with.h"

namespace bio {

std::optional<TouchPoint> normalize_touch(const DeviceEventInfo& info, const TouchState& state) {
    const uint32_t pad = info.code >> kTouchPadShift;
    auto it = state.part_map.find(pad);
    if (it == state.part_map.end()) return std::nullopt;
    const uint8_t kind = (info.code & kTouchKindBit) != 0 ? kTouchDown : kTouchUp;
    return TouchPoint{it->second, info.code, kind, info.t_ns};
}

bool debounce(const TouchState& state, const TouchPoint& point, uint64_t now_ns) {
    if (point.kind == kTouchUp) return true;
    if (now_ns < state.last_ns + state.debounce_ns) return false;
    if (point.part == state.last_part && now_ns < state.last_ns + state.merge_ns) return false;
    return true;
}

double breath_curve(const BreathCurve& curve, double scale, uint64_t anchor_ns, uint64_t now_ns) {
    if (curve.period_ns == 0) return 0.0;
    const uint64_t elapsed = now_ns > anchor_ns ? now_ns - anchor_ns : 0;
    const double phase = double(elapsed % curve.period_ns) / double(curve.period_ns);
    const double wave = curve.shape == kShapeTriangle
                            ? 1.0 - std::fabs(2.0 * phase - 1.0)
                            : 0.5 * (1.0 - std::cos(2.0 * std::numbers::pi * phase));
    return curve.amp * scale * wave;
}

double temp_convert(double raw) { return raw * kTempLsbC; }

bool hysteresis(double now_c, double target_c, double window_c, bool heating) {
    if (heating) return now_c <= target_c + window_c;
    return now_c < target_c - window_c;
}

uint64_t heart_period_ns(uint32_t bpm) {
    if (bpm == 0) return 0;
    return 60'000'000'000ull / bpm;
}

double heart_envelope(uint64_t elapsed_ns, uint64_t period_ns, double amp, double scale) {
    constexpr double kFirstCenter = 0.15;
    constexpr double kSecondCenter = 0.35;
    constexpr double kPulseWidth = 0.10;
    constexpr double kSecondPeakWeight = 0.65;
    if (period_ns == 0) return 0.0;
    const double phase = double(elapsed_ns % period_ns) / double(period_ns);
    const auto pulse = [](double phase_value, double center, double width) {
        const double distance = std::fabs(phase_value - center);
        if (distance >= width) return 0.0;
        return 0.5 * (1.0 + std::cos(std::numbers::pi * distance / width));
    };
    const double wave = pulse(phase, kFirstCenter, kPulseWidth) +
                        kSecondPeakWeight * pulse(phase, kSecondCenter, kPulseWidth);
    return amp * scale * wave;
}

uint64_t heart_tick_period_ns(const HeartRateRow& rate) {
    const uint64_t beat = heart_period_ns(rate.bpm);
    if (beat == 0) return 0;
    if (rate.effect == kHeartSoftwareEffect) return std::min(beat, kHeartRenderTickNs);
    return beat;
}

namespace {

using json = nlohmann::json;

bool json_number(const json& object, const char* key, double& value) {
    auto it = object.find(key);
    if (it == object.end() || !it->is_number()) return false;
    value = it->get<double>();
    return true;
}

bool json_string(const json& object, const char* key, std::string& text) {
    auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return false;
    text = it->get<std::string>();
    return true;
}

bool parse_object(const SvcReq& req, json& args) {
    args = json::parse(req.args, nullptr, false);
    return !args.is_discarded() && args.is_object();
}

bool read_scale(const SvcReq& req, double& scale) {
    json args;
    double value = 0;
    if (!parse_object(req, args) || !json_number(args, "scale", value) || value <= 0) return false;
    scale = value;
    return true;
}

bool read_filter_windows(const SvcReq& req, TouchState& windows) {
    json args;
    if (!parse_object(req, args)) return false;
    double debounce_ms = 0;
    double merge_ms = 0;
    const bool has_debounce = json_number(args, "debounce_ms", debounce_ms);
    const bool has_merge = json_number(args, "merge_ms", merge_ms);
    if ((!has_debounce && !has_merge) || debounce_ms < 0 || merge_ms < 0) return false;
    if (has_debounce) windows.debounce_ns = uint64_t(debounce_ms * 1'000'000);
    if (has_merge) windows.merge_ns = uint64_t(merge_ms * 1'000'000);
    return true;
}

}

std::expected<const Move*, int32_t> lookup_move(const std::map<std::string, Move>& moves,
                                                const SvcReq& req) {
    json args = json::parse(req.args, nullptr, false);
    std::string name;
    if (args.is_discarded() || !args.is_object() || !json_string(args, "name", name))
        return std::unexpected(int32_t(SvcErr::kBadArgs));
    auto it = moves.find(name);
    if (it == moves.end()) return std::unexpected(int32_t(SvcErr::kNoSuchAsset));
    return &it->second;
}

std::optional<HeartRateRow> lookup_rate(const std::map<std::string, HeartRateRow>& rates,
                                        const SvcReq& req) {
    json args = json::parse(req.args, nullptr, false);
    std::string name;
    if (args.is_discarded() || !args.is_object() || !json_string(args, "name", name))
        return std::nullopt;
    auto it = rates.find(name);
    if (it == rates.end()) return std::nullopt;
    return it->second;
}

class Bio {
public:
    Bio(Dispatcher& dispatcher, Timer& timer_service, Ipc& ipc_endpoint, TxnIo* device_host);
    ~Bio();

    bool stopped() const { return !live.load(std::memory_order_acquire); }
    void shutdown();
    void on_event(const Event&);

    PipeId      inbox = kNoPipe;
    Dispatcher& d;
    Timer&      timer;
    Ipc&        ipc;
    TxnIo* host = nullptr;
    BioDevices  devices;
    SvcTable    services;
    TouchState  touch;
    BreathState breath;
    TempState   temp;
    MotionState motion;
    HeartState  heart;
    std::map<std::string, BreathCurve>  curves;
    std::map<std::string, Move>         moves;
    std::map<std::string, HeartRateRow> rates;
    std::atomic<bool> live{true};
    std::atomic<uint64_t> dropped_events{0};
    mutable std::mutex mu;
};

}

void BioDeleter::operator()(Bio* p) const { delete p; }

namespace bio {

namespace {

template <class T>
Event make_event(const EventDef& def, PipeId pipe, T payload, uint64_t now_ns,
                 SourceId source = 0) {
    Event ev{};
    ev.type = def;
    ev.source = source;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = std::move(payload);
    ev.def = &def;
    return ev;
}

Event make_tick(const EventDef& def, PipeId pipe, uint64_t now_ns) {
    return make_event(def, pipe, 0, now_ns);
}

void emit(Bio& body, Event ev) {
    if (ev.pipe == kNoPipe) {
        body.dropped_events.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    disp::post(body.d, std::move(ev));
}

SvcEntry* find_service(Bio& body, SvcId id) {
    auto it = body.services.entries.find(id);
    return it == body.services.entries.end() ? nullptr : &it->second;
}

SvcEntry& ensure_service(Bio& body, SvcId id) {
    auto& entry = body.services.entries[id];
    entry.id = id;
    return entry;
}

void emit_state(Bio& body, const SvcEntry& entry, uint8_t state, int32_t why) {
    const uint64_t now = clock_ns();
    emit(body, make_event(kTypeSvcState, entry.events,
                          SvcStateInfo{entry.id, state, why, now}, now));
}

void emit_done(Bio& body, SvcId svc, uint64_t seq, int32_t status) {
    SvcEntry* entry = find_service(body, svc);
    if (entry == nullptr) return;
    const uint64_t now = clock_ns();
    emit(body, make_event(kTypeSvcDone, entry->events, SvcResult{svc, seq, status, now}, now));
}

void emit_error(Bio& body, SvcId svc, int32_t err, std::string what) {
    SvcEntry* entry = find_service(body, svc);
    if (entry == nullptr) return;
    const uint64_t now = clock_ns();
    emit(body, make_event(kTypeSvcError, entry->events,
                          SvcErrorInfo{svc, err, std::move(what), now}, now));
}

IoId send_command(Bio& body, DeviceId dev, uint32_t action, double arg) {
    if (body.host == nullptr || dev == 0) return 0;
    return txio::command(*body.host, ActuatorCommand{dev, action, arg, 0}, body.inbox);
}

void send_heater(Bio& body) {
    (void)send_command(body, body.devices.heater, heater_action(body.temp.heating), 0.0);
}

bool restart_breath(Bio& body, SvcEntry& entry) {
    if (entry.tick != 0) {
        (void)tmr::cancel(body.timer, entry.tick);
        entry.tick = 0;
    }
    auto curve = body.curves.find(body.breath.curve);
    if (curve == body.curves.end() || curve->second.period_ns == 0) return false;
    const uint64_t now = clock_ns();
    body.breath.anchor_ns = now;
    const TimerSpec spec{TimerSpec::kEvery, 0, kBreathTickNs, kSvcBreath};
    entry.tick = tmr::arm(body.timer, spec, make_tick(kTypeBreathTick, body.inbox, now));
    return entry.tick != 0;
}

void on_breath_tick(Bio& body) {
    SvcEntry* entry = find_service(body, kSvcBreath);
    if (entry == nullptr || entry->state != kSvcUp) return;
    auto curve = body.curves.find(body.breath.curve);
    if (curve == body.curves.end()) return;
    const double value = breath_curve(curve->second, body.breath.scale, body.breath.anchor_ns,
                                      clock_ns());
    (void)send_command(body, body.devices.breath, kActionBreathSet, value);
}

bool restart_heart(Bio& body, SvcEntry& entry) {
    if (entry.tick != 0) {
        (void)tmr::cancel(body.timer, entry.tick);
        entry.tick = 0;
    }
    auto rate = body.rates.find(body.heart.rate_name);
    if (rate == body.rates.end()) return false;
    const uint64_t period = heart_tick_period_ns(rate->second);
    if (period == 0) return false;
    const uint64_t now = clock_ns();
    body.heart.anchor_ns = now;
    const TimerSpec spec{TimerSpec::kEvery, 0, period, kSvcHeart};
    entry.tick = tmr::arm(body.timer, spec, make_tick(kTypeHeartTick, body.inbox, now));
    return entry.tick != 0;
}

double heart_command_value(const HeartRateRow& rate, const HeartState& heart, uint64_t now_ns) {
    if (rate.effect != kHeartSoftwareEffect) return rate.amp * heart.scale;
    const uint64_t elapsed = now_ns > heart.anchor_ns ? now_ns - heart.anchor_ns : 0;
    return heart_envelope(elapsed, heart_period_ns(rate.bpm), rate.amp, heart.scale);
}

void on_heart_tick(Bio& body) {
    SvcEntry* entry = find_service(body, kSvcHeart);
    if (entry == nullptr || entry->state != kSvcUp || body.heart.paused) return;
    auto rate = body.rates.find(body.heart.rate_name);
    if (rate == body.rates.end()) return;
    const double value = heart_command_value(rate->second, body.heart, clock_ns());
    (void)send_command(body, body.devices.heart, rate->second.effect, value);
}

void run_step(Bio& body, size_t step);

void settle_motion(Bio& body, int32_t status) {
    if (body.motion.inflight_seq == 0) return;
    const uint64_t seq = body.motion.inflight_seq;
    body.motion.inflight_seq = 0;
    body.motion.move_name.clear();
    body.motion.step = 0;
    body.motion.step_io = 0;
    emit_done(body, kSvcMotion, seq, status);
}

void settle_pending(Bio& body, int32_t status) {
    if (body.motion.pending_seq == 0) return;
    const uint64_t seq = body.motion.pending_seq;
    body.motion.pending_seq = 0;
    body.motion.pending_name.clear();
    emit_done(body, kSvcMotion, seq, status);
}

void abort_motion(Bio& body, int32_t status) {
    if (body.motion.step_io != 0 && body.host != nullptr)
        (void)txio::cancel(*body.host, body.motion.step_io);
    if (body.motion.handoff_io != 0 && body.host != nullptr)
        (void)txio::cancel(*body.host, body.motion.handoff_io);
    body.motion.handoff_io = 0;
    settle_motion(body, status);
    settle_pending(body, status);
}

std::map<std::string, BreathCurve> make_breath_curves() {
    return {
        {"calm", {"calm", 4'000'000'000ull, 0.5, kShapeSine}},
        {"sleepy", {"sleepy", 6'000'000'000ull, 0.35, kShapeSine}},
        {"excited", {"excited", 1'250'000'000ull, 0.8, kShapeSine}},
    };
}

std::map<std::string, Move> make_move_library() {
    return {
        {"wink_ear", {"wink_ear",
                      {{ActuatorCommand{0, 1, 0.6, 0}, 0}, {ActuatorCommand{0, 2, 0.0, 0}, 0}}}},
        {"pat", {"pat", {{ActuatorCommand{0, 3, 0.4, 0}, 0}}}},
        {"scared", {"scared",
                    {{ActuatorCommand{0, 4, 0.8, 0}, 0}, {ActuatorCommand{0, 5, 0.2, 0}, 0}}}},
        {"shiver", {"shiver", {{ActuatorCommand{0, 6, 0.5, 0}, 0}}}},
    };
}

std::map<std::string, HeartRateRow> make_rate_rows() {
    return {
        {"calm", {"calm", 60, 0.6, 1}},
        {"sleepy", {"sleepy", 45, 0.4, 1}},
        {"excited", {"excited", 110, 0.9, 2}},
        {"scared", {"scared", 130, 1.0, 3}},
        {"lubdub", {"lubdub", 60, 0.6, kHeartSoftwareEffect}},
    };
}

void load_touch_part_map(Bio& body) {
    for (uint32_t pad = 0; pad < 4; ++pad) body.touch.part_map[pad] = pad + 1;
}

void start_move(Bio& body, std::string name, uint64_t seq) {
    body.motion.move_name = std::move(name);
    body.motion.step = 0;
    body.motion.inflight_seq = seq;
    body.motion.handoff_io = 0;
    run_step(body, 0);
}

void run_step(Bio& body, size_t step) {
    if (body.motion.inflight_seq == 0) return;
    auto move = body.moves.find(body.motion.move_name);
    if (move == body.moves.end() || step >= move->second.steps.size()) {
        settle_motion(body, int32_t(SvcErr::kOk));
        return;
    }
    const ActuatorCommand& row = move->second.steps[step].cmd;
    const double arg = row.arg * body.motion.scale;
    body.motion.step = step;
    body.motion.step_io = send_command(body, body.devices.motion, row.action, arg);
    if (body.motion.step_io == 0) settle_motion(body, int32_t(SvcErr::kDead));
}

void on_temp_sample(Bio& body, const SensorSample& sample) {
    SvcEntry* entry = find_service(body, kSvcTemp);
    if (entry == nullptr || entry->state != kSvcUp) return;
    const double celsius = temp_convert(sample.value);
    const bool heating = hysteresis(celsius, body.temp.target_c, body.temp.window_c, body.temp.heating);
    if (heating != body.temp.heating) {
        body.temp.heating = heating;
        send_heater(body);
    }
    const uint64_t now = clock_ns();
    emit(body, make_event(kTypeTempReport, entry->events,
                          TempReport{kSvcTemp, celsius, body.temp.target_c, body.temp.heating,
                                     now},
                          now));
}

void on_touch_event(Bio& body, const DeviceEventInfo& info) {
    SvcEntry* entry = find_service(body, kSvcTouch);
    if (entry == nullptr || entry->state != kSvcUp) return;
    auto point = normalize_touch(info, body.touch);
    if (!point) {
        body.dropped_events.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const uint64_t now = info.t_ns != 0 ? info.t_ns : clock_ns();
    if (!debounce(body.touch, *point, now)) return;
    body.touch.last_ns = now;
    body.touch.last_part = point->part;
    emit(body, make_event(kTypeTouch, entry->events, *point, now));
}

struct SvcRow {
    SvcId id;
    bool (*start)(Bio&, SvcEntry&);
    void (*stop)(Bio&, SvcEntry&);
    void (*degrade)(Bio&, SvcEntry&);
    bool (*owns)(const BioDevices&, DeviceId);
};

bool owns_touch(const BioDevices& devices, DeviceId dev) {
    return devices.touch != 0 && devices.touch == dev;
}
bool owns_breath(const BioDevices& devices, DeviceId dev) {
    return devices.breath != 0 && devices.breath == dev;
}
bool owns_temp(const BioDevices& devices, DeviceId dev) {
    return (devices.temp != 0 && devices.temp == dev) || (devices.heater != 0 && devices.heater == dev);
}
bool owns_motion(const BioDevices& devices, DeviceId dev) {
    return devices.motion != 0 && devices.motion == dev;
}
bool owns_heart(const BioDevices& devices, DeviceId dev) {
    return devices.heart != 0 && devices.heart == dev;
}

bool start_touch(Bio& body, SvcEntry& entry) {
    if (body.host == nullptr || body.devices.touch == 0) return false;
    body.touch.last_ns = 0;
    body.touch.last_part = 0;
    entry.sub = txio::watch(*body.host, body.devices.touch, 0, kTouchPollNs, body.inbox);
    return entry.sub != 0;
}
void stop_touch(Bio& body, SvcEntry& entry) {
    if (entry.sub != 0 && body.host != nullptr) (void)txio::cancel(*body.host, entry.sub);
    entry.sub = 0;
}

bool start_breath(Bio& body, SvcEntry& entry) {
    if (body.host == nullptr || body.devices.breath == 0) return false;
    return restart_breath(body, entry);
}
void stop_breath(Bio& body, SvcEntry& entry) {
    if (entry.tick != 0) (void)tmr::cancel(body.timer, entry.tick);
    entry.tick = 0;
}

bool start_temp(Bio& body, SvcEntry& entry) {
    if (body.host == nullptr || body.devices.temp == 0) return false;
    body.temp.heating = false;
    entry.sub = txio::watch(*body.host, body.devices.temp, 0, kTempPollNs, body.inbox);
    return entry.sub != 0;
}
void stop_temp(Bio& body, SvcEntry& entry) {
    if (entry.sub != 0 && body.host != nullptr) (void)txio::cancel(*body.host, entry.sub);
    entry.sub = 0;
}

bool start_motion(Bio& body, SvcEntry&) { return body.host != nullptr && body.devices.motion != 0; }
void stop_motion(Bio& body, SvcEntry&) {
    abort_motion(body, int32_t(SvcErr::kCancelled));
}
void degrade_motion(Bio& body, SvcEntry&) {
    abort_motion(body, int32_t(SvcErr::kDead));
}

bool start_heart(Bio& body, SvcEntry& entry) {
    if (body.host == nullptr || body.devices.heart == 0) return false;
    body.heart.paused = false;
    return restart_heart(body, entry);
}
void stop_heart(Bio& body, SvcEntry& entry) {
    if (entry.tick != 0) (void)tmr::cancel(body.timer, entry.tick);
    entry.tick = 0;
}

const std::array<SvcRow, 5>& service_rows() {
    static const std::array<SvcRow, 5> rows{{
        {kSvcTouch, start_touch, stop_touch, nullptr, owns_touch},
        {kSvcBreath, start_breath, stop_breath, nullptr, owns_breath},
        {kSvcTemp, start_temp, stop_temp, nullptr, owns_temp},
        {kSvcMotion, start_motion, stop_motion, degrade_motion, owns_motion},
        {kSvcHeart, start_heart, stop_heart, nullptr, owns_heart},
    }};
    return rows;
}

const SvcRow* find_row(SvcId id) {
    for (const auto& row : service_rows())
        if (row.id == id) return &row;
    return nullptr;
}

using VerbFn = void (*)(Bio&, const SvcReq&);

struct VerbRow {
    SvcId id;
    const char* verb;
    bool trigger;
    VerbFn fn;
};

void verb_touch_filter(Bio& body, const SvcReq& req) {
    if (!read_filter_windows(req, body.touch)) {
        emit_done(body, req.svc, req.seq, int32_t(SvcErr::kBadArgs));
        return;
    }
    emit_done(body, req.svc, req.seq, int32_t(SvcErr::kOk));
}

void verb_breath_scale(Bio& body, const SvcReq& req) {
    double scale = 0;
    if (!read_scale(req, scale)) {
        emit_done(body, req.svc, req.seq, int32_t(SvcErr::kBadArgs));
        return;
    }
    body.breath.scale = scale;
    emit_done(body, req.svc, req.seq, int32_t(SvcErr::kOk));
}

void verb_breath_curve(Bio& body, const SvcReq& req) {
    json args;
    std::string name;
    if (!parse_object(req, args) || !json_string(args, "curve", name)) {
        emit_done(body, req.svc, req.seq, int32_t(SvcErr::kBadArgs));
        return;
    }
    if (!body.curves.contains(name)) {
        emit_done(body, req.svc, req.seq, int32_t(SvcErr::kNoSuchAsset));
        return;
    }

    body.breath.curve = name;
    body.breath.anchor_ns = clock_ns();
    emit_done(body, req.svc, req.seq, int32_t(SvcErr::kOk));
}

void verb_breath_pause(Bio& body, const SvcReq& req) {
    (void)tmr::pause_group(body.timer, kSvcBreath);
    emit_done(body, req.svc, req.seq, int32_t(SvcErr::kOk));
}

void verb_breath_resume(Bio& body, const SvcReq& req) {
    (void)tmr::resume_group(body.timer, kSvcBreath);
    emit_done(body, req.svc, req.seq, int32_t(SvcErr::kOk));
}

void verb_temp_target(Bio& body, const SvcReq& req) {
    json args;
    double celsius = 0;
    double window = 0;
    if (!parse_object(req, args) || !json_number(args, "celsius", celsius)) {
        emit_done(body, req.svc, req.seq, int32_t(SvcErr::kBadArgs));
        return;
    }
    const bool has_window = json_number(args, "window", window);
    if (has_window && window < 0) {
        emit_done(body, req.svc, req.seq, int32_t(SvcErr::kBadArgs));
        return;
    }
    body.temp.target_c = celsius;
    if (has_window) body.temp.window_c = window;
    emit_done(body, req.svc, req.seq, int32_t(SvcErr::kOk));
}

void verb_temp_heat(Bio& body, const SvcReq& req, bool heating_on) {
    body.temp.heating = heating_on;
    send_heater(body);
    emit_done(body, req.svc, req.seq, int32_t(SvcErr::kOk));
}

void verb_temp_heat_on(Bio& body, const SvcReq& req) { verb_temp_heat(body, req, true); }
void verb_temp_heat_off(Bio& body, const SvcReq& req) { verb_temp_heat(body, req, false); }

void verb_motion_scale(Bio& body, const SvcReq& req) {
    double scale = 0;
    if (!read_scale(req, scale)) {
        emit_done(body, req.svc, req.seq, int32_t(SvcErr::kBadArgs));
        return;
    }
    body.motion.scale = scale;
    emit_done(body, req.svc, req.seq, int32_t(SvcErr::kOk));
}

void verb_motion_play(Bio& body, const SvcReq& req) {
    auto move = lookup_move(body.moves, req);
    if (!move) {
        emit_done(body, req.svc, req.seq, move.error());
        return;
    }
    if (body.motion.inflight_seq != 0) {

        body.motion.handoff_io = body.motion.step_io;
        settle_motion(body, int32_t(SvcErr::kCancelled));
        body.motion.pending_name = (*move)->name;
        body.motion.pending_seq = req.seq;
        return;
    }
    if (body.motion.pending_seq != 0) {

        emit_done(body, req.svc, req.seq, int32_t(SvcErr::kBusy));
        return;
    }
    start_move(body, (*move)->name, req.seq);
}

void verb_motion_halt(Bio& body, const SvcReq& req) {
    abort_motion(body, int32_t(SvcErr::kCancelled));
    emit_done(body, req.svc, req.seq, int32_t(SvcErr::kOk));
}

void verb_heart_scale(Bio& body, const SvcReq& req) {
    double scale = 0;
    if (!read_scale(req, scale)) {
        emit_done(body, req.svc, req.seq, int32_t(SvcErr::kBadArgs));
        return;
    }
    body.heart.scale = scale;
    emit_done(body, req.svc, req.seq, int32_t(SvcErr::kOk));
}

void verb_heart_rate(Bio& body, const SvcReq& req) {
    auto rate = lookup_rate(body.rates, req);
    if (!rate) {
        emit_done(body, req.svc, req.seq, int32_t(SvcErr::kNoSuchAsset));
        return;
    }
    body.heart.rate_name = rate->name;
    SvcEntry* entry = find_service(body, req.svc);
    if (entry != nullptr && entry->state == kSvcUp && !body.heart.paused &&
        !restart_heart(body, *entry)) {
        emit_done(body, req.svc, req.seq, int32_t(SvcErr::kDead));
        return;
    }
    emit_done(body, req.svc, req.seq, int32_t(SvcErr::kOk));
}

void verb_heart_pause(Bio& body, const SvcReq& req) {
    body.heart.paused = true;
    (void)tmr::pause_group(body.timer, kSvcHeart);
    emit_done(body, req.svc, req.seq, int32_t(SvcErr::kOk));
}

void verb_heart_resume(Bio& body, const SvcReq& req) {
    body.heart.paused = false;
    SvcEntry* entry = find_service(body, req.svc);
    if (entry != nullptr && entry->state == kSvcUp && !restart_heart(body, *entry)) {
        emit_done(body, req.svc, req.seq, int32_t(SvcErr::kDead));
        return;
    }
    emit_done(body, req.svc, req.seq, int32_t(SvcErr::kOk));
}

const std::array<VerbRow, 15>& verb_rows() {
    static const std::array<VerbRow, 15> rows{{
        {kSvcTouch, "filter", false, verb_touch_filter},
        {kSvcBreath, "scale", false, verb_breath_scale},
        {kSvcBreath, "curve", true, verb_breath_curve},
        {kSvcBreath, "pause", true, verb_breath_pause},
        {kSvcBreath, "resume", true, verb_breath_resume},
        {kSvcTemp, "target", false, verb_temp_target},
        {kSvcTemp, "heat_on", true, verb_temp_heat_on},
        {kSvcTemp, "heat_off", true, verb_temp_heat_off},
        {kSvcMotion, "scale", false, verb_motion_scale},
        {kSvcMotion, "play", true, verb_motion_play},
        {kSvcMotion, "halt", true, verb_motion_halt},
        {kSvcHeart, "scale", false, verb_heart_scale},
        {kSvcHeart, "rate", true, verb_heart_rate},
        {kSvcHeart, "pause", true, verb_heart_pause},
        {kSvcHeart, "resume", true, verb_heart_resume},
    }};
    return rows;
}

const VerbRow* find_verb(SvcId svc, std::string_view verb, bool trigger) {
    for (const auto& row : verb_rows())
        if (row.id == svc && row.verb == verb && row.trigger == trigger) return &row;
    return nullptr;
}

bool run_service_cmd(Bio& body, const SvcReq& req, bool is_trigger) {
    if (body.stopped()) return false;
    SvcEntry* entry = find_service(body, req.svc);
    if (entry == nullptr) return false;
    if (entry->state != kSvcUp) {
        emit_done(body, req.svc, req.seq, int32_t(SvcErr::kDead));
        return false;
    }
    SvcReq cmd = req;
    if (cmd.seq == 0) cmd.seq = ++entry->next_seq;
    const VerbRow* row = find_verb(req.svc, req.verb, is_trigger);
    if (row == nullptr) {
        emit_done(body, req.svc, cmd.seq, int32_t(SvcErr::kNoSuchVerb));
        return false;
    }
    row->fn(body, cmd);
    return true;
}

void on_device_dead(Bio& body, const DeviceDeadInfo& info) {
    for (const auto& row : service_rows()) {
        SvcEntry* entry = find_service(body, row.id);
        if (entry == nullptr || entry->state != kSvcUp) continue;
        if (!row.owns(body.devices, info.dev)) continue;
        if (row.degrade != nullptr) row.degrade(body, *entry);
        else row.stop(body, *entry);
        entry->state = kSvcDegraded;
        emit_state(body, *entry, kSvcDegraded, int32_t(SvcErr::kDead));
    }
}

void on_actuator_done(Bio& body, const ActuatorResult& result) {
    if (body.devices.motion == 0 || result.dev != body.devices.motion) return;
    if (body.motion.inflight_seq == 0) {
        if (body.motion.pending_seq == 0) return;

        const std::string next_name = std::move(body.motion.pending_name);
        const uint64_t next_seq = body.motion.pending_seq;
        body.motion.pending_seq = 0;
        body.motion.pending_name.clear();
        start_move(body, next_name, next_seq);
        return;
    }
    if (result.status < 0) {

        doll::log::markf("bio", "motion_command_failed", "status=%d", result.status);
        settle_motion(body, int32_t(SvcErr::kDead));
        return;
    }
    run_step(body, body.motion.step + 1);
}

void on_rpc(Bio&, const Event&) {   }

}

Bio::Bio(Dispatcher& dispatcher, Timer& timer_service, Ipc& ipc_endpoint, TxnIo* device_host)
    : d(dispatcher), timer(timer_service), ipc(ipc_endpoint), host(device_host) {
    inbox = disp::open_pipe(d, [this](const Event& ev) { on_event(ev); });
    curves = make_breath_curves();
    moves = make_move_library();
    rates = make_rate_rows();
    load_touch_part_map(*this);
}

Bio::~Bio() {
    shutdown();
    if (inbox != kNoPipe) {
        disp::close_pipe(d, inbox);
        inbox = kNoPipe;
    }
}

void Bio::on_event(const Event& ev) {
    std::lock_guard lk(mu);
    if (stopped()) return;
    const bool handled = with(ev, {
        {kTypeDeviceEvent, [&](const Event& e) {
             on_touch_event(*this, std::any_cast<DeviceEventInfo>(e.payload));
         }},
        {kTypeSensorSample, [&](const Event& e) {
             const auto& sample = std::any_cast<const SensorSample&>(e.payload);
             if (devices.temp != 0 && sample.dev == devices.temp) on_temp_sample(*this, sample);
         }},
        {kTypeActuatorDone, [&](const Event& e) {
             on_actuator_done(*this, std::any_cast<ActuatorResult>(e.payload));
         }},
        {kTypeDeviceDead, [&](const Event& e) {
             on_device_dead(*this, std::any_cast<DeviceDeadInfo>(e.payload));
         }},
        {kTypeBreathTick, [&](const Event&) { on_breath_tick(*this); }},
        {kTypeHeartTick, [&](const Event&) { on_heart_tick(*this); }},
        {kTypeIpcRequest, [&](const Event& e) { on_rpc(*this, e); }},
    });
    if (!handled) dropped_events.fetch_add(1, std::memory_order_relaxed);
}

void Bio::shutdown() {
    if (!live.exchange(false, std::memory_order_acq_rel)) return;
    std::lock_guard lk(mu);
    for (auto& [id, entry] : services.entries) {
        (void)id;
        if (entry.state == kSvcDown) continue;
        const SvcRow* row = find_row(entry.id);
        if (row != nullptr) row->stop(*this, entry);
        entry.state = kSvcDown;
    }
}

BioPtr create(Dispatcher& d, Timer& t, Ipc& ip) {
    return BioPtr(new Bio(d, t, ip, nullptr));
}

BioPtr create(Dispatcher& d, Timer& t, Ipc& ip, TxnIo& host) {
    return BioPtr(new Bio(d, t, ip, &host));
}

void bind(Bio& body, const BioDevices& devices) {
    std::lock_guard lk(body.mu);
    if (body.stopped()) return;
    body.devices = devices;
}

void serve(Bio&) {   }

void stop(Bio& body) { body.shutdown(); }

bool start(Bio& body, SvcId svc, PipeId events) {
    std::lock_guard lk(body.mu);
    if (body.stopped()) return false;
    const SvcRow* row = find_row(svc);
    if (row == nullptr) return false;
    SvcEntry& entry = ensure_service(body, svc);
    entry.events = events;
    if (entry.state == kSvcUp) return true;
    if (!row->start(body, entry)) {
        emit_error(body, svc, int32_t(SvcErr::kDead), "device unavailable");
        return false;
    }
    entry.state = kSvcUp;
    emit_state(body, entry, kSvcUp, int32_t(SvcErr::kOk));
    return true;
}

bool stop(Bio& body, SvcId svc) {
    std::lock_guard lk(body.mu);
    if (body.stopped()) return false;
    SvcEntry* entry = find_service(body, svc);
    const SvcRow* row = find_row(svc);
    if (entry == nullptr || row == nullptr || entry->state == kSvcDown) return false;
    row->stop(body, *entry);
    entry->state = kSvcDown;
    emit_state(body, *entry, kSvcDown, int32_t(SvcErr::kOk));
    entry->events = kNoPipe;
    return true;
}

bool configure(Bio& body, const SvcReq& req) {
    std::lock_guard lk(body.mu);
    return run_service_cmd(body, req, false);
}

bool trigger(Bio& body, const SvcReq& req) {
    std::lock_guard lk(body.mu);
    return run_service_cmd(body, req, true);
}

PipeId inbox(Bio& body) { return body.inbox; }

uint64_t dropped_event_count(Bio& body) {
    return body.dropped_events.load(std::memory_order_relaxed);
}

}
