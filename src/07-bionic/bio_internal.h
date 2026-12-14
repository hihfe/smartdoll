#pragma once

// ===== bio_internal.h：07 仿生设备服务内脏头 =====
// 纯函数 + 服务状态结构 + 白盒观测口：tests 白盒可见；应用层只 include bio.h
//（封装靠文件边界）。类型与函数不跨模块直调。
#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "bio.h"

namespace bio {

// 触摸码约定（mock/设备文档层）：低位 = 按下/抬起，其余位 = 电极号。
// 05 只透传 DeviceEventInfo.code，语义归 07；真机换 MPR121 桩时按同一约定翻码。
constexpr uint32_t kTouchKindBit  = 0x1;   // 1 = 按下（kTouchDown）、0 = 抬起（kTouchUp）
constexpr uint32_t kTouchPadShift = 1;

constexpr uint32_t touch_code(uint32_t pad, bool down) {
    return (pad << kTouchPadShift) | (down ? kTouchKindBit : 0);
}

// 动作编号（服务数据）：每类器件各自解释，05 不解释 action/arg。
constexpr uint32_t kActionBreathSet = 1;   // 呼吸执行器：arg = 曲线求值（0..1）
constexpr uint32_t kActionHeatOff   = 1;   // 加热片：关
constexpr uint32_t kActionHeatOn    = 2;   // 加热片：开

constexpr uint32_t heater_action(bool heating) {
    return heating ? kActionHeatOn : kActionHeatOff;
}

constexpr uint64_t kTouchPollNs   = 20'000'000;    // 触摸事件型 watch 周期（BOM：10–20ms）
constexpr uint64_t kTempPollNs    = 1'000'000'000; // 体温周期订阅（秒级）
constexpr uint64_t kBreathTickNs  = 100'000'000;   // 呼吸渲染拍：曲线相位按墙钟采样，拍 ≠ 曲线周期
constexpr double   kTempLsbC      = 0.0625;        // 体温原始读数 → 摄氏（1/16°C，一行系数）

struct TouchState {          // 触摸服务状态
    uint64_t debounce_ns = 20'000'000;   // 去抖窗口（filter 动词下发）
    uint64_t merge_ns    = 30'000'000;   // 合并窗口：同部位窗口内重复按下并成一次上报
    uint64_t last_ns = 0;                // 上一触摸点时刻（去抖判据）
    uint32_t last_part = 0;              // 上一触摸点部位（合并判据）
    std::map<uint32_t, uint32_t> part_map;   // 电极号 → 部位（服务数据）
};

struct BreathState {         // 呼吸服务状态
    std::string curve = "calm";  // 当前曲线名（呼吸曲线表行名）
    double   scale = 1.0;        // 幅度缩放（scale 动词下发）
    uint64_t anchor_ns = 0;      // 曲线相位锚点：clock_ns 对周期取模求相位（自愈，不按拍数累计）
    TimerHandle tick = 0;        // 04 呼吸节拍句柄（组号 = kSvcBreath）
};

struct TempState {           // 体温服务状态
    double target_c = 37.0;  // 目标温度（target 动词下发）
    double window_c = 0.5;   // 迟滞窗（target 动词下发）
    bool   heating = false;  // 加热片在飞状态
    IoId   sub = 0;          // 05 周期订阅单号（txio::watch 体温计）
};

struct MotionState {         // 动作服务状态
    uint64_t inflight_seq = 0;   // 在飞 trigger 序号（一单在飞），0 = 无
    std::string move_name;       // 当前动作名（动作库行名）
    size_t   step = 0;           // 步序游标
    double   scale = 1.0;        // 速度/力度缩放（scale 动词下发）
    IoId     step_io = 0;        // 当前步的在飞单号（撤单用）
    IoId     handoff_io = 0;     // 覆盖接力：旧步在飞单号（等回执让位，halt 可撤）
    std::string pending_name;    // 覆盖语义：在飞回执后接续的新动作（空 = 无）
    uint64_t pending_seq = 0;    // 接续 trigger 序号（对账用）
};

struct HeartState {          // 心跳服务状态
    std::string rate_name = "calm";   // 当前节律名（心跳节律表行名）
    double   scale = 1.0;             // 幅度缩放（scale 动词下发）
    bool     paused = false;          // 逻辑暂停态：rate 暂停中只改行；resume 重锚
    TimerHandle beat = 0;             // 04 自跑节拍句柄（组号 = kSvcHeart）
};

struct SvcEntry {            // 服务档案：SvcId → SvcEntry
    SvcId    id = 0;
    uint8_t  state = kSvcDown;
    PipeId   events = 0;     // 事件收件管道（start 时声明）
    uint64_t next_seq = 0;   // trigger 序号发号（单调不复用）
    IoId     sub = 0;        // 05 订阅单号（触摸/体温）
    TimerHandle tick = 0;    // 04 节拍句柄（呼吸/心跳）
};
struct SvcTable {            // SvcId → SvcEntry；一把锁护增删查（Bio::mu）
    std::map<SvcId, SvcEntry> entries;
};

struct BreathCurve {         // 呼吸曲线表行（服务数据）：名字 → 波形参数
    std::string name;        // "calm" / "sleepy" / "excited"
    uint64_t    period_ns;   // 周期
    double      amp;         // 幅度（0..1）
    uint8_t     shape;       // 波形：kShapeSine / kShapeTriangle
};

constexpr uint8_t kShapeSine     = 0;
constexpr uint8_t kShapeTriangle = 1;

struct MoveStep {            // 动作库步序行
    ActuatorCommand cmd;     // 一步一单（05 契约结构，dev 由服务装配时绑定）
    uint64_t        hold_ns; // 步间保持（一期 0：回执即下一步）
};
struct Move {                // 动作库行：名字 → 步序
    std::string name;        // "wink_ear" / "pat"
    std::vector<MoveStep> steps;
};

struct HeartRateRow {        // 心跳节律表行（服务数据）：名字 → 节律
    std::string name;        // "calm" / "sleepy" / "excited" / "scared"
    uint32_t    bpm;         // 每分钟拍数
    double      amp;         // 幅度（0..1）
    uint32_t    effect;      // 驱动波形库行号；0 = 默认（裸马达单脉冲）
};

// ===== 纯函数：查询/变换，无副作用，可直接单测 =====

std::optional<TouchPoint> normalize_touch(const DeviceEventInfo&, const TouchState&);
bool   debounce(const TouchState&, const TouchPoint&, uint64_t now_ns);
double breath_curve(const BreathCurve&, double scale, uint64_t anchor_ns, uint64_t now_ns);
double temp_convert(double raw);
bool   hysteresis(double now_c, double target_c, double window_c, bool heating);
std::expected<const Move*, int32_t> lookup_move(const std::map<std::string, Move>&, const SvcReq&);
uint64_t heart_period_ns(uint32_t bpm);
std::optional<HeartRateRow> lookup_rate(const std::map<std::string, HeartRateRow>&, const SvcReq&);

// ===== 白盒观测口（测试用；正常路径走门面） =====
PipeId   inbox(Bio&);
uint64_t dropped_event_count(Bio&);

}  // namespace bio
