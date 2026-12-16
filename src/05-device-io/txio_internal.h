#pragma once

#include <cstddef>
#include <cstdint>

#include "dev_events.h"
#include "txio.h"

namespace txio {

struct TxTimerPayload {
    IoId id;
};

bool is_fatal_periph_error(int rc);

uint64_t command_timeout_ns(const DeviceSpec&, const ActuatorCommand&, uint64_t now_ns);

Event make_sensor_sample(DeviceId, uint32_t channel, double value, uint64_t now_ns, PipeId);
Event make_actuator_done(DeviceId, uint32_t action, int32_t status, uint64_t now_ns, PipeId);
Event make_device_event(DeviceId, uint32_t code, uint64_t now_ns, PipeId);

struct TxnInfo {
    size_t   devices;
    size_t   tickets;
    uint64_t late_drops;
    uint64_t dropped_ops;
    uint64_t dropped_ticks;
};
TxnInfo txn_info(TxnIo&);

#if defined(DOLL_WITH_PERIPHERY)

DeviceShellPtr make_periphery_shell(const DeviceSpec&);
#endif

}
