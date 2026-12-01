// ===== stio_main.cc：05 进程入口（WAV 壳） =====
// 连接 hub → 继承数据面环 → hello → 等 {"op":"start"} 挂采集/播放两条流。
// stop / SIGTERM / SIGINT 都汇到主线程：先停 worker，再关 02/01，WAV 头由壳析构回填。

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <nlohmann/json.hpp>

#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "disp.h"
#include "ipc.h"
#include "stio.h"
#include "tmr.h"
#include "audio/wav_pcm_shell.h"
#include "stio_events.h"

namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kSampleRate = 16000;
constexpr uint16_t kChannels = 1;
constexpr uint16_t kBits = 16;
constexpr int      kDefaultPeriodMs = 20;
constexpr int      kMinPeriodMs = 1;
constexpr int      kMaxPeriodMs = 1000;
constexpr int      kConnectTimeoutMs = 3000;

volatile sig_atomic_t g_sig_fd = -1;

extern "C" void on_signal(int) {
    const int saved = errno;
    const char byte = 1;
    if (g_sig_fd >= 0) (void)::write(int(g_sig_fd), &byte, 1);
    errno = saved;
}

struct Options {
    std::string sock;
    std::string in;
    std::string out;
    int period_ms = kDefaultPeriodMs;
    int gap_ms = 5000;                 // 采集回卷前的静音时长（demo 多轮）
};

struct Runtime {
    std::mutex mu;
    std::condition_variable cv;
    bool stop = false;
    int  code = 0;
    bool running = false;
    StreamIoPtr io;
    PipeId events = kNoPipe;
    PeerId hub = 0;
    Ipc*    ipc = nullptr;
    std::atomic<uint64_t> last_ack_ns{0};   // 411 观测限流：约 10 条/秒

    void request_stop(int exit_code) {   // 首个原因生效
        std::lock_guard lk(mu);
        if (!stop) {
            stop = true;
            code = exit_code;
        }
        cv.notify_all();
    }
};

int usage() {
    std::fprintf(stderr,
                 "usage: doll-stio --sock <uds> --in <wav> --out <wav> "
                 "[--period-ms <ms>] [--gap-ms <ms>]\n");
    return 2;
}

bool parse_args(int argc, char** argv, Options* out) {
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "--sock") == 0 && i + 1 < argc) {
            out->sock = argv[++i];
        } else if (std::strcmp(arg, "--in") == 0 && i + 1 < argc) {
            out->in = argv[++i];
        } else if (std::strcmp(arg, "--out") == 0 && i + 1 < argc) {
            out->out = argv[++i];
        } else if (std::strcmp(arg, "--period-ms") == 0 && i + 1 < argc) {
            errno = 0;
            char* end = nullptr;
            const long v = std::strtol(argv[++i], &end, 10);
            if (errno != 0 || end == argv[i] || *end != '\0') return false;
            out->period_ms = int(v < kMinPeriodMs ? kMinPeriodMs
                                                  : (v > kMaxPeriodMs ? kMaxPeriodMs : v));
        } else if (std::strcmp(arg, "--gap-ms") == 0 && i + 1 < argc) {
            errno = 0;
            char* end = nullptr;
            const long v = std::strtol(argv[++i], &end, 10);
            if (errno != 0 || end == argv[i] || *end != '\0' || v < 0 || v > 60000) return false;
            out->gap_ms = int(v);
        } else {
            return false;
        }
    }
    return !out->sock.empty() && !out->in.empty() && !out->out.empty();
}

bool env_fd(const char* name, int* out) {
    const char* value = std::getenv(name);
    if (!value || *value == '\0') return false;
    errno = 0;
    char* end = nullptr;
    const long v = std::strtol(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || v < 0 || v > INT_MAX) return false;
    *out = int(v);
    return true;
}

uint32_t period_frames_of(int period_ms) {
    return uint32_t(uint64_t(kSampleRate) * uint64_t(period_ms) / 1000u);
}

AudioFormat stream_format(uint32_t period_frames) {
    return AudioFormat{kSampleRate, kChannels, kBits, period_frames};
}

void handle_notify(Runtime& rt, const Event& ev, const std::string& in_path,
                   const std::string& out_path, uint32_t period_frames, uint32_t gap_ms) {
    const auto* view = std::any_cast<IpcMessageView>(&ev.payload);
    if (!view) return;

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(view->body);
    } catch (...) {
        return;   // 非法 JSON：不是 05 的控制消息
    }
    const std::string op = body.value("op", std::string{});

    if (op == "stop") {
        rt.request_stop(0);
        return;
    }
    if (op != "start") return;

    bool failed = false;
    {
        std::lock_guard lk(rt.mu);
        if (rt.running || rt.stop) return;

        auto factory = doll::audio::make_wav_factory(in_path, out_path, gap_ms);
        const AudioFormat fmt = stream_format(period_frames);
        const StreamSpec capture{kCapture, in_path, fmt};
        const StreamSpec playback{kPlayback, out_path, fmt};

        const DeviceId cap = stio::attach(*rt.io, capture, rt.events, rt.hub, factory);
        const DeviceId play = stio::attach(*rt.io, playback, rt.events, rt.hub, factory);
        const bool attached = cap != 0 && play != 0;
        const bool started = attached && stio::start(*rt.io, cap) && stio::start(*rt.io, play);
        rt.running = true;
        if (!started) {
            rt.stop = true;
            if (rt.code == 0) rt.code = 1;
            failed = true;
        }
    }
    if (failed) {
        std::fprintf(stderr, "doll-stio: attach/start failed\n");
        rt.cv.notify_all();
    }
}

