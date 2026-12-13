// ===== dialog_main.cc：biz-dialog 子进程入口 =====
// connect hub → adopt rings → 装配 06 客户端桩 → begin → 等 N 轮 → 收尾。
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "ai.h"
#include "child_link.h"
#include "disp.h"
#include "dlg.h"
#include "dlg_internal.h"
#include "ipc.h"
#include "tmr.h"
#include "trace.h"

namespace {

struct Options {
    std::string sock;
    uint32_t turns = 2;
    uint32_t timeout_ms = 60'000;
    bool     wake = false;
    bool     no_barge = false;
    uint32_t wake_src = 1001;
    std::string wake_keywords;
    float    wake_threshold = 0.25f;
    float    wake_score = 1.0f;
    uint32_t wake_cooldown_ms = 1500;
};

struct Tally {
    std::mutex mu;
    std::condition_variable cv;
    size_t turns = 0;
    bool idle = false;
};

bool parse_u32(const char* text, uint32_t& out) {
    if (text == nullptr || *text == '\0') return false;
    char* end = nullptr;
    const unsigned long value = std::strtoul(text, &end, 10);
    if (end == text || *end != '\0') return false;
    out = uint32_t(value);
    return true;
}

bool parse_float(const char* text, float& out) {
    if (text == nullptr || *text == '\0') return false;
    char* end = nullptr;
    const float value = std::strtof(text, &end);
    if (end == text || *end != '\0') return false;
    out = value;
    return true;
}

bool parse_args(int argc, char** argv, Options& opt) {
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "--sock") == 0 && i + 1 < argc) {
            opt.sock = argv[++i];
        } else if (std::strcmp(arg, "--turns") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[++i], opt.turns)) return false;
        } else if (std::strcmp(arg, "--timeout-ms") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[++i], opt.timeout_ms)) return false;
        } else if (std::strcmp(arg, "--wake") == 0) {
            opt.wake = true;
        } else if (std::strcmp(arg, "--no-barge-in") == 0) {
            opt.no_barge = true;
        } else if (std::strcmp(arg, "--wake-keywords") == 0 && i + 1 < argc) {
            opt.wake_keywords = argv[++i];
        } else if (std::strcmp(arg, "--wake-src") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[++i], opt.wake_src)) return false;
        } else if (std::strcmp(arg, "--wake-threshold") == 0 && i + 1 < argc) {
            if (!parse_float(argv[++i], opt.wake_threshold)) return false;
        } else if (std::strcmp(arg, "--wake-score") == 0 && i + 1 < argc) {
            if (!parse_float(argv[++i], opt.wake_score)) return false;
        } else if (std::strcmp(arg, "--wake-cooldown-ms") == 0 && i + 1 < argc) {
            if (!parse_u32(argv[++i], opt.wake_cooldown_ms)) return false;
        } else {
            std::fprintf(stderr, "doll-dialog: unknown argument %s\n", arg);
            return false;
        }
    }
    return !opt.sock.empty() && opt.turns > 0;
}

DialogSpec make_spec(const Options& opt);
Route make_route();

DialogSpec make_spec(const Options& opt) {
    DialogSpec spec;
    spec.persona = "小希";
    spec.max_history = 8;
    spec.llm_first_ns = 20'000'000'000ull;
    spec.idle_ns = 60'000'000'000ull;
    spec.watch_ns = 5'000'000'000ull;
    spec.sentence_max = 60;
    spec.barge_in = !opt.no_barge;
    if (opt.wake) {
        spec.wake_src = opt.wake_src;
        spec.wake_keywords = opt.wake_keywords;
        if (spec.wake_keywords.empty() && spec.wake_keywords_buf.empty())
            spec.wake_keywords_buf = "x :x";   // mock/占位；真机路径由 --wake-keywords 给出
        spec.wake_threshold = opt.wake_threshold;
        spec.wake_score = opt.wake_score;
        spec.wake_cooldown_ms = opt.wake_cooldown_ms;
        spec.wake_route = make_route();
    }
    return spec;
}

Route make_route() {
    Route route;
    route.kind = kRouteLocal;
    route.mic = 7;
    route.spk = 7;
    route.fmt = AudioFormat{16000, 1, 16, 320};
    return route;
}

