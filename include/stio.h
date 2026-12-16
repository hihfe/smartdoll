#pragma once

#include <functional>
#include <memory>
#include <span>

#include "dev.h"
#include "disp.h"
#include "ipc.h"

class PcmShell {
public:
    virtual ~PcmShell() = default;
    virtual bool wait(int timeout_ms) = 0;
    virtual int  readi(std::span<std::byte>) = 0;
    virtual int  writei(std::span<const std::byte>) = 0;
    virtual void recover(int err) = 0;
};

using PcmShellPtr = std::shared_ptr<PcmShell>;
using PcmFactory  = std::function<PcmShellPtr(const StreamSpec&)>;

class StreamIo;

struct StreamIoDeleter {
    void operator()(StreamIo*) const;
};
using StreamIoPtr = std::unique_ptr<StreamIo, StreamIoDeleter>;

namespace stio {
StreamIoPtr create(Dispatcher&, Ipc&);
PcmFactory  default_pcm_factory();

DeviceId attach(StreamIo&, const StreamSpec&, PipeId events, PeerId target,
                PcmFactory factory = default_pcm_factory());
bool     start(StreamIo&, DeviceId);
void     detach(StreamIo&, DeviceId);
void     stop(StreamIo&);
}
