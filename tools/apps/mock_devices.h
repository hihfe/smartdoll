#pragma once

#include "txio.h"

namespace doll::app {

DeviceShellPtr make_mock_device_shell(const DeviceSpec&);
DeviceFactory make_mock_device_factory();

}
