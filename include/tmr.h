#pragma once

#include <cstdint>
#include <memory>

#include "disp.h"

inline constexpr EventDef kTypeTimerFire{300, kTmr, Qos::kBlock};

inline constexpr OpPolicy kOpTimerfdRead{OpKind::kTimerfdRead, TimeoutSrc::kNone, 0,
                                         OpTimeoutAct::kSelfHeal, OpLateAct::kNone};

using TimerHandle = uint64_t;
using GroupId     = uint32_t;

struct TimerSpec {
    enum Kind { kAt, kEvery } kind;
    uint64_t at_ns;
    uint64_t every_ns;
    GroupId  group = 0;
};

struct TimerFire {
    TimerHandle handle;
    uint64_t    seq;
    uint64_t    due_ns;
    uint64_t    actual_ns;
};

class Timer;

struct TimerDeleter {
    void operator()(Timer*) const;
};
using TimerPtr = std::unique_ptr<Timer, TimerDeleter>;

namespace tmr {
TimerPtr create(Dispatcher&);

TimerHandle arm(Timer&, TimerSpec, Event tpl);

TimerHandle at(Timer&, uint64_t abs_ns, Event tpl);
TimerHandle after(Timer&, uint64_t delay_ns, Event tpl);
TimerHandle every(Timer&, uint64_t iv_ns, Event tpl);

bool cancel(Timer&, TimerHandle);
bool pause(Timer&, TimerHandle);   bool resume(Timer&, TimerHandle);
bool pause_group(Timer&, GroupId); bool resume_group(Timer&, GroupId);
bool cancel_group(Timer&, GroupId);
void stop(Timer&);
}
