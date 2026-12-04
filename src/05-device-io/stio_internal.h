#pragma once

// ===== stio_internal.h：05 流式侧内脏头 =====
// 纯函数 + 白盒观测口：tests 白盒可见；应用层只 include stio.h（封装靠文件边界）。
#include <optional>

#include "dev_events.h"
#include "stio.h"

namespace stio {

// ===== 纯函数：411/412 事件构造（worker 回流用，可直接单测） =====
Event make_audio_played(DeviceId, uint64_t seq, uint64_t now_ns, PipeId pipe);
Event make_stream_health(DeviceId, uint64_t xruns, uint64_t now_ns, PipeId pipe);

// 流式错误分类：重试 / xrun 自愈 / 不可恢复置死
enum class PcmErrorAction { kRetry, kXrun, kFatal };
PcmErrorAction pcm_error_action(int rc);

// ===== 白盒观测口（测试用；正常路径走门面） =====
struct StreamInfo {
    uint8_t  dir;      // kCapture / kPlayback
    PeerId   target;   // 采集写目标 / 播放拉取的对端环
    PipeId   events;   // 健康/回执收件管道
    uint64_t xruns;    // 累计欠载/溢出
    uint64_t dropped;  // 环满丢弃累计（背压观测）
    bool     dead;     // 不可恢复错误已置死
};
std::optional<StreamInfo> stream_info(StreamIo&, DeviceId);   // 查无（未 attach / 已摘）= nullopt
size_t stream_count(StreamIo&);                               // 存活流数

}  // namespace stio