void notify_stio(Ipc& ipc, PeerId hub, const char* op) {
    if (hub == 0) return;
    IpcMessage message{};
    message.body = std::string(R"({"op":")") + op + R"(","dst":"stio"})";
    ipc::notify(ipc, hub, std::move(message));
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parse_args(argc, argv, opt)) return 2;

    auto dispatcher = disp::create();
    auto timer = tmr::create(*dispatcher);
    auto ipc = ipc::create(*dispatcher, *timer);

    Tally tally;
    const PipeId obs = disp::open_pipe(*dispatcher, [&](const Event& ev) {
        if (ev.type != kTypeDlgTurnEnd) return;
        {
            std::lock_guard lk(tally.mu);
            ++tally.turns;
        }
        if (doll::trace::enabled()) {
            const auto turn = std::any_cast<Turn>(ev.payload);
            std::fprintf(stderr, "[dialog] turn %u status=%d heard=%s reply=%s\n",
                         turn.turn_seq, turn.status, turn.heard.c_str(), turn.reply.c_str());
        }
        tally.cv.notify_all();
    });

    auto dialog = dlg::create(*dispatcher, *timer, *ipc, make_spec(opt), obs);
    auto ai = ai::open_client(*dispatcher, *timer, *ipc, dlg::inbox(*dialog));

    PeerId hub = 0;
    hub = doll::app::join_hub(*ipc, opt.sock, ai::inbox(*ai), "dialog", [&](PeerId peer) {
        ai::bind_hub(*ai, peer);
        dlg::bind_hub(*dialog, peer);
    });
    if (hub == 0) {
        std::fprintf(stderr, "doll-dialog: join hub failed (%s)\n", opt.sock.c_str());
        return 1;
    }
    dlg::bind_ai(*dialog, *ai);

    std::thread loop([&] { disp::run(*dispatcher); });

    SessionId session = 0;
    if (opt.wake) {
        if (!dlg::start_wake(*dialog)) {
            std::fprintf(stderr, "doll-dialog: start_wake failed\n");
            dlg::stop(*dialog);
            ai::stop(*ai);
            disp::stop(*dispatcher);
            loop.join();
            return 1;
        }
    } else {
        session = dlg::begin(*dialog, make_route());
        if (session == 0) {
            std::fprintf(stderr, "doll-dialog: begin failed\n");
            disp::stop(*dispatcher);
            loop.join();
            return 1;
        }
        if (doll::trace::enabled())
            std::fprintf(stderr, "[dialog] begin session=%llu\n", (unsigned long long)session);
    }

    // 异步桩：等建流回执后再放 05 采集，避免开头音频被丢。
    // 真机模型首次加载可能较慢；等待上限可由环境变量放大（默认 60s）。
    uint32_t ready_timeout_ms = 60'000;
    if (const char* env = std::getenv("DOLL_DLG_READY_TIMEOUT_MS")) {
        const auto value = std::strtoul(env, nullptr, 10);
        if (value > 0) ready_timeout_ms = static_cast<uint32_t>(value);
    }
    const auto ready_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(ready_timeout_ms);
    bool asr_ready = false;
    while (std::chrono::steady_clock::now() < ready_deadline) {
        if (opt.wake) {
            if (dlg::wake_ready(*dialog)) {
                asr_ready = true;
                break;
            }
        } else {
            const auto info = dlg::info(*dialog, session);
            if (info && info->asr_ready) {
                asr_ready = true;
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!asr_ready) {
        std::fprintf(stderr, "doll-dialog: %s not ready\n", opt.wake ? "wake" : "asr_open");
        dlg::stop(*dialog);
        ai::stop(*ai);
        disp::stop(*dispatcher);
        loop.join();
        return 1;
    }
    notify_stio(*ipc, hub, "start");

    bool completed = false;
    {
        std::unique_lock lk(tally.mu);
        tally.cv.wait_for(lk, std::chrono::milliseconds(opt.timeout_ms),
                          [&] { return tally.turns >= opt.turns || tally.idle; });
        completed = tally.turns >= opt.turns;
    }

    if (completed) {
        // 真 LLM 回复会被切成多句串行合成；等 TTS 队列排空再收尾，不能只等 10s。
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (std::chrono::steady_clock::now() < deadline) {
            if (!dlg::busy(*dialog)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        // TTS 队列空只代表 PCM 已上环；411 回执静默后才停 05，避免尾音被截。
        const auto drain_start = std::chrono::steady_clock::now();
        const auto drain_deadline = drain_start + std::chrono::seconds(10);
        auto last_acks = dlg::playback_acks(*dialog);
        auto last_progress = drain_start;
        while (std::chrono::steady_clock::now() < drain_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            const auto now = std::chrono::steady_clock::now();
            const auto acks = dlg::playback_acks(*dialog);
            if (acks != last_acks) {
                last_acks = acks;
                last_progress = now;
            } else if (now - last_progress > std::chrono::milliseconds(500)) {
                break;
            }
        }
    }

    notify_stio(*ipc, hub, "stop");
    std::this_thread::sleep_for(std::chrono::milliseconds(250));   // 等 05 落 WAV 头

    IpcMessage bye{};
    bye.body = completed ? R"({"op":"bye","ok":true})" : R"({"op":"bye","ok":false})";
    ipc::notify(*ipc, hub, std::move(bye));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    if (!opt.wake) dlg::end(*dialog, session, int32_t(DlgErr::kOk));
    dlg::stop(*dialog);
    ai::stop(*ai);
    disp::stop(*dispatcher);
    loop.join();
    disp::close_pipe(*dispatcher, obs);
    ipc::stop(*ipc);
    return completed ? 0 : 1;
}
