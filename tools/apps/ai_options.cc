#include "ai_options.h"

#include <cstdio>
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

}  // namespace

AiParseResult parse_ai_options(std::span<const std::string_view> args,
                               const char* env_asr_type,
                               const char* env_llm_api_key,
                               AiOptions& opt) {
    AiParseResult result;
    // env 作默认值，CLI 覆盖（--asr-type 优先于 DOLL_SHERPA_ASR_TYPE）。
    if (env_asr_type) opt.asr_type = env_asr_type;
    if (env_llm_api_key) opt.llm_api_key = env_llm_api_key;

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
                 "               [--llm-url <url>] [--llm-model <name>] [--llm-mock] [--help]\n"
                 "env:  DOLL_LLM_API_KEY（LLM Bearer key；缺省不发 Authorization）\n"
                 "      DOLL_SHERPA_ASR_TYPE（--asr-type 兜底）\n");
}

}  // namespace doll::app
