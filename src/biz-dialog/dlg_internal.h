#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <string_view>

#include "dlg.h"

namespace dlg {

struct SentenceState {
    std::string acc;
};

std::optional<std::string> next_sentence(SentenceState&, std::string_view delta,
                                         uint32_t max_chars);

std::optional<std::string> flush_sentence(SentenceState&);

std::string build_messages(const DialogSpec&, const std::deque<Turn>& history,
                           std::string_view heard);

size_t codepoints(std::string_view text);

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
    TaskId   kws = 0;
    bool     kws_ready = false;
};
std::optional<DialogInfo> info(Dialog&, SessionId);
bool     wake_ready(Dialog&);
bool     busy(Dialog&);
size_t   session_count(Dialog&);
uint64_t data_drops(Dialog&);
uint64_t blocks_forwarded(Dialog&);
uint64_t device_events(Dialog&);
uint64_t playback_acks(Dialog&);

void set_tag_out(Dialog&, bool enabled);

}
