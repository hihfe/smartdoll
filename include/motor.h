#pragma once

#include <cstdint>
#include <string>
#include <utility>

#include "dev.h"
#include "txio.h"

// 05 电机驱动契约：DRV2605L（I2C 0x5A）触觉驱动壳，供 txio 事务宿主挂接。
// 07 心跳服务只发 ActuatorCommand{dev, action = effect, arg = amp×scale}，05 事件契约不变。
namespace motor {

inline constexpr uint32_t kDrv2605lAddr = 0x5A;

// 逻辑效果号：与 07 心跳节律表 effect 对齐；4 = 软件包络实时模式。
constexpr uint32_t kEffectDoubleClick = 1;
constexpr uint32_t kEffectTripleClick = 2;
constexpr uint32_t kEffectStrongClick = 3;
constexpr uint32_t kEffectRealtime    = 4;

inline DeviceSpec drv2605l_spec(std::string i2c_path, uint32_t watchdog_ns = 0) {
    return DeviceSpec{kTransaction, kI2c, std::move(i2c_path), kDrv2605lAddr, watchdog_ns};
}

// 构造 DRV2605L 设备壳工厂：打开并初始化失败返回 nullptr（attach 返回 0，不静默回退 mock）。
DeviceFactory drv2605l_factory();

}
