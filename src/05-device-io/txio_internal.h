#pragma once

// ===== txio_internal.h：05 事务侧内脏头 =====
// 纯函数 + 白盒观测口：tests 白盒可见；应用层只 include txio.h（封装靠文件边界）。
#include <cstddef>
#include <cstdint>

#include "dev_events.h"
#include "txio.h"

namespace txio {

struct TxTimerPayload {       // kTypeTxTimer 负载（内部）：到点对应的单据/订阅号
    IoId id;
};

// ===== 纯函数：错误分类与超时计算，可直接单测 =====

// 不可恢复错误：置死设备 + 403；其余作为事务失败回填/丢弃计数
bool is_fatal_periph_error(int rc);

// 事务单超时：DeviceSpec.watchdog_ns 优先，其次 kOpTxIo 行内默认；
// deadline_ns 非 0 时取剩余时间与看门狗较小者（至少 1ms，避免立即超时）。
uint64_t command_timeout_ns(const DeviceSpec&, const ActuatorCommand&, uint64_t now_ns);

// ===== 纯函数：450/451/452/403 事件构造（worker 回流用） =====
Event make_sensor_sample(DeviceId, uint32_t channel, double value, uint64_t now_ns, PipeId);
Event make_actuator_done(DeviceId, uint32_t action, int32_t status, uint64_t now_ns, PipeId);
Event make_device_event(DeviceId, uint32_t code, uint64_t now_ns, PipeId);

// ===== 白盒观测口（测试用；正常路径走门面） =====
struct TxnInfo {
    size_t   devices;       // 已 attach 设备数
    size_t   tickets;       // 在飞/订阅单据数
    uint64_t late_drops;    // 迟到完成/取消后完成丢弃累计
    uint64_t dropped_ops;   // 设备忙或瞬时读失败丢弃累计
    uint64_t dropped_ticks; // watch 拍因设备忙/已死丢弃累计
};
TxnInfo txn_info(TxnIo&);

#if defined(DOLL_WITH_PERIPHERY)
// 可选真壳：由 CMake 找到 c-periphery 时编译（periphery_shell.cc）
DeviceShellPtr make_periphery_shell(const DeviceSpec&);
#endif

}  // namespace txio
