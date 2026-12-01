#pragma once

// ===== stio_events.h：05 观测事件 → hub 控制面 notify 的编码 =====
// 411（播放块消费完）/ 412（xrun）跨进程投给 dialog 作观测；403 设备死亡的跨进程
// 处置留到设备置死路径落地。编码是纯函数，便于单测。
#include <optional>
#include <string>

#include "disp.h"

namespace doll::app {

std::optional<std::string> encode_stio_event(const Event& ev);

}  // namespace doll::app
