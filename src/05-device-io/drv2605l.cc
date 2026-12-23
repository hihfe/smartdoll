#include <array>
#include <cerrno>
#include <cmath>
#include <memory>
#include <utility>

#include "motor_internal.h"

namespace motor {

namespace {

constexpr uint8_t kRegMode = 0x01;
constexpr uint8_t kRegRtp = 0x02;
constexpr uint8_t kRegLibrary = 0x03;
constexpr uint8_t kRegWaveSeq1 = 0x04;
constexpr uint8_t kRegWaveSeq2 = 0x05;
constexpr uint8_t kRegWaveSeq3 = 0x06;
constexpr uint8_t kRegWaveSeq4 = 0x07;
constexpr uint8_t kRegWaveSeq5 = 0x08;
constexpr uint8_t kRegWaveSeq6 = 0x09;
constexpr uint8_t kRegWaveSeq7 = 0x0A;
constexpr uint8_t kRegWaveSeq8 = 0x0B;
constexpr uint8_t kRegGo = 0x0C;
constexpr uint8_t kRegFeedback = 0x1A;
constexpr uint8_t kRegControl3 = 0x1D;

constexpr uint8_t kModeInternal = 0x00;
constexpr uint8_t kModeRealtime = 0x05;
constexpr uint8_t kLibraryErm = 0x01;
constexpr uint8_t kFeedbackErm = 0x36;
constexpr uint8_t kControl3UnsignedRtp = 0xA8;

// DRV2605L ERM Library A 波形号：每类效果含 100%/60%/30% 三档。
constexpr uint8_t kWaveDoubleClickStrong = 10;
constexpr uint8_t kWaveDoubleClickMedium = 11;
constexpr uint8_t kWaveDoubleClickWeak = 12;
constexpr uint8_t kWaveTripleClickStrong = 13;
constexpr uint8_t kWaveTripleClickMedium = 14;
constexpr uint8_t kWaveTripleClickWeak = 15;
constexpr uint8_t kWaveStrongClickStrong = 1;
constexpr uint8_t kWaveStrongClickMedium = 2;
constexpr uint8_t kWaveStrongClickWeak = 3;

struct RegWrite {
    uint8_t reg;
    uint8_t value;
};

constexpr std::array<RegWrite, 13> kInitWrites{{
    {kRegMode, kModeInternal},
    {kRegRtp, 0},
    {kRegLibrary, kLibraryErm},
    {kRegFeedback, kFeedbackErm},
    {kRegControl3, kControl3UnsignedRtp},
    {kRegWaveSeq1, 0},
    {kRegWaveSeq2, 0},
    {kRegWaveSeq3, 0},
    {kRegWaveSeq4, 0},
    {kRegWaveSeq5, 0},
    {kRegWaveSeq6, 0},
    {kRegWaveSeq7, 0},
    {kRegWaveSeq8, 0},
}};

constexpr std::array<Drv2605lEffectRow, 3> kEffectRows{{
    {kEffectDoubleClick, kWaveDoubleClickStrong, kWaveDoubleClickMedium, kWaveDoubleClickWeak},
    {kEffectTripleClick, kWaveTripleClickStrong, kWaveTripleClickMedium, kWaveTripleClickWeak},
    {kEffectStrongClick, kWaveStrongClickStrong, kWaveStrongClickMedium, kWaveStrongClickWeak},
}};

constexpr double kStrongThreshold = 0.8;
constexpr double kMediumThreshold = 0.5;
constexpr double kRtpMax = 127.0;

int write_register(I2cBus& bus, uint32_t addr, uint8_t reg, uint8_t value) {
    return bus.write_reg(addr, reg, value);
}

int write_register_rows(I2cBus& bus, uint32_t addr, const RegWrite* rows, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        const int rc = write_register(bus, addr, rows[i].reg, rows[i].value);
        if (rc < 0) return rc;
    }
    return 0;
}

int init_driver(I2cBus& bus, uint32_t addr) {
    return write_register_rows(bus, addr, kInitWrites.data(), kInitWrites.size());
}

class Drv2605lShell final : public DeviceShell {
public:
    Drv2605lShell(DeviceSpec spec, I2cBusPtr bus) : spec_(std::move(spec)), bus_(std::move(bus)) {}

    int sample(uint32_t, double&) override { return -ENOTSUP; }

    int command(uint32_t action, double amplitude) override {
        if (!bus_) return -ENODEV;
        if (action == kEffectRealtime) return play_realtime(amplitude);
        const Drv2605lEffectRow* row = lookup_effect(action);
        if (row == nullptr) return -EINVAL;
        return play_waveform(*row, amplitude);
    }

    int poll_event(uint32_t&) override { return 0; }

private:
    int play_realtime(double amplitude) {
        if (!realtime_mode_) {
            const int rc = write_register(*bus_, spec_.addr, kRegMode, kModeRealtime);
            if (rc < 0) return rc;
            realtime_mode_ = true;
        }
        return write_register(*bus_, spec_.addr, kRegRtp, rtp_value(amplitude));
    }

    int play_waveform(const Drv2605lEffectRow& row, double amplitude) {
        if (realtime_mode_) {
            const int rc = write_register(*bus_, spec_.addr, kRegMode, kModeInternal);
            if (rc < 0) return rc;
            realtime_mode_ = false;
        }
        const RegWrite rows[] = {
            {kRegWaveSeq1, pick_waveform(row, amplitude)},
            {kRegWaveSeq2, 0},
            {kRegGo, 1},
        };
        return write_register_rows(*bus_, spec_.addr, rows, std::size(rows));
    }

    DeviceSpec spec_;
    I2cBusPtr  bus_;
    bool       realtime_mode_ = false;
};

}

const Drv2605lEffectRow* lookup_effect(uint32_t action) {
    for (const auto& row : kEffectRows)
        if (row.action == action) return &row;
    return nullptr;
}

uint8_t pick_waveform(const Drv2605lEffectRow& row, double amp) {
    if (!std::isfinite(amp) || amp <= 0.0) return 0;
    if (amp >= kStrongThreshold) return row.strong;
    if (amp >= kMediumThreshold) return row.medium;
    return row.weak;
}

uint8_t rtp_value(double amp) {
    if (!std::isfinite(amp) || amp <= 0.0) return 0;
    if (amp >= 1.0) return uint8_t(kRtpMax);
    return uint8_t(std::lround(amp * kRtpMax));
}

bool is_drv2605l_spec(const DeviceSpec& spec) {
    return spec.kind == kTransaction && spec.bus == kI2c &&
           spec.addr == kDrv2605lAddr && !spec.path.empty();
}

DeviceFactory make_drv2605l_factory(I2cBusFactory bus_factory) {
    return [bus_factory = std::move(bus_factory)](const DeviceSpec& spec) -> DeviceShellPtr {
        if (!bus_factory || !is_drv2605l_spec(spec)) return nullptr;
        I2cBusPtr bus = bus_factory(spec);
        if (!bus) return nullptr;
        if (init_driver(*bus, spec.addr) < 0) return nullptr;
        return std::make_shared<Drv2605lShell>(spec, std::move(bus));
    };
}

DeviceFactory drv2605l_factory() {
#ifdef DOLL_WITH_PERIPHERY
    return make_drv2605l_factory(make_periphery_i2c_bus);
#else
    return make_drv2605l_factory(make_linux_i2c_bus);
#endif
}

}
