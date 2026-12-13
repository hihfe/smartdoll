#pragma once

// ===== dlg_internal.h：biz-dialog 内脏头（纯函数 + 白盒观测口） =====
// tests 白盒可见；应用层只 include dlg.h（封装靠文件边界）。
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>

#include "dlg.h"

namespace dlg {

// 拼句缓冲（纯数据）：acc = 未满句的增量累积。
struct SentenceState {
    std::string acc;
};

// 纯函数：把 delta 追加进缓冲，命中「标点 / sentence_max / 已满句」即切出一句。
std::optional<std::string> next_sentence(SentenceState&, std::string_view delta,
                                         uint32_t max_chars);
// 流末：把缓冲余量作为最后一句交出（空 = nullopt）。
std::optional<std::string> flush_sentence(SentenceState&);

// 纯函数：system + 历史 + 本轮 → OpenAI 形 messages JSON。
std::string build_messages(const DialogSpec&, const std::deque<Turn>& history,
                           std::string_view heard);

size_t codepoints(std::string_view text);   // UTF-8 码点数（拼句上限用）

// 白盒观测
struct DialogInfo {
    uint8_t  state = kDlgIdle;
    uint32_t turn_seq = 0;
    size_t   history = 0;
    TaskId   asr = 0;
    TaskId   llm = 0;
    size_t   tts_inflight = 0;
    bool     turn_active = false;
    bool     asr_ready = false;
    uint32_t asr_src = 0;
    TaskId   kws = 0;          // 常驻唤醒流任务
    bool     kws_ready = false;
};
std::optional<DialogInfo> info(Dialog&, SessionId);
bool     wake_ready(Dialog&);   // 唤醒流已建（kws_open 回执到）
bool     busy(Dialog&);         // 仍有思考/说话/TTS 在飞
size_t   session_count(Dialog&);
uint64_t data_drops(Dialog&);       // 环满/无 hub 丢弃计数
uint64_t blocks_forwarded(Dialog&); // 成功写环的块数
uint64_t device_events(Dialog&);    // 05 上送的 412 观测计数
uint64_t playback_acks(Dialog&);    // 05 上送的 411 播放完成计数

// 白盒：进程内测试没有 hub 剥/打标签，关掉出站标签（入站仍按形状兜底识别）。
void set_tag_out(Dialog&, bool enabled);

}  // namespace dlg
