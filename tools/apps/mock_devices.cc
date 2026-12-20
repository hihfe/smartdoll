#include "mock_devices.h"

#include <memory>

namespace doll::app {
namespace {

class MockDeviceShell final : public DeviceShell {
public:
    int sample(uint32_t, double& value) override {
        value = 0.0;
        return 0;
    }
    int command(uint32_t, double) override { return 0; }
    int poll_event(uint32_t&) override { return 0; }
};

}

DeviceShellPtr make_mock_device_shell(const DeviceSpec&) {
    return std::make_shared<MockDeviceShell>();
}

DeviceFactory make_mock_device_factory() {
    return [](const DeviceSpec& spec) -> DeviceShellPtr {
        return make_mock_device_shell(spec);
    };
}

}
