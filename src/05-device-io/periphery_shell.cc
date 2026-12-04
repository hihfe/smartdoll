// ===== periphery_shell.cc：DeviceShell 的 libperiphery 可选真壳 =====
// 仅当 CMake 找到 c-periphery 头/库时编译（DOLL_WITH_PERIPHERY）。
// 这是协议中立的基线适配：I2C/SPI 以「1 字节寄存器 + 2 字节大端值」读写，
// GPIO 暂不支持（返回空壳）；具体设备协议应由设备文档/专用壳覆写。
#if defined(DOLL_WITH_PERIPHERY)

#if __has_include(<periphery/i2c.h>)
#include <periphery/i2c.h>
#include <periphery/spi.h>
#else
#include <i2c.h>
#include <spi.h>
#endif

#include <cerrno>
#include <cstdint>
#include <cstring>

#include "txio.h"
#include "txio_internal.h"

namespace {

class PeripheryShell final : public DeviceShell {
public:
    explicit PeripheryShell(const DeviceSpec& spec) : spec_(spec) {
        if (spec.bus == kI2c) {
            i2c_ = i2c_new();
            if (!i2c_ || i2c_open(i2c_, spec.path.c_str()) < 0) close_all();
        } else if (spec.bus == kSpi) {
            spi_ = spi_new();
            if (!spi_ || spi_open(spi_, spec.path.c_str(), 0, 1'000'000) < 0) close_all();
        }
    }
    ~PeripheryShell() override { close_all(); }

    bool opened() const { return i2c_ != nullptr || spi_ != nullptr; }

    int sample(uint32_t channel, double& value) override {
        uint8_t buf[2] = {};
        const int rc = read_reg(uint8_t(channel), buf, sizeof(buf));
        if (rc < 0) return rc;
        value = double(int16_t(uint16_t(buf[0]) << 8 | uint16_t(buf[1])));
        return 0;
    }

    int command(uint32_t action, double arg) override {
        const int16_t raw = int16_t(arg);
        const uint8_t buf[2] = {uint8_t(uint16_t(raw) >> 8), uint8_t(raw)};
        return write_reg(uint8_t(action), buf, sizeof(buf));
    }

    int poll_event(uint32_t&) override { return 0; }   // 基线壳不产生边沿事件

private:
    int read_reg(uint8_t reg, uint8_t* buf, size_t len) {
        if (i2c_) {
            struct i2c_msg msgs[2]{};
            msgs[0].addr = uint16_t(spec_.addr);
            msgs[0].flags = 0;
            msgs[0].len = 1;
            msgs[0].buf = &reg;
            msgs[1].addr = uint16_t(spec_.addr);
            msgs[1].flags = I2C_M_RD;
            msgs[1].len = uint16_t(len);
            msgs[1].buf = buf;
            if (i2c_transfer(i2c_, msgs, 2) < 0) return -i2c_errno(i2c_);
            return 0;
        }
        if (spi_) {
            uint8_t tx[3] = {reg, 0, 0};
            uint8_t rx[3] = {};
            if (spi_transfer(spi_, tx, rx, sizeof(tx)) < 0) return -spi_errno(spi_);
            if (len >= 1) buf[0] = rx[1];
            if (len >= 2) buf[1] = rx[2];
            return 0;
        }
        return -ENODEV;
    }

    int write_reg(uint8_t reg, const uint8_t* buf, size_t len) {
        if (i2c_) {
            uint8_t payload[3] = {reg, 0, 0};
            for (size_t i = 0; i < len && i + 1 < sizeof(payload); ++i)
                payload[i + 1] = buf[i];
            struct i2c_msg msg{};
            msg.addr = uint16_t(spec_.addr);
            msg.flags = 0;
            msg.len = uint16_t(len + 1);
            msg.buf = payload;
            if (i2c_transfer(i2c_, &msg, 1) < 0) return -i2c_errno(i2c_);
            return 0;
        }
        if (spi_) {
            uint8_t tx[3] = {reg, 0, 0};
            uint8_t rx[3] = {};
            for (size_t i = 0; i < len && i + 1 < sizeof(tx); ++i) tx[i + 1] = buf[i];
            if (spi_transfer(spi_, tx, rx, sizeof(tx)) < 0) return -spi_errno(spi_);
            return 0;
        }
        return -ENODEV;
    }

    void close_all() {
        if (i2c_) {
            i2c_close(i2c_);
            i2c_free(i2c_);
            i2c_ = nullptr;
        }
        if (spi_) {
            spi_close(spi_);
            spi_free(spi_);
            spi_ = nullptr;
        }
    }

    DeviceSpec spec_{};
    i2c_t* i2c_ = nullptr;
    spi_t* spi_ = nullptr;
};

}  // namespace

namespace txio {

DeviceShellPtr make_periphery_shell(const DeviceSpec& spec) {
    auto shell = std::make_shared<PeripheryShell>(spec);
    if (!shell->opened()) return nullptr;
    return shell;
}

}  // namespace txio

#endif  // DOLL_WITH_PERIPHERY
