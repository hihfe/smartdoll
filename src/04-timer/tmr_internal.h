#pragma once

#include <cstddef>
#include <cstdint>

#include "disp.h"
#include "tmr.h"
#include "with.h"

namespace tmr {

uint64_t next_due(const TimerSpec&, uint64_t due_ns);
bool     should_skip(const TimerSpec&, uint64_t due_ns, uint64_t now_ns, uint64_t expirations);
uint64_t skip_beats(const TimerSpec&, uint64_t due_ns, uint64_t now_ns);
Event    deliver_template(const Event& tpl, uint64_t now_ns);
Event    make_fire_event(const TimerFire&, uint64_t now_ns);

void fire_due(Timer&, uint64_t now_ns, uint64_t expirations);

bool   armed(Timer&, TimerHandle);
uint64_t seq_of(Timer&, TimerHandle);
size_t cancel_late_count(Timer&);

Aspect heap(Timer&);

}
