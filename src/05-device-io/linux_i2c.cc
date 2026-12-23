#include <cerrno>
#include <cstdint>
#include <memory>

#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "motor_internal.h"

namespace motor {

namespace {

class LinuxI2cBus final : public I2cBus {
public:
    explicit LinuxI2cBus(const DeviceSpec& spec) {
        fd_ = ::open(spec.path.c_str(), O_RDWR | O_CLOEXEC);
    }
    ~LinuxI2cBus() override {
        if (fd_ >= 0) ::close(fd_);
    }

    bool opened() const { return fd_ >= 0; }

    int write_reg(uint32_t addr, uint8_t reg, uint8_t value) override {
        if (fd_ < 0) return -ENODEV;
        uint8_t payload[2] = {reg, value};
        struct i2c_msg msg{};
        msg.addr = uint16_t(addr);
        msg.flags = 0;
        msg.len = sizeof(payload);
        msg.buf = payload;
        struct i2c_rdwr_ioctl_data transaction{};
        transaction.msgs = &msg;
        transaction.nmsgs = 1;
        if (::ioctl(fd_, I2C_RDWR, &transaction) < 0) return -errno;
        return 0;
    }

private:
    int fd_ = -1;
};

}

I2cBusPtr make_linux_i2c_bus(const DeviceSpec& spec) {
    auto bus = std::make_shared<LinuxI2cBus>(spec);
    if (!bus->opened()) return nullptr;
    return bus;
}

}
