#include <cstdio>
#include <cstdlib>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "ai.h"
#include "ai_mock.h"
#include "ai_options.h"
#include "async_engines.h"
#include "child_link.h"
#include "disp.h"
#include "ipc.h"
#include "net.h"
#include "sherpa_pick.h"
#include "tmr.h"
#include "trace.h"

namespace {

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

std::expected<std::shared_ptr<AsrEngine>, int32_t> load_asr_engine(
    const SherpaAsrConfig& cfg, uint64_t t_boot) {
    auto built = ai::make_sherpa_asr(cfg);
    if (!built) {
        std::fprintf(stderr, "doll-ai: sherpa ASR unavailable\n");
        return std::unexpected(built.error());
    }
    doll::trace::markf("ai", "asr_ready", doll::trace::now_ns(), t_boot, "engine=real");
    return *built;
}

std::expected<std::shared_ptr<TtsEngine>, int32_t> load_tts_engine(
    const SherpaTtsConfig& cfg, uint64_t t_boot) {
    auto built = ai::make_sherpa_tts(cfg);
    if (!built) {
        std::fprintf(stderr, "doll-ai: sherpa TTS unavailable\n");
        return std::unexpected(built.error());
    }
    doll::trace::markf("ai", "tts_ready", doll::trace::now_ns(), t_boot, "engine=real");
    return *built;
}

}

int main(int argc, char** argv) {
    std::vector<std::string_view> args;
    args.reserve(argc > 1 ? static_cast<size_t>(argc - 1) : 0);
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);

    doll::app::AiOptions opt;
    const doll::app::AiParseResult parsed = doll::app::parse_ai_options(
        args, std::getenv("DOLL_SHERPA_ASR_TYPE"), std::getenv("DOLL_LLM_API_KEY"), opt,
        std::getenv("DOLL_WAKE"), std::getenv("DOLL_KWS_DIR"),
        std::getenv("DOLL_KWS_KEYWORDS"));
    if (parsed.help) {
        doll::app::print_ai_usage();
        return 0;
    }
    if (!parsed.ok) {
        std::fprintf(stderr, "doll-ai: %s\n", parsed.error.c_str());
        return 2;
    }
    const uint64_t t_boot = doll::trace::now_ns();

    auto dispatcher = disp::create();
    auto timer = tmr::create(*dispatcher);
    auto ipc = ipc::create(*dispatcher, *timer);

    std::shared_ptr<AsrEngine> asr;
    std::shared_ptr<TtsEngine> tts;
    std::shared_ptr<KwsEngine> kws;

    if (opt.engine == "real") {
        const doll::app::AsrPick asr_pick = doll::app::pick_asr(opt.asr_dir, opt.asr_type);
        if (!asr_pick.error.empty()) {
            std::fprintf(stderr, "doll-ai: %s\n", asr_pick.error.c_str());
            return 1;
        }
        const doll::app::TtsPick tts_pick = doll::app::pick_tts(opt.tts_dir);
        if (!tts_pick.error.empty()) {
            std::fprintf(stderr, "doll-ai: %s\n", tts_pick.error.c_str());
            return 1;
        }

        // 模型加载耗时数十秒，后台并行加载，join_hub 不等加载完成；请求在引擎就绪前由包装层等待。
        asr = doll::app::start_async_asr([cfg = asr_pick.cfg, t_boot] {
            return load_asr_engine(cfg, t_boot);
        });
        tts = doll::app::start_async_tts([cfg = tts_pick.cfg, t_boot] {
            return load_tts_engine(cfg, t_boot);
        });
    } else {
        asr = ai::mock::make_asr("介绍一下自己");
        tts = ai::mock::make_tts(AudioFormat{16000, 1, 16, 0}, 440.0, 100);
    }

    if (opt.wake == doll::app::WakeMode::kMock) {
        kws = ai::mock::make_kws("小希", 800);
    } else if (opt.wake == doll::app::WakeMode::kReal) {
        if (opt.engine != "real") {
            std::fprintf(stderr, "doll-ai: --wake 需要 --engine real（或用 --wake-mock）\n");
            return 1;
        }
        const doll::app::KwsPick pick = doll::app::pick_kws(opt.kws_dir, opt.kws_keywords);
        if (!pick.error.empty()) {
            std::fprintf(stderr, "doll-ai: %s\n", pick.error.c_str());
            return 1;
        }
        SherpaKwsConfig cfg = pick.cfg;
        cfg.keywords_threshold = opt.kws_threshold;
        cfg.keywords_score = opt.kws_score;
        auto built = ai::make_sherpa_kws(cfg);
        if (!built) {
            std::fprintf(stderr, "doll-ai: sherpa KWS unavailable（检查 --kws-dir / "
                                 "keywords / 动态库）\n");
            return 1;
        }
        kws = *built;
        doll::trace::markf("ai", "kws_ready", doll::trace::now_ns(), t_boot, "engine=real");
    }

    auto net = net::open_client(*dispatcher, *timer, *ipc);

    AiDeps deps;
    deps.asr = asr;
    deps.tts = tts;
    deps.kws = kws;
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
