#pragma once

// ===== sherpa_pick.h：sherpa-onnx 模型目录 → 装配参数（纯函数，可单测） =====
// 装配处（doll-ai）只给目录，模型族与文件由这里探测；既有 paraformer / fanchen-C
// 目录行为不变，新模型（transducer / zipformer-ctc / aishell3-int8）换目录即可。
#include <string>

#include "ai.h"

namespace doll::app {

struct AsrPick {
    SherpaAsrConfig cfg;     // 成功时有效
    std::string     error;   // 失败原因（成功时为空）
};

struct TtsPick {
    SherpaTtsConfig cfg;
    std::string     error;
};

struct KwsPick {
    SherpaKwsConfig cfg;
    std::string     error;
};

// model_type：auto（空同义）/ paraformer / transducer / zipformer_ctc。
AsrPick pick_asr(const std::string& dir, const std::string& model_type);
TtsPick pick_tts(const std::string& dir);
// keywords_file 空 = 取目录内 keywords.txt；keywords_buf 非空 = 内联词表（优先）。
KwsPick pick_kws(const std::string& dir, const std::string& keywords_file,
                 const std::string& keywords_buf = "");

}  // namespace doll::app
