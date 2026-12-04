#pragma once

// ===== dev.h：05 设备 IO 共享契约（纯头文件：没有实现、没有进程、不占模块号） =====
// 两个设备进程与业务共同可见：设备分类常量、流式/事务侧结构与 05 号段事件行。
// 落地面：流式侧（stio）+ 事务侧（txio）；事件型设备先走 txio::watch 轮询，watch_edge 待二期。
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
inline constexpr EventDef kTypeSensorSample{450, kDev, Qos::kDropCount}; // 传感器读数：高频读数丢弃并计数
inline constexpr EventDef kTypeActuatorDone{451, kDev, Qos::kBlock};     // 动作完成回执（负载 = ActuatorResult）
inline constexpr EventDef kTypeDeviceEvent {452, kDev, Qos::kBlock};     // 事件型设备事件（发生驱动，区别于读数）
inline constexpr EventDef kTypeTxTimer     {453, kDev, Qos::kBlock};     // 内部：05 事务看门狗/订阅到点，只回 05 inbox

using DeviceId = uint32_t;   // attach 分配，兼任 SourceId（域看 source）；0 = 无效
using IoId     = uint64_t;   // 事务/订阅申请单号：read/command/watch 返回，cancel 用；0 = 无效

constexpr uint8_t kStream      = 1;   // 设备类别（DevicePolicy 行的 kind）
constexpr uint8_t kTransaction = 2;
constexpr uint8_t kEvent       = 3;

// DevicePolicy 行（文档形即代码形）：类别 → 机制 + IO 形；attach 重载按 IO 形分开
inline constexpr DevicePolicy kDeviceStream{kStream, DevMech::kStreamThread, DevIo::kStreamSpec};
inline constexpr DevicePolicy kDeviceTransaction{kTransaction, DevMech::kDeferRun, DevIo::kDeviceSpec};
inline constexpr DevicePolicy kDeviceEventWatch{kEvent, DevMech::kWatch, DevIo::kDeviceSpec};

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

// ===== 事务侧契约（txio） =====

constexpr uint8_t kI2c  = 1;        // DeviceSpec.bus
constexpr uint8_t kSpi  = 2;
constexpr uint8_t kGpio = 3;

struct DeviceSpec {           // 事务型/事件型设备挂接参数（libperiphery 打开参数的抽象）
    uint8_t     kind;         // kTransaction / kEvent：决定 watch 产物（450 / 452）
    uint8_t     bus;          // kI2c / kSpi / kGpio
    std::string path;         // /dev/i2c-1、/dev/spidev0.0、/dev/gpiochip0
    uint32_t    addr;         // I2C 从地址 / GPIO 线号
    uint32_t    watchdog_ns;  // 卡死看门狗阈值；0 = 用 kOpTxIo 行内默认（500ms）
};

struct SensorSample {         // kTypeSensorSample 负载
    DeviceId dev;
    uint32_t channel;         // 同器件多通道
    double   value;           // 归一化读数：物理量换算归业务
    uint64_t t_ns;            // 采样时刻
};

struct ActuatorCommand {      // 动作指令（业务 → 事务侧门面）
    DeviceId dev;
    uint32_t action;          // 动作编号：语义由业务与设备文档定，05 不解释
    double   arg;             // 参数（角度/占空比/目标值）
    uint64_t deadline_ns;     // 期望完成时刻，0 = 尽快
};

struct ActuatorResult {       // kTypeActuatorDone 负载
    DeviceId dev;
    uint32_t action;
    int32_t  status;          // 0 = 成功；负 = 失败原因（传输层错误码）
};

struct DeviceEventInfo {      // kTypeDeviceEvent 负载："发生"不是"读数"——无需请求，自己来
    DeviceId dev;
    uint32_t code;            // 弱类型：边沿/键值/触摸点，语义由设备文档定，05 不解释
    uint64_t t_ns;            // 事件时刻（内核时间戳，源头打点）
};

struct DeviceDeadInfo {       // kTypeDeviceDead 负载（两侧共用）
    DeviceId dev;
    int32_t  why;             // 死因：看门狗超时 / 不可恢复错误码
    uint64_t stall_ns;        // 卡死时长（看门狗路径有效）
};
