#pragma once

// ===== ai_options.h：doll-ai 启动参数解析（纯函数，可单测） =====
// 参数表不含程序名；env 以显式参数传入，便于测试 --asr-type 与 DOLL_SHERPA_ASR_TYPE 的优先级。
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace doll::app {

// 唤醒模式显式化：off / mock（脚本 KWS）/ real（sherpa KWS，必须就位）。
enum class WakeMode : uint8_t { kOff = 0, kMock, kReal };

struct AiOptions {
    std::string sock;
    std::string engine = "mock";
    std::string asr_dir;
    std::string asr_type = "auto";
    std::string tts_dir;
    std::string llm_url;
    std::string llm_model;
    std::string llm_api_key;
    WakeMode    wake = WakeMode::kOff;
    std::string kws_dir;
    std::string kws_keywords;
    float       kws_threshold = 0.25f;
    float       kws_score = 1.0f;
    uint32_t    kws_cooldown_ms = 1500;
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
                               AiOptions& opt,
                               const char* env_wake = nullptr,
                               const char* env_kws_dir = nullptr,
                               const char* env_kws_keywords = nullptr);

void print_ai_usage();

}  // namespace doll::app
