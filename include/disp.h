#pragma once

#include <any>
#include <cstdint>
#include <functional>
#include <memory>

#include "policy.h"

inline constexpr EventDef kTypeIoReadDone {1, kDisp, Qos::kBlock};
inline constexpr EventDef kTypeIoWriteDone{2, kDisp, Qos::kBlock};
inline constexpr EventDef kTypeWake       {3, kDisp, Qos::kBlock};
inline constexpr EventDef kTypeError      {4, kDisp, Qos::kBlock};
inline constexpr EventDef kTypeTimeout    {5, kDisp, Qos::kBlock};
inline constexpr EventDef kTypeSubmitOp   {6, kDisp, Qos::kBlock};
inline constexpr EventDef kTypeCancelFd   {7, kDisp, Qos::kBlock};

using SourceId = uint32_t;
constexpr SourceId kInternalWakeSource = 0;

using PipeId = uint32_t;
constexpr PipeId kNoPipe = 0;

struct IoResult {
    int32_t err = 0;
    size_t  bytes = 0;
};

enum class IoKind {
    kSocketRead,
    kSocketWrite,
    kDeviceIo,
    kTimerWait,
    kEventFdWake,
};

struct Event {
    EventType type;
    SourceId  source;
    PipeId    pipe;
    uint64_t  ts_ns;
    std::any  payload;
    const EventDef* def = nullptr;
};

struct Task {
    std::function<void()> fn;
    uint8_t priority = 0;
};

inline constexpr OpPolicy kOpUringIo{OpKind::kUringIo, TimeoutSrc::kNone, 0,
                                     OpTimeoutAct::kNone, OpLateAct::kDropCount};

struct OpCtx {
    IoKind   kind;
    int      fd = -1;
    SourceId source = 0;
    PipeId   pipe = 0;
    void*    buf = nullptr;
    size_t   len = 0;
    const OpPolicy* row = nullptr;
    uint64_t id = 0;
    int      inflight = 0;
    bool     cancelled = false;
};

class Dispatcher;

struct DispatcherDeleter {
    void operator()(Dispatcher*) const;
};
using DispatcherPtr = std::unique_ptr<Dispatcher, DispatcherDeleter>;

using Consumer = std::function<void(const Event&)>;

namespace disp {
DispatcherPtr create();
void post(Dispatcher&, Event);
void submit(Dispatcher&, Task);
void submit_op(Dispatcher&, OpCtx);
void cancel_fd(Dispatcher&, int fd);
void run(Dispatcher&);
void stop(Dispatcher&);

PipeId open_pipe(Dispatcher&, Consumer);
void   close_pipe(Dispatcher&, PipeId);
size_t queue_len(Dispatcher&);

bool should_drop(const Event&, size_t qlen);
inline constexpr size_t kQueueHighWater = 4096;
}

uint64_t clock_ns();
