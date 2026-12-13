#include "ai_options.h"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace doll::app {
namespace {

bool take_value(std::span<const std::string_view> args, size_t& index, std::string& out,
                const char* name, std::string& error) {
    if (index + 1 >= args.size()) {
        error = std::string("missing value for ") + name;
        return false;
    }
    out = std::string(args[++index]);
    return true;
}

bool take_float(std::span<const std::string_view> args, size_t& index, float& out,
                const char* name, std::string& error) {
    std::string text;
    if (!take_value(args, index, text, name, error)) return false;
    char* end = nullptr;
    const float value = std::strtof(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0') {
        error = std::string("invalid value for ") + name;
        return false;
    }
    out = value;
    return true;
}

bool take_u32(std::span<const std::string_view> args, size_t& index, uint32_t& out,
              const char* name, std::string& error) {
    std::string text;
    if (!take_value(args, index, text, name, error)) return false;
    char* end = nullptr;
    const unsigned long value = std::strtoul(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0') {
        error = std::string("invalid value for ") + name;
        return false;
    }
    out = uint32_t(value);
    return true;
}

bool parse_wake_mode(std::string_view text, WakeMode& out) {
    if (text.empty() || text == "0" || text == "false" || text == "off") {
        out = WakeMode::kOff;
        return true;
    }
    if (text == "1" || text == "true" || text == "on") {
        out = WakeMode::kReal;
        return true;
    }
    if (text == "mock") {
        out = WakeMode::kMock;
        return true;
    }
    return false;
}

}  // namespace

AiParseResult parse_ai_options(std::span<const std::string_view> args,
                               const char* env_asr_type,
                               const char* env_llm_api_key,
                               AiOptions& opt,
                               const char* env_wake,
                               const char* env_kws_dir,
                               const char* env_kws_keywords) {
    AiParseResult result;
    // env 作默认值，CLI 覆盖（--asr-type 优先于 DOLL_SHERPA_ASR_TYPE）。
    if (env_asr_type) opt.asr_type = env_asr_type;
    if (env_llm_api_key) opt.llm_api_key = env_llm_api_key;
    if (env_wake) {
        if (!parse_wake_mode(env_wake, opt.wake)) {
            result.error = std::string("invalid DOLL_WAKE: ") + env_wake;
            return result;
        }
    }
    if (env_kws_dir) opt.kws_dir = env_kws_dir;
    if (env_kws_keywords) opt.kws_keywords = env_kws_keywords;

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--sock") {
            if (!take_value(args, i, opt.sock, "--sock", result.error)) return result;
        } else if (arg == "--engine") {
            if (!take_value(args, i, opt.engine, "--engine", result.error)) return result;
        } else if (arg == "--asr-dir") {
            if (!take_value(args, i, opt.asr_dir, "--asr-dir", result.error)) return result;
        } else if (arg == "--asr-type") {
            if (!take_value(args, i, opt.asr_type, "--asr-type", result.error)) return result;
        } else if (arg == "--tts-dir") {
            if (!take_value(args, i, opt.tts_dir, "--tts-dir", result.error)) return result;
        } else if (arg == "--llm-url") {
            if (!take_value(args, i, opt.llm_url, "--llm-url", result.error)) return result;
        } else if (arg == "--llm-model") {
            if (!take_value(args, i, opt.llm_model, "--llm-model", result.error)) return result;
        } else if (arg == "--wake") {
            opt.wake = WakeMode::kReal;
        } else if (arg == "--wake-mock") {
            opt.wake = WakeMode::kMock;
        } else if (arg == "--kws-dir") {
            if (!take_value(args, i, opt.kws_dir, "--kws-dir", result.error)) return result;
        } else if (arg == "--kws-keywords") {
            if (!take_value(args, i, opt.kws_keywords, "--kws-keywords", result.error)) return result;
        } else if (arg == "--kws-threshold") {
            if (!take_float(args, i, opt.kws_threshold, "--kws-threshold", result.error))
                return result;
        } else if (arg == "--kws-score") {
            if (!take_float(args, i, opt.kws_score, "--kws-score", result.error)) return result;
        } else if (arg == "--kws-cooldown-ms") {
            if (!take_u32(args, i, opt.kws_cooldown_ms, "--kws-cooldown-ms", result.error))
                return result;
        } else if (arg == "--llm-mock") {
            opt.llm_mock = true;
        } else if (arg == "--help" || arg == "-h") {
            result.help = true;
            result.ok = true;
            return result;
        } else {
            result.error = "unknown argument " + std::string(arg);
            return result;
        }
    }

    if (opt.sock.empty()) {
        result.error = "missing --sock";
        return result;
    }
    result.ok = true;
    return result;
}

void print_ai_usage() {
    std::fprintf(stderr,
                 "usage: doll-ai --sock <uds> [--engine mock|real]\n"
                 "               [--asr-dir <dir>] [--asr-type auto|paraformer|transducer|zipformer_ctc]\n"
                 "               [--tts-dir <dir>]\n"
                 "               [--llm-url <url>] [--llm-model <name>] [--llm-mock]\n"
                 "               [--wake] [--wake-mock] [--kws-dir <dir>] [--kws-keywords <file>]\n"
                 "               [--kws-threshold <f>] [--kws-score <f>] [--kws-cooldown-ms <n>] [--help]\n"
                 "env:  DOLL_LLM_API_KEY（LLM Bearer key；缺省不发 Authorization）\n"
                 "      DOLL_SHERPA_ASR_TYPE（--asr-type 兜底）\n"
                 "      DOLL_WAKE = 0|1|mock（0/空=关，1/true/on=真机，mock=脚本 KWS）\n"
                 "      DOLL_KWS_DIR / DOLL_KWS_KEYWORDS（--kws-* 兜底）\n");
}

}  // namespace doll::app
