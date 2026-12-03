// ===== ai_main.cc：06 AI 子进程入口（真机 sherpa / mock 两形态） =====
// connect hub → adopt rings → 装配引擎 → serve → 事件循环。
// LLM 经 03 客户端桩（net::open_client）走 kHttpStream；--llm-mock 时由 03 --mock 回脚本 SSE。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "ai.h"
#include "ai_mock.h"
#include "child_link.h"
#include "disp.h"
#include "ipc.h"
#include "net.h"
#include "tmr.h"
#include "trace.h"

namespace {

void print_usage() {
    std::fprintf(stderr,
                 "usage: doll-ai --sock <uds> [--engine mock|real]\n"
                 "               [--asr-dir <dir>] [--tts-dir <dir>]\n"
                 "               [--llm-url <url>] [--llm-model <name>] [--llm-mock] [--help]\n"
                 "env:  DOLL_LLM_API_KEY（LLM Bearer key；缺省不发 Authorization）\n");
}

struct Options {
    std::string sock;
    std::string engine = "mock";
    std::string asr_dir;
    std::string tts_dir;
    std::string llm_url;
    std::string llm_model;
    std::string llm_api_key;
    bool        llm_mock = false;
};

bool parse_args(int argc, char** argv, Options& opt) {
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "--sock") == 0 && i + 1 < argc) {
            opt.sock = argv[++i];
        } else if (std::strcmp(arg, "--engine") == 0 && i + 1 < argc) {
            opt.engine = argv[++i];
        } else if (std::strcmp(arg, "--asr-dir") == 0 && i + 1 < argc) {
            opt.asr_dir = argv[++i];
        } else if (std::strcmp(arg, "--tts-dir") == 0 && i + 1 < argc) {
            opt.tts_dir = argv[++i];
        } else if (std::strcmp(arg, "--llm-url") == 0 && i + 1 < argc) {
            opt.llm_url = argv[++i];
        } else if (std::strcmp(arg, "--llm-model") == 0 && i + 1 < argc) {
            opt.llm_model = argv[++i];
        } else if (std::strcmp(arg, "--llm-mock") == 0) {
            opt.llm_mock = true;
        } else if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
            print_usage();
            std::exit(0);
        } else {
            std::fprintf(stderr, "doll-ai: unknown argument %s\n", arg);
            return false;
        }
    }
    if (const char* key = std::getenv("DOLL_LLM_API_KEY")) opt.llm_api_key = key;
    return !opt.sock.empty();
}

std::string pick_file(const std::filesystem::path& dir, const std::vector<std::string>& names) {
    for (const std::string& name : names) {
        const auto path = dir / name;
        if (std::filesystem::exists(path)) return path.string();
    }
    return {};
}

// "http://host[:port]/path" → addr "host:port" + path；TLS 归反代，仅认 http://。
bool split_llm_url(const std::string& url, std::string& addr, std::string& path) {
    constexpr std::string_view kScheme = "http://";
    if (!std::string_view(url).starts_with(kScheme)) return false;
    const std::string_view rest(url.data() + kScheme.size(), url.size() - kScheme.size());
    const size_t slash = rest.find('/');
    const std::string_view authority = slash == std::string_view::npos ? rest : rest.substr(0, slash);
    if (authority.empty()) return false;
    path = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
    addr = std::string(authority);
    if (addr.find(':') == std::string::npos) addr += ":80";
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parse_args(argc, argv, opt)) return 2;
    const uint64_t t_boot = doll::trace::now_ns();

    auto dispatcher = disp::create();
    auto timer = tmr::create(*dispatcher);
    auto ipc = ipc::create(*dispatcher, *timer);

    std::shared_ptr<AsrEngine> asr;
    std::shared_ptr<TtsEngine> tts;

    if (opt.engine == "real") {
        SherpaAsrConfig asr_cfg;
        asr_cfg.model_type = "paraformer";
        asr_cfg.model = pick_file(opt.asr_dir, {"model.int8.onnx", "model.onnx"});
        asr_cfg.tokens = pick_file(opt.asr_dir, {"tokens.txt"});
        if (asr_cfg.model.empty() || asr_cfg.tokens.empty()) {
            std::fprintf(stderr, "doll-ai: ASR model not found in %s\n", opt.asr_dir.c_str());
            return 1;
        }
        auto built_asr = ai::make_sherpa_asr(asr_cfg);
        if (!built_asr) {
            std::fprintf(stderr, "doll-ai: sherpa ASR unavailable\n");
            return 1;
        }
        asr = *built_asr;
        doll::trace::markf("ai", "asr_ready", doll::trace::now_ns(), t_boot, "engine=real");

        SherpaTtsConfig tts_cfg;
        tts_cfg.model = pick_file(opt.tts_dir, {"model.onnx", "vits-zh-hf-fanchen-C.onnx",
                                                "vits-aishell3.onnx", "vits-aishell3.int8.onnx"});
        tts_cfg.tokens = pick_file(opt.tts_dir, {"tokens.txt"});
        tts_cfg.lexicon = pick_file(opt.tts_dir, {"lexicon.txt"});
        if (std::filesystem::exists(std::filesystem::path(opt.tts_dir) / "dict"))
            tts_cfg.dict_dir = (std::filesystem::path(opt.tts_dir) / "dict").string();
        if (tts_cfg.model.empty() || tts_cfg.tokens.empty()) {
            std::fprintf(stderr, "doll-ai: TTS model not found in %s\n", opt.tts_dir.c_str());
            return 1;
        }
        auto built_tts = ai::make_sherpa_tts(tts_cfg);
        if (!built_tts) {
            std::fprintf(stderr, "doll-ai: sherpa TTS unavailable\n");
            return 1;
        }
        tts = *built_tts;
        doll::trace::markf("ai", "tts_ready", doll::trace::now_ns(), t_boot, "engine=real");
    } else {
        asr = ai::mock::make_asr("介绍一下自己");
        tts = ai::mock::make_tts(AudioFormat{16000, 1, 16, 0}, 440.0, 100);
    }

    auto net = net::open_client(*dispatcher, *timer, *ipc);

    AiDeps deps;
    deps.asr = asr;
    deps.tts = tts;
    deps.net = net.get();
    deps.llm_endpoint.model = opt.llm_model;
    deps.llm_endpoint.api_key = opt.llm_api_key;
    deps.llm_endpoint.timeout_ms = 20000;
    if (opt.llm_mock) {
        deps.llm_endpoint.addr = "mock";
        deps.llm_endpoint.path = "/v1/chat/completions";
    } else if (!opt.llm_url.empty()) {
        if (!split_llm_url(opt.llm_url, deps.llm_endpoint.addr, deps.llm_endpoint.path)) {
            std::fprintf(stderr, "doll-ai: invalid --llm-url %s\n", opt.llm_url.c_str());
            return 1;
        }
    }

    if (opt.engine != "real")
        doll::trace::markf("ai", "engines_ready", doll::trace::now_ns(), t_boot,
                           "engine=%s", opt.engine.c_str());

    auto ai = ai::create(*dispatcher, *timer, *ipc, deps);

    const PeerId hub = doll::app::join_hub(
        *ipc, opt.sock, ai::inbox(*ai), "ai",
        [&](PeerId peer) { ai::serve(*ai, peer); });
    if (hub == 0) {
        std::fprintf(stderr, "doll-ai: join hub failed (%s)\n", opt.sock.c_str());
        return 1;
    }
    net::bind_hub(*net, hub);

    disp::run(*dispatcher);
    ai::stop(*ai);
    net::stop(*net);
    ipc::stop(*ipc);
    return 0;
}
