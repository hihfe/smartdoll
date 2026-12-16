#pragma once

#include <optional>

#include "dev_events.h"
#include "stio.h"

namespace stio {

Event make_audio_played(DeviceId, uint64_t seq, uint64_t now_ns, PipeId pipe);
Event make_stream_health(DeviceId, uint64_t xruns, uint64_t now_ns, PipeId pipe);

enum class PcmErrorAction { kRetry, kXrun, kFatal };
PcmErrorAction pcm_error_action(int rc);

struct StreamInfo {
    uint8_t  dir;
    PeerId   target;
    PipeId   events;
    uint64_t xruns;
    uint64_t dropped;
    bool     dead;
};
std::optional<StreamInfo> stream_info(StreamIo&, DeviceId);
size_t stream_count(StreamIo&);

}