void on_event(Runtime& rt, const Event& ev, const std::string& in_path,
              const std::string& out_path, uint32_t period_frames, uint32_t gap_ms) {
    if (ev.type == kTypeIpcNotify) {
        handle_notify(rt, ev, in_path, out_path, period_frames, gap_ms);
        return;
    }
    if (ev.type == kTypeIpcBroken) {
        rt.request_stop(1);
        return;
    }
    if (ev.type == kTypeAudioPlayed) {   // 411 高频：限流后送观测
        const uint64_t last = rt.last_ack_ns.load(std::memory_order_relaxed);
        if (ev.ts_ns - last < 100'000'000ull) return;
        rt.last_ack_ns.store(ev.ts_ns, std::memory_order_relaxed);
    }
    if (auto body = doll::app::encode_stio_event(ev);
        body && rt.ipc != nullptr && rt.hub != 0) {
        IpcMessage message{};
        message.body = std::move(*body);
        ipc::notify(*rt.ipc, rt.hub, std::move(message));
    }
}

bool install_signal_pipe(int fds[2]) {
    if (::pipe2(fds, O_CLOEXEC) != 0) return false;
    g_sig_fd = fds[1];

    struct sigaction sa{};
    sa.sa_handler = &on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    return ::sigaction(SIGTERM, &sa, nullptr) == 0 &&
           ::sigaction(SIGINT, &sa, nullptr) == 0;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parse_args(argc, argv, &opt)) return usage();

    int sig_fds[2] = {-1, -1};
    if (!install_signal_pipe(sig_fds)) {
        std::fprintf(stderr, "doll-stio: signal pipe setup failed\n");
        return 1;
    }

    Runtime rt;   // 先于 dispatcher 声明：线程池收尾时消费者仍可安全访问
    DispatcherPtr dispatcher = disp::create();
    TimerPtr timer = tmr::create(*dispatcher);
    IpcPtr ipc_ep = ipc::create(*dispatcher, *timer);

    rt.io = stio::create(*dispatcher, *ipc_ep);
    const uint32_t period_frames = period_frames_of(opt.period_ms);
    rt.events = disp::open_pipe(*dispatcher, [&rt, in = opt.in, out = opt.out, period_frames,
                                              gap_ms = uint32_t(opt.gap_ms)](const Event& ev) {
        on_event(rt, ev, in, out, period_frames, gap_ms);
    });

    PeerId hub = 0;
    const auto connect_deadline = Clock::now() + std::chrono::milliseconds(kConnectTimeoutMs);
    while (hub == 0 && Clock::now() < connect_deadline) {
        hub = ipc::connect(*ipc_ep, opt.sock, rt.events);
        if (hub == 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (hub == 0) {
        std::fprintf(stderr, "doll-stio: connect %s failed\n", opt.sock.c_str());
        std::fflush(stderr);
        ::close(sig_fds[0]);
        ::close(sig_fds[1]);
        g_sig_fd = -1;
        return 1;
    }
    rt.hub = hub;
    rt.ipc = ipc_ep.get();

    int tx_memfd = -1, tx_efd = -1, rx_memfd = -1, rx_efd = -1;
    if (!env_fd("DOLL_RING_TX_MEMFD", &tx_memfd) || !env_fd("DOLL_RING_TX_EFD", &tx_efd) ||
        !env_fd("DOLL_RING_RX_MEMFD", &rx_memfd) || !env_fd("DOLL_RING_RX_EFD", &rx_efd)) {
        std::fprintf(stderr, "doll-stio: missing DOLL_RING_* fds\n");
        return 1;
    }
    if (!ipc::adopt_data_rings(*ipc_ep, hub, tx_memfd, tx_efd, rx_memfd, rx_efd)) {
        std::fprintf(stderr, "doll-stio: adopt_data_rings failed\n");
        return 1;
    }

    IpcMessage hello{};
    hello.body = R"({"hello":"stio"})";
    ipc::notify(*ipc_ep, hub, hello);

    std::atomic<bool> signal_quit{false};
    std::thread signal_thread([&rt, &signal_quit, fd = sig_fds[0]] {
        char byte = 0;
        while (::read(fd, &byte, 1) > 0) {
            if (signal_quit.load(std::memory_order_acquire)) break;
            rt.request_stop(0);
        }
    });

    std::thread loop([&dispatcher] { disp::run(*dispatcher); });

    int exit_code = 0;
    {
        std::unique_lock lk(rt.mu);
        rt.cv.wait(lk, [&rt] { return rt.stop; });
        exit_code = rt.code;
    }

    stio::stop(*rt.io);   // 先停 worker：其读写依赖 02/01
    ipc::stop(*ipc_ep);
    disp::stop(*dispatcher);
    loop.join();

    signal_quit.store(true, std::memory_order_release);
    const char wake = 1;
    (void)::write(sig_fds[1], &wake, 1);
    signal_thread.join();
    g_sig_fd = -1;
    ::close(sig_fds[0]);
    ::close(sig_fds[1]);

    return exit_code;
}
