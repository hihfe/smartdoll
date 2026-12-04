#pragma once

// ===== ai_options.h：doll-ai 启动参数解析（纯函数，可单测） =====
// 参数表不含程序名；env 以显式参数传入，便于测试 --asr-type 与 DOLL_SHERPA_ASR_TYPE 的优先级。
#include <span>
#include <string>
#include <string_view>

namespace doll::app {

struct AiOptions {
    std::string sock;
    std::string engine = "mock";
    std::string asr_dir;
    std::string asr_type = "auto";
    std::string tts_dir;
    std::string llm_url;
    std::string llm_model;
    std::string llm_api_key;
    bool        llm_mock = false;
};

struct AiParseResult {
    bool        ok = false;
    bool        help = false;
    std::string error;   // 非空 = 失败原因
};

// 优先级：CLI > env > 默认值；成功要求给出 --sock。
AiParseResult parse_ai_options(std::span<const std::string_view> args,
                               const char* env_asr_type,
                               const char* env_llm_api_key,
                               AiOptions& opt);

void print_ai_usage();

}  // namespace doll::app
