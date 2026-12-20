#pragma once

#include <functional>
#include <memory>

#include "dev.h"
#include "disp.h"
#include "ipc.h"
#include "tmr.h"

class DeviceShell {
public:
    virtual ~DeviceShell() = default;
    virtual int sample(uint32_t channel, double& value) = 0;
    virtual int command(uint32_t action, double arg) = 0;
    virtual int poll_event(uint32_t& code) = 0;
};

using DeviceShellPtr = std::shared_ptr<DeviceShell>;
using DeviceFactory  = std::function<DeviceShellPtr(const DeviceSpec&)>;

class TxnIo;

struct TxnIoDeleter {
    void operator()(TxnIo*) const;
};
using TxnIoPtr = std::unique_ptr<TxnIo, TxnIoDeleter>;

namespace txio {
TxnIoPtr create(Dispatcher&, Timer&, Ipc&);
DeviceFactory default_device_factory();

DeviceId attach(TxnIo&, const DeviceSpec&, PipeId events,
                DeviceFactory factory = default_device_factory());

IoId read(TxnIo&, DeviceId, uint32_t channel, PipeId reply);
IoId command(TxnIo&, const ActuatorCommand&, PipeId reply);
IoId watch(TxnIo&, DeviceId, uint32_t channel, uint64_t period_ns, PipeId reply);
IoId watch_edge(TxnIo&, DeviceId, PipeId reply);

bool cancel(TxnIo&, IoId);
void stop(TxnIo&);
}
