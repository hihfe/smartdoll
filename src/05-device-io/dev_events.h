#pragma once

// ===== dev_events.h：05 两侧共用的事件构造（内部头，不进应用层） =====

#include "dev.h"
#include "disp.h"

namespace devio {

inline Event make_device_dead(DeviceId dev, int32_t why, uint64_t stall_ns,
                              uint64_t now_ns, PipeId pipe) {
    Event ev{};
    ev.type = kTypeDeviceDead;
    ev.source = dev;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = DeviceDeadInfo{dev, why, stall_ns};
    ev.def = &kTypeDeviceDead;
    return ev;
}

}  // namespace devio
