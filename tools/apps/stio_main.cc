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
#include <alsa/asoundlib.h>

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

#include "alsa_config.h"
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
    std::string pcm_in;
    std::string pcm_out;
    int period_ms = kDefaultPeriodMs;
    int gap_ms = 5000;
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
    std::atomic<uint64_t> last_ack_ns{0};

    void request_stop(int exit_code) {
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
                 "usage: doll-stio --sock <uds> "
                 "(--in <wav> --out <wav> | --alsa | --pcm-in <dev> | --pcm-out <dev>) "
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
        } else if (std::strcmp(arg, "--alsa") == 0) {
            out->pcm_in = out->pcm_in.empty() ? "default" : out->pcm_in;
            out->pcm_out = out->pcm_out.empty() ? "default" : out->pcm_out;
        } else if (std::strcmp(arg, "--pcm-in") == 0 && i + 1 < argc) {
            out->pcm_in = argv[++i];
        } else if (std::strcmp(arg, "--pcm-out") == 0 && i + 1 < argc) {
            out->pcm_out = argv[++i];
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
    if (out->sock.empty()) return false;
    if (out->pcm_in.empty() && out->in.empty()) return false;
    if (out->pcm_out.empty() && out->out.empty()) return false;
    return true;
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

const char* env_or(const char* name, const char* fallback) {
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0' ? value : fallback;
}

snd_mixer_t* open_mixer(const char* card) {
    snd_mixer_t* mixer = nullptr;
    if (snd_mixer_open(&mixer, 0) < 0) return nullptr;
    if (snd_mixer_attach(mixer, card) != 0 ||
        snd_mixer_selem_register(mixer, nullptr, nullptr) != 0 ||
        snd_mixer_load(mixer) != 0) {
        snd_mixer_close(mixer);
        return nullptr;
    }
    return mixer;
}

snd_mixer_elem_t* find_mixer_selem(snd_mixer_t* mixer, const char* control) {
    snd_mixer_selem_id_t* id = nullptr;
    snd_mixer_selem_id_alloca(&id);
    snd_mixer_selem_id_set_name(id, control);
    snd_mixer_selem_id_set_index(id, 0);
    return snd_mixer_find_selem(mixer, id);
}

bool maximize_playback(snd_mixer_elem_t* elem) {
    bool is_applied = false;
    if (snd_mixer_selem_has_playback_volume(elem)) {
        long min = 0;
        long max = 0;
        if (snd_mixer_selem_get_playback_volume_range(elem, &min, &max) == 0)
            is_applied = snd_mixer_selem_set_playback_volume_all(elem, max) == 0;
    }
    if (snd_mixer_selem_has_playback_switch(elem) &&
        snd_mixer_selem_set_playback_switch_all(elem, 1) == 0)
        is_applied = true;
    return is_applied;
}

bool maximize_capture(snd_mixer_elem_t* elem) {
    bool is_applied = false;
    if (snd_mixer_selem_has_capture_volume(elem)) {
        long min = 0;
        long max = 0;
        if (snd_mixer_selem_get_capture_volume_range(elem, &min, &max) == 0)
            is_applied = snd_mixer_selem_set_capture_volume_all(elem, max) == 0;
    }
    if (snd_mixer_selem_has_capture_switch(elem) &&
        snd_mixer_selem_set_capture_switch_all(elem, 1) == 0)
        is_applied = true;
    return is_applied;
}

bool set_mixer_enum(const char* card, const char* control, const char* value) {
    snd_mixer_t* mixer = open_mixer(card);
    if (!mixer) return false;
    bool is_applied = false;
    if (snd_mixer_elem_t* elem = find_mixer_selem(mixer, control)) {
        int chosen = -1;
        const int count = snd_mixer_selem_get_enum_items(elem);
        for (int i = 0; i < count; ++i) {
            char item[64] = {};
            if (snd_mixer_selem_get_enum_item_name(elem, unsigned(i), sizeof(item), item) == 0 &&
                std::strcmp(item, value) == 0) {
                chosen = i;
                break;
            }
        }
        if (chosen >= 0) {
            is_applied = snd_mixer_selem_set_enum_item(elem, SND_MIXER_SCHN_FRONT_LEFT,
                                                       unsigned(chosen)) == 0;
        }
    }
    snd_mixer_close(mixer);
    return is_applied;
}

bool set_mixer_playback_max(const char* card, const char* control) {
    snd_mixer_t* mixer = open_mixer(card);
    if (!mixer) return false;
    bool is_applied = false;
    if (snd_mixer_elem_t* elem = find_mixer_selem(mixer, control))
        is_applied = maximize_playback(elem);
    snd_mixer_close(mixer);
    return is_applied;
}

bool apply_mixer_playback_max(const char* card) {
    const char* configured = std::getenv("DOLL_ALSA_PLAYBACK_CONTROL");
    if (configured != nullptr && *configured != '\0')
        return set_mixer_playback_max(card, configured);
    for (const char* control : {"Master", "PCM", "Speaker", "Headphone"})
        if (set_mixer_playback_max(card, control)) return true;
    return false;
}

bool set_mixer_capture_max(const char* card, const char* control) {
    snd_mixer_t* mixer = open_mixer(card);
    if (!mixer) return false;
    bool is_applied = false;
    if (snd_mixer_elem_t* elem = find_mixer_selem(mixer, control))
        is_applied = maximize_capture(elem);
    snd_mixer_close(mixer);
    return is_applied;
}

bool apply_mixer_capture_max(const char* card) {
    const char* configured = std::getenv("DOLL_ALSA_CAPTURE_CONTROL");
    if (configured != nullptr && *configured != '\0')
        return set_mixer_capture_max(card, configured);
    for (const char* control : {"Mic", "Capture", "Mic Capture", "Digital Capture"})
        if (set_mixer_capture_max(card, control)) return true;
    return false;
}

bool is_virtual_pcm(const std::string& pcm) {
    return pcm.starts_with("file:") || pcm == "null";
}

std::string resolve_mixer_card(const std::string& requested_card) {
    constexpr std::string_view kCardPrefix = "CARD=";
    const char* card_name = requested_card.c_str();
    if (requested_card.starts_with(kCardPrefix)) card_name += kCardPrefix.size();
    else if (requested_card.starts_with("hw:")) return requested_card;
    const int index = snd_card_get_index(card_name);
    return index >= 0 ? "hw:" + std::to_string(index) : std::string{};
}

std::string resolve_setup_card(const Options& opt) {
    const bool needs_playback = !opt.pcm_out.empty() && !is_virtual_pcm(opt.pcm_out);
    const bool needs_capture = !opt.pcm_in.empty() && !is_virtual_pcm(opt.pcm_in);
    std::string card = env_or("DOLL_ALSA_CARD", "");
    if (card.empty()) {
        if (!needs_playback && !needs_capture) return {};
        const std::string& pcm = needs_playback ? opt.pcm_out : opt.pcm_in;
        card = doll::app::alsa_control_device(pcm, "hw:0");
    }
    return resolve_mixer_card(card);
}

void apply_mixer_profile(const std::string& card, const Options& opt) {
    if (!opt.pcm_out.empty() && !is_virtual_pcm(opt.pcm_out)) {
        (void)set_mixer_enum(card.c_str(), "Playback Path",
                             env_or("DOLL_ALSA_PLAYBACK_PATH", "HP"));
        (void)apply_mixer_playback_max(card.c_str());
    }
    if (!opt.pcm_in.empty() && !is_virtual_pcm(opt.pcm_in)) {
        const char* capture_path = std::getenv("DOLL_ALSA_CAPTURE_PATH");
        if (capture_path == nullptr || *capture_path != '\0') {
            const char* path = capture_path != nullptr ? capture_path : "Main Mic";
            (void)set_mixer_enum(card.c_str(), "Capture MIC Path", path);
        }
        (void)apply_mixer_capture_max(card.c_str());
    }
}

void setup_alsa_mixer(const Options& opt) {
    const std::string card = resolve_setup_card(opt);
    if (!card.empty()) apply_mixer_profile(card, opt);
}

void handle_notify(Runtime& rt, const Event& ev, const Options& opt,
                   uint32_t period_frames) {
    const auto* view = std::any_cast<IpcMessageView>(&ev.payload);
    if (!view) return;

    nlohmann::json body;
    try {
        body = nlohmann::json::parse(view->body);
    } catch (...) {
        return;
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

        setup_alsa_mixer(opt);
        auto wav_factory =
            doll::audio::make_wav_factory(opt.in, opt.out, uint32_t(opt.gap_ms));
        auto alsa_factory = stio::default_pcm_factory();
        PcmFactory factory = [wav_factory, alsa_factory, &opt](const StreamSpec& spec) {
            const bool use_alsa =
                spec.dir == kCapture ? !opt.pcm_in.empty() : !opt.pcm_out.empty();
            return use_alsa ? alsa_factory(spec) : wav_factory(spec);
        };
        const AudioFormat fmt = stream_format(period_frames);
        const std::string capture_pcm = opt.pcm_in.empty() ? opt.in : opt.pcm_in;
        const std::string playback_pcm = opt.pcm_out.empty() ? opt.out : opt.pcm_out;
        const StreamSpec capture{kCapture, capture_pcm, fmt};
        const StreamSpec playback{kPlayback, playback_pcm, fmt};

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

void on_event(Runtime& rt, const Event& ev, const Options& opt, uint32_t period_frames) {
    if (ev.type == kTypeIpcNotify) {
        handle_notify(rt, ev, opt, period_frames);
        return;
    }
    if (ev.type == kTypeIpcBroken) {
        rt.request_stop(1);
        return;
    }
    if (ev.type == kTypeAudioPlayed) {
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

}

int main(int argc, char** argv) {
    Options opt;
    if (!parse_args(argc, argv, &opt)) return usage();

    int sig_fds[2] = {-1, -1};
    if (!install_signal_pipe(sig_fds)) {
        std::fprintf(stderr, "doll-stio: signal pipe setup failed\n");
        return 1;
    }

    Runtime rt;
    DispatcherPtr dispatcher = disp::create();
    TimerPtr timer = tmr::create(*dispatcher);
    IpcPtr ipc_ep = ipc::create(*dispatcher, *timer);

    rt.io = stio::create(*dispatcher, *ipc_ep);
    const uint32_t period_frames = period_frames_of(opt.period_ms);
    rt.events = disp::open_pipe(*dispatcher, [&rt, &opt, period_frames](const Event& ev) {
        on_event(rt, ev, opt, period_frames);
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

    stio::stop(*rt.io);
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
