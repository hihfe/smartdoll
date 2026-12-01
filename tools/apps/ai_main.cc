// ===== ai_main.cc：06 AI 子进程入口（真机 sherpa / mock 两形态） =====
// connect hub → adopt rings → 装配引擎 → serve → 事件循环。
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "ai.h"
#include "ai_mock.h"
#include "child_link.h"
#include "disp.h"
#include "ipc.h"
#include "tmr.h"
#include "trace.h"

namespace {

struct Options {
    std::string sock;
    std::string engine = "mock";
    std::string reply = "你好，我是小希。";
    std::string asr_dir;
    std::string tts_dir;
};

bool parse_args(int argc, char** argv, Options& opt) {
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "--sock") == 0 && i + 1 < argc) {
            opt.sock = argv[++i];
        } else if (std::strcmp(arg, "--engine") == 0 && i + 1 < argc) {
            opt.engine = argv[++i];
        } else if (std::strcmp(arg, "--reply") == 0 && i + 1 < argc) {
            opt.reply = argv[++i];
        } else if (std::strcmp(arg, "--asr-dir") == 0 && i + 1 < argc) {
            opt.asr_dir = argv[++i];
        } else if (std::strcmp(arg, "--tts-dir") == 0 && i + 1 < argc) {
            opt.tts_dir = argv[++i];
        } else {
            std::fprintf(stderr, "doll-ai: unknown argument %s\n", arg);
            return false;
        }
    }
    return !opt.sock.empty();
}

std::string pick_file(const std::filesystem::path& dir, const std::vector<std::string>& names) {
    for (const std::string& name : names) {
        const auto path = dir / name;
        if (std::filesystem::exists(path)) return path.string();
    }
    return {};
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
    std::shared_ptr<LlmTransport> llm;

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
        llm = ai::mock::make_scripted_llm(*dispatcher, {opt.reply});
    } else {
        asr = ai::mock::make_asr("介绍一下自己");
        tts = ai::mock::make_tts(AudioFormat{16000, 1, 16, 0}, 440.0, 100);
        llm = ai::mock::make_scripted_llm(*dispatcher, {opt.reply});
    }

    if (opt.engine != "real")
        doll::trace::markf("ai", "engines_ready", doll::trace::now_ns(), t_boot,
                           "engine=%s", opt.engine.c_str());

    AiDeps deps;
    deps.asr = asr;
    deps.tts = tts;
    deps.llm = llm.get();
    auto ai = ai::create(*dispatcher, *timer, *ipc, deps);

    const PeerId hub = doll::app::join_hub(
        *ipc, opt.sock, ai::inbox(*ai), "ai",
        [&](PeerId peer) { ai::serve(*ai, peer); });
    if (hub == 0) {
        std::fprintf(stderr, "doll-ai: join hub failed (%s)\n", opt.sock.c_str());
        return 1;
    }

    disp::run(*dispatcher);
    ai::stop(*ai);
    ipc::stop(*ipc);
    return 0;
}
