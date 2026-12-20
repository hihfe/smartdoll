#pragma once

#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "bio.h"

namespace bio {

constexpr uint32_t kTouchKindBit  = 0x1;
constexpr uint32_t kTouchPadShift = 1;

constexpr uint32_t touch_code(uint32_t pad, bool down) {
    return (pad << kTouchPadShift) | (down ? kTouchKindBit : 0);
}

constexpr uint32_t kActionBreathSet = 1;
constexpr uint32_t kActionHeatOff   = 1;
constexpr uint32_t kActionHeatOn    = 2;

constexpr uint32_t heater_action(bool heating) {
    return heating ? kActionHeatOn : kActionHeatOff;
}

constexpr uint64_t kTouchPollNs   = 20'000'000;
constexpr uint64_t kTempPollNs    = 1'000'000'000;
constexpr uint64_t kBreathTickNs  = 100'000'000;
constexpr double   kTempLsbC      = 0.0625;

struct TouchState {
    uint64_t debounce_ns = 20'000'000;
    uint64_t merge_ns    = 30'000'000;
    uint64_t last_ns = 0;
    uint32_t last_part = 0;
    std::map<uint32_t, uint32_t> part_map;
};

struct BreathState {
    std::string curve = "calm";
    double   scale = 1.0;
    uint64_t anchor_ns = 0;
    TimerHandle tick = 0;
};

struct TempState {
    double target_c = 37.0;
    double window_c = 0.5;
    bool   heating = false;
    IoId   sub = 0;
};

struct MotionState {
    uint64_t inflight_seq = 0;
    std::string move_name;
    size_t   step = 0;
    double   scale = 1.0;
    IoId     step_io = 0;
    IoId     handoff_io = 0;
    std::string pending_name;
    uint64_t pending_seq = 0;
};

struct HeartState {
    std::string rate_name = "calm";
    double   scale = 1.0;
    bool     paused = false;
    uint64_t anchor_ns = 0;
    TimerHandle beat = 0;
};

struct SvcEntry {
    SvcId    id = 0;
    uint8_t  state = kSvcDown;
    PipeId   events = 0;
    uint64_t next_seq = 0;
    IoId     sub = 0;
    TimerHandle tick = 0;
};
struct SvcTable {
    std::map<SvcId, SvcEntry> entries;
};

struct BreathCurve {
    std::string name;
    uint64_t    period_ns;
    double      amp;
    uint8_t     shape;
};

constexpr uint8_t kShapeSine     = 0;
constexpr uint8_t kShapeTriangle = 1;

struct MoveStep {
    ActuatorCommand cmd;
    uint64_t        hold_ns;
};
struct Move {
    std::string name;
    std::vector<MoveStep> steps;
};

struct HeartRateRow {
    std::string name;
    uint32_t    bpm;
    double      amp;
    uint32_t    effect;
};

constexpr uint32_t kHeartSoftwareEffect = 4;
constexpr uint64_t kHeartRenderTickNs   = 20'000'000;

std::optional<TouchPoint> normalize_touch(const DeviceEventInfo&, const TouchState&);
bool   debounce(const TouchState&, const TouchPoint&, uint64_t now_ns);
double breath_curve(const BreathCurve&, double scale, uint64_t anchor_ns, uint64_t now_ns);
double temp_convert(double raw);
bool   hysteresis(double now_c, double target_c, double window_c, bool heating);
std::expected<const Move*, int32_t> lookup_move(const std::map<std::string, Move>&, const SvcReq&);
uint64_t heart_period_ns(uint32_t bpm);
double heart_envelope(uint64_t elapsed_ns, uint64_t period_ns, double amp, double scale);
uint64_t heart_tick_period_ns(const HeartRateRow&);
std::optional<HeartRateRow> lookup_rate(const std::map<std::string, HeartRateRow>&, const SvcReq&);

PipeId   inbox(Bio&);
uint64_t dropped_event_count(Bio&);

}
