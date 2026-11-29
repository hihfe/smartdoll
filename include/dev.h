#pragma once

// ===== dev.h：05 设备 IO 共享契约（纯头文件：没有实现、没有进程、不占模块号） =====
// 两个设备进程与业务共同可见：设备分类常量、流式侧结构与 05 号段事件行。
// 落地面（本阶段）：流式侧契约（stio）；事务侧结构与 450/451/452 行随 txio 落地。
// 事件行 = 策略行（policy.h 声明即注册）；05 号段 400–499：400–409 两侧公共、
// 410–449 流式侧、450–499 事务侧。详见 doc/modules/05-device-io.md。

#include <cstdint>
#include <string>

#include "media.h"   // AudioFormat：05 设备侧与 06 语音前端共用
#include "policy.h"  // EventDef 行形

// ===== 05 号段事件行（403 两侧共用；产生点随错误拦截切面落地） =====
inline constexpr EventDef kTypeDeviceDead  {403, kDev, Qos::kBlock};    // 设备死亡：不可恢复错误/看门狗超时
inline constexpr EventDef kTypeAudioPlayed {411, kDev, Qos::kDropCount}; // 一块播完（统计/观测，可丢）
inline constexpr EventDef kTypeStreamXrun  {412, kDev, Qos::kDropCount}; // 欠载/溢出（健康，可丢）
// 事务侧行（450 kTypeSensorSample / 451 kTypeActuatorDone / 452 kTypeDeviceEvent）随 txio 落地。

using DeviceId = uint32_t;   // attach 分配，兼任 SourceId（域看 source）；0 = 无效

constexpr uint8_t kStream      = 1;   // 设备类别（DevicePolicy 行的 kind）
constexpr uint8_t kTransaction = 2;
constexpr uint8_t kEvent       = 3;

constexpr uint8_t kCapture  = 1;      // StreamSpec.dir
constexpr uint8_t kPlayback = 2;

struct StreamSpec {           // 流式设备挂接参数（ALSA PCM 打开参数的抽象）
    uint8_t     dir;          // kCapture / kPlayback
    std::string pcm;          // ALSA PCM 名（"default"、"hw:0,0"）
    AudioFormat fmt;          // 一拍粒度 period_frames 见 media.h（时延预算粒度）
};

struct StreamBlockAck {       // kTypeAudioPlayed 负载：一块播完（观测/统计，流控靠环空位）
    DeviceId dev;
    uint64_t seq;             // 块序号：与数据面 DataBlockView.seq 对账
    uint64_t t_ns;            // 播完时刻（CLOCK_MONOTONIC）
};

struct StreamHealth {         // kTypeStreamXrun 负载
    DeviceId dev;
    uint64_t xruns;           // 累计欠载/溢出次数
    uint64_t t_ns;            // 上报时刻（CLOCK_MONOTONIC）
};
