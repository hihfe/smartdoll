#pragma once

#include <cstdint>
#include <functional>
#include <memory>

#include "motor.h"

namespace motor {

struct Drv2605lEffectRow {
    uint32_t action;
    uint8_t  strong;
    uint8_t  medium;
    uint8_t  weak;
};

const Drv2605lEffectRow* lookup_effect(uint32_t action);
uint8_t pick_waveform(const Drv2605lEffectRow& row, double amp);
uint8_t rtp_value(double amp);
bool    is_drv2605l_spec(const DeviceSpec& spec);

class I2cBus {
public:
    virtual ~I2cBus() = default;
    virtual int write_reg(uint32_t addr, uint8_t reg, uint8_t value) = 0;
};
using I2cBusPtr     = std::shared_ptr<I2cBus>;
using I2cBusFactory = std::function<I2cBusPtr(const DeviceSpec&)>;

DeviceFactory make_drv2605l_factory(I2cBusFactory bus_factory);
I2cBusPtr     make_periphery_i2c_bus(const DeviceSpec& spec);
I2cBusPtr     make_linux_i2c_bus(const DeviceSpec& spec);

}
