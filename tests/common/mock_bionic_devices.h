#pragma once

// tests/common：07 仿生五服务的具体设备假壳（一期 mock，不依赖硬件）。
// 型号按 doc/bom.md：MPR121 触摸（0x5B，事件型）、DRV2605L 振动（0x5A，事务型），
// 体温/加热/呼吸/动作按事务型占位地址；每个壳独立，测试可分别驱动/观察。
#include <memory>

#include "bio.h"
#include "fake_device.h"
#include "txio.h"

namespace doll::test {

struct MockBionicDevices {
    std::shared_ptr<FakeDeviceShell> touch  = std::make_shared<FakeDeviceShell>();
    std::shared_ptr<FakeDeviceShell> breath = std::make_shared<FakeDeviceShell>();
    std::shared_ptr<FakeDeviceShell> temp   = std::make_shared<FakeDeviceShell>();
    std::shared_ptr<FakeDeviceShell> heater = std::make_shared<FakeDeviceShell>();
    std::shared_ptr<FakeDeviceShell> motion = std::make_shared<FakeDeviceShell>();
    std::shared_ptr<FakeDeviceShell> heart  = std::make_shared<FakeDeviceShell>();

    static DeviceSpec touch_spec() {
        return DeviceSpec{kEvent, kI2c, "/dev/i2c-1", 0x5B, 0};
    }
    static DeviceSpec device_spec(uint32_t addr) {
        return DeviceSpec{kTransaction, kI2c, "/dev/i2c-1", addr, 0};
    }

    DeviceId attach(const std::shared_ptr<FakeDeviceShell>& shell, const DeviceSpec& spec,
                    TxnIo& io, PipeId events) {
        return txio::attach(io, spec, events, fake_factory(shell));
    }

    // 挂六台设备并回填服务绑定；events 收 05 的 403（设备死）。
    BioDevices attach_all(TxnIo& io, PipeId events) {
        BioDevices devices{};
        devices.touch  = attach(touch, touch_spec(), io, events);
        devices.breath = attach(breath, device_spec(0x50), io, events);
        devices.temp   = attach(temp, device_spec(0x48), io, events);
        devices.heater = attach(heater, device_spec(0x49), io, events);
        devices.motion = attach(motion, device_spec(0x51), io, events);
        devices.heart  = attach(heart, device_spec(0x5A), io, events);
        return devices;
    }
};

}  // namespace doll::test
