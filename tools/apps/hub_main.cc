#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "disp.h"
#include "hub_relay.h"
#include "ipc.h"
#include "ipc_internal.h"
#include "log.h"
#include "relay.h"
#include "tmr.h"
#include "trace.h"

extern char** environ;

namespace {

struct Options {
    std::string sock;
    std::string in = "data/hello.wav";
    std::string out = "out/reply.wav";
    std::string pcm_in;
    std::string pcm_out;
    std::string engine = "mock";
    std::string reply = "你好，我是小希。";
    std::string asr_dir;
    std::string tts_dir;
    std::string llm_url;
    std::string llm_model;
    uint32_t turns = 2;
    uint32_t timeout_s = 120;
    uint16_t terminal_port = 0;
    uint32_t period_ms = 20;
    uint32_t capture_gap_ms = 5000;
    bool     wake = false;
    bool     wake_mock = false;
    bool     no_barge = false;
    std::string kws_dir;
    std::string kws_keywords;
    float    kws_threshold = 0.25f;
    float    kws_score = 1.0f;
    uint32_t kws_cooldown_ms = 1500;
    uint32_t wake_src = 1001;
};

struct ChildSlot {
    std::string bin;
    std::vector<std::string> args;
    std::optional<ipc::ShmRing> hub_to_child;
    std::optional<ipc::ShmRing> child_to_hub;
    pid_t pid = -1;
};

void print_usage() {
    std::fprintf(stderr,
                 "usage: doll-hub --in <wav> --out <wav> [--engine mock|real] "
                 "[--reply <text>] [--turns N] [--sock <uds>] [--timeout S]\n"
                 "               [--asr-dir <dir>] [--tts-dir <dir>] [--period-ms N]\n"
                 "               [--alsa] [--pcm-in <dev>] [--pcm-out <dev>] [--no-barge-in]\n"
                 "               [--llm-url <url>] [--llm-model <name>] [--terminal-port <port>]\n"
                 "               [--wake [--wake-mock]] [--kws-dir <dir>] [--kws-keywords <file>]\n"
                 "               [--kws-threshold <f>] [--kws-score <f>] [--kws-cooldown-ms N]\n"
                 "               [--wake-src N]\n"
                 "env:  DOLL_LLM_API_KEY（透传给 doll-ai；反代注入时可缺省）\n");
}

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
        const auto next = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "missing value for %s\n", name);
                return nullptr;
            }
            return argv[++i];
        };
        if (std::strcmp(arg, "--in") == 0) {
            const char* v = next(arg);
            if (!v) return false;
            opt.in = v;
        } else if (std::strcmp(arg, "--out") == 0) {
            const char* v = next(arg);
            if (!v) return false;
            opt.out = v;
        } else if (std::strcmp(arg, "--alsa") == 0) {
            opt.pcm_in = opt.pcm_in.empty() ? "default" : opt.pcm_in;
            opt.pcm_out = opt.pcm_out.empty() ? "default" : opt.pcm_out;
        } else if (std::strcmp(arg, "--pcm-in") == 0) {
            const char* v = next(arg);
            if (!v) return false;
            opt.pcm_in = v;
        } else if (std::strcmp(arg, "--pcm-out") == 0) {
            const char* v = next(arg);
            if (!v) return false;
            opt.pcm_out = v;
        } else if (std::strcmp(arg, "--engine") == 0) {
            const char* v = next(arg);
            if (!v) return false;
            opt.engine = v;
        } else if (std::strcmp(arg, "--reply") == 0) {
            const char* v = next(arg);
            if (!v) return false;
            opt.reply = v;
        } else if (std::strcmp(arg, "--asr-dir") == 0) {
            const char* v = next(arg);
            if (!v) return false;
            opt.asr_dir = v;
        } else if (std::strcmp(arg, "--tts-dir") == 0) {
            const char* v = next(arg);
            if (!v) return false;
            opt.tts_dir = v;
        } else if (std::strcmp(arg, "--llm-url") == 0) {
            const char* v = next(arg);
            if (!v) return false;
            opt.llm_url = v;
        } else if (std::strcmp(arg, "--llm-model") == 0) {
            const char* v = next(arg);
            if (!v) return false;
            opt.llm_model = v;
        } else if (std::strcmp(arg, "--terminal-port") == 0) {
            uint32_t port = 0;
            const char* v = next(arg);
            if (!v || !parse_u32(v, port) || port > 65535) return false;
            opt.terminal_port = uint16_t(port);
        } else if (std::strcmp(arg, "--sock") == 0) {
            const char* v = next(arg);
            if (!v) return false;
            opt.sock = v;
        } else if (std::strcmp(arg, "--turns") == 0) {
            const char* v = next(arg);
            if (!v || !parse_u32(v, opt.turns)) return false;
        } else if (std::strcmp(arg, "--timeout") == 0) {
            const char* v = next(arg);
            if (!v || !parse_u32(v, opt.timeout_s)) return false;
        } else if (std::strcmp(arg, "--period-ms") == 0) {
            const char* v = next(arg);
            if (!v || !parse_u32(v, opt.period_ms)) return false;
        } else if (std::strcmp(arg, "--capture-gap-ms") == 0) {
            const char* v = next(arg);
            if (!v || !parse_u32(v, opt.capture_gap_ms)) return false;
        } else if (std::strcmp(arg, "--wake") == 0) {
            opt.wake = true;
        } else if (std::strcmp(arg, "--no-barge-in") == 0) {
            opt.no_barge = true;
        } else if (std::strcmp(arg, "--wake-mock") == 0) {
            opt.wake = true;
            opt.wake_mock = true;
        } else if (std::strcmp(arg, "--kws-dir") == 0) {
            const char* v = next(arg);
            if (!v) return false;
            opt.kws_dir = v;
        } else if (std::strcmp(arg, "--kws-keywords") == 0) {
            const char* v = next(arg);
            if (!v) return false;
            opt.kws_keywords = v;
        } else if (std::strcmp(arg, "--kws-threshold") == 0) {
            const char* v = next(arg);
            if (!v || !parse_float(v, opt.kws_threshold)) return false;
        } else if (std::strcmp(arg, "--kws-score") == 0) {
            const char* v = next(arg);
            if (!v || !parse_float(v, opt.kws_score)) return false;
        } else if (std::strcmp(arg, "--kws-cooldown-ms") == 0) {
            const char* v = next(arg);
            if (!v || !parse_u32(v, opt.kws_cooldown_ms)) return false;
        } else if (std::strcmp(arg, "--wake-src") == 0) {
            const char* v = next(arg);
            if (!v || !parse_u32(v, opt.wake_src)) return false;
        } else if (std::strcmp(arg, "--once") == 0) {

        } else if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
            print_usage();
            std::exit(0);
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", arg);
            return false;
        }
    }
    return true;
}

std::string executable_dir() {
    char buffer[4096];
    const ssize_t size = ::readlink("/proc/self/exe", buffer, sizeof buffer - 1);
    if (size <= 0) return ".";
    buffer[size] = '\0';
    return std::filesystem::path(buffer).parent_path().string();
}

bool spawn_child(ChildSlot& child) {
    child.hub_to_child.emplace(ipc::kRingBytes);
    child.child_to_hub.emplace(ipc::kRingBytes);
    if (!child.hub_to_child->ok() || !child.child_to_hub->ok()) return false;

    const int sources[4] = {child.child_to_hub->memfd_fd(), child.child_to_hub->wake_fd(),
                            child.hub_to_child->memfd_fd(), child.hub_to_child->wake_fd()};
    int high[4] = {-1, -1, -1, -1};
    for (int i = 0; i < 4; ++i) {
        high[i] = ::fcntl(sources[i], F_DUPFD_CLOEXEC, 100);
        if (high[i] < 0) {
            for (int j = 0; j < i; ++j) ::close(high[j]);
            return false;
        }
    }

    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) {
        for (int fd : high) ::close(fd);
        return false;
    }
    for (int i = 0; i < 4; ++i)
        posix_spawn_file_actions_adddup2(&actions, high[i], 3 + i);

    std::vector<std::string> env_strings;
    for (char** item = environ; item != nullptr && *item != nullptr; ++item) {
        if (std::strncmp(*item, "DOLL_RING_", 10) == 0) continue;
        env_strings.emplace_back(*item);
    }
    env_strings.push_back("DOLL_RING_TX_MEMFD=3");
    env_strings.push_back("DOLL_RING_TX_EFD=4");
    env_strings.push_back("DOLL_RING_RX_MEMFD=5");
    env_strings.push_back("DOLL_RING_RX_EFD=6");
    std::vector<char*> envp;
    envp.reserve(env_strings.size() + 1);
    for (std::string& item : env_strings) envp.push_back(item.data());
    envp.push_back(nullptr);

    std::vector<char*> argv;
    argv.push_back(child.bin.data());
    for (std::string& arg : child.args) argv.push_back(arg.data());
    argv.push_back(nullptr);

    pid_t pid = -1;
    const int rc = ::posix_spawn(&pid, child.bin.c_str(), &actions, nullptr, argv.data(),
                                 envp.data());
    posix_spawn_file_actions_destroy(&actions);
    for (int fd : high) ::close(fd);
    if (rc != 0) {
        std::fprintf(stderr, "doll-hub: posix_spawn %s failed: %s\n", child.bin.c_str(),
                     std::strerror(rc));
        doll::log::markf("hub", "spawn_fail", "bin=%s rc=%d", child.bin.c_str(), rc);
        return false;
    }
    child.pid = pid;
    return true;
}

bool install_rings(Ipc& ipc_endpoint, doll::hub::Relay& relay, ChildSlot& child,
                   PeerId peer) {
    if (!child.hub_to_child || !child.child_to_hub) return false;
    const RingId tx =
        ipc::install_ring(ipc_endpoint, peer, ipc::RingDir::kTx,
                          std::move(*child.hub_to_child), relay.inbox(), false);
    child.hub_to_child.reset();
    if (tx == 0) return false;
    const RingId rx =
        ipc::install_ring(ipc_endpoint, peer, ipc::RingDir::kRx,
                          std::move(*child.child_to_hub), relay.inbox(), true);
    child.child_to_hub.reset();
    return rx != 0;
}

void terminate_children(std::map<uint8_t, ChildSlot>& children) {
    for (auto& [role, child] : children) {
        (void)role;
        if (child.pid > 0) (void)::kill(child.pid, SIGTERM);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    for (auto& [role, child] : children) {
        (void)role;
        if (child.pid <= 0) continue;
        bool reaped = false;
        while (std::chrono::steady_clock::now() < deadline) {
            int status = 0;
            const pid_t done = ::waitpid(child.pid, &status, WNOHANG);
            if (done == child.pid) {
                reaped = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!reaped) {
            (void)::kill(child.pid, SIGKILL);
            int status = 0;
            (void)::waitpid(child.pid, &status, 0);
        }
        child.pid = -1;
    }
}

}

int main(int argc, char** argv) {
    Options opt;
    if (!parse_args(argc, argv, opt)) {
        print_usage();
        return 2;
    }
    const uint64_t t_hub = doll::trace::now_ns();
    if (opt.turns == 0) opt.turns = 1;
    if (opt.sock.empty())
        opt.sock = "/tmp/doll-hub-" + std::to_string(::getpid()) + ".sock";
    if (const auto parent = std::filesystem::path(opt.out).parent_path(); !parent.empty())
        std::filesystem::create_directories(parent);

    auto dispatcher = disp::create();
    auto timer = tmr::create(*dispatcher);
    auto ipc = ipc::create(*dispatcher, *timer);
    doll::hub::Relay router(*dispatcher, *timer, *ipc);

    const std::string dir = executable_dir();
    const auto bin = [&](const char* env_name, const char* default_name) {
        if (const char* env = std::getenv(env_name)) return std::string(env);
        return (std::filesystem::path(dir) / default_name).string();
    };

    std::map<uint8_t, ChildSlot> children;
    std::vector<std::string> stio_args{
        "--sock", opt.sock, "--in", opt.in, "--out", opt.out, "--period-ms",
        std::to_string(opt.period_ms), "--gap-ms", std::to_string(opt.capture_gap_ms)};
    if (!opt.pcm_in.empty()) {
        stio_args.push_back("--pcm-in");
        stio_args.push_back(opt.pcm_in);
    }
    if (!opt.pcm_out.empty()) {
        stio_args.push_back("--pcm-out");
        stio_args.push_back(opt.pcm_out);
    }
    children[relay::kRoleStio] =
        ChildSlot{bin("DOLL_STIO_BIN", "doll-stio"), std::move(stio_args), std::nullopt,
                  std::nullopt, -1};
    std::vector<std::string> ai_args{"--sock", opt.sock, "--engine", opt.engine};
    if (!opt.asr_dir.empty()) {
        ai_args.push_back("--asr-dir");
        ai_args.push_back(opt.asr_dir);
    }
    if (!opt.tts_dir.empty()) {
        ai_args.push_back("--tts-dir");
        ai_args.push_back(opt.tts_dir);
    }
    if (!opt.llm_url.empty()) {
        ai_args.push_back("--llm-url");
        ai_args.push_back(opt.llm_url);
    }
    if (!opt.llm_model.empty()) {
        ai_args.push_back("--llm-model");
        ai_args.push_back(opt.llm_model);
    }
    if (opt.wake) ai_args.push_back("--wake");
    if (opt.wake_mock) ai_args.push_back("--wake-mock");
    if (!opt.kws_dir.empty()) {
        ai_args.push_back("--kws-dir");
        ai_args.push_back(opt.kws_dir);
    }
    if (!opt.kws_keywords.empty()) {
        ai_args.push_back("--kws-keywords");
        ai_args.push_back(opt.kws_keywords);
    }
    ai_args.push_back("--kws-threshold");
    ai_args.push_back(std::to_string(opt.kws_threshold));
    ai_args.push_back("--kws-score");
    ai_args.push_back(std::to_string(opt.kws_score));
    if (opt.llm_url.empty()) ai_args.push_back("--llm-mock");
    children[relay::kRoleAi] =
        ChildSlot{bin("DOLL_AI_BIN", "doll-ai"), ai_args, std::nullopt, std::nullopt, -1};

    std::vector<std::string> net_args{"--sock", opt.sock};
    if (opt.terminal_port != 0) {
        net_args.push_back("--listen");
        net_args.push_back(std::to_string(opt.terminal_port));
    }
    if (opt.llm_url.empty()) {
        net_args.push_back("--mock");
        net_args.push_back("--reply");
        net_args.push_back(opt.reply);
    }
    children[relay::kRoleNet] =
        ChildSlot{bin("DOLL_NET_BIN", "doll-net"), net_args, std::nullopt, std::nullopt, -1};
    std::vector<std::string> dlg_args{"--sock", opt.sock, "--turns",
                                      std::to_string(opt.turns), "--timeout-ms",
                                      std::to_string(opt.timeout_s * 1000u)};
    if (opt.no_barge) dlg_args.push_back("--no-barge-in");
    if (opt.wake) {
        dlg_args.push_back("--wake");
        if (!opt.kws_keywords.empty()) {
            dlg_args.push_back("--wake-keywords");
            dlg_args.push_back(opt.kws_keywords);
        }
        dlg_args.push_back("--wake-threshold");
        dlg_args.push_back(std::to_string(opt.kws_threshold));
        dlg_args.push_back("--wake-score");
        dlg_args.push_back(std::to_string(opt.kws_score));
        dlg_args.push_back("--wake-cooldown-ms");
        dlg_args.push_back(std::to_string(opt.kws_cooldown_ms));
        dlg_args.push_back("--wake-src");
        dlg_args.push_back(std::to_string(opt.wake_src));
    }
    children[relay::kRoleDlg] =
        ChildSlot{bin("DOLL_DLG_BIN", "doll-dialog"), dlg_args, std::nullopt, std::nullopt, -1};

    std::vector<std::string> txio_args{"--sock", opt.sock, "--mock-devices"};
    children[relay::kRoleTxio] =
        ChildSlot{bin("DOLL_TXIO_BIN", "doll-txio"), std::move(txio_args), std::nullopt,
                  std::nullopt, -1};

    std::vector<std::string> bionic_args{"--sock", opt.sock};
    children[relay::kRoleBionic] =
        ChildSlot{bin("DOLL_BIONIC_BIN", "doll-bionic"), std::move(bionic_args), std::nullopt,
                  std::nullopt, -1};

    ipc::listen(*ipc, opt.sock, router.inbox());
    router.set_bound_hook([&](uint8_t role, PeerId peer) {
        auto it = children.find(role);
        if (it == children.end()) return false;
        return install_rings(*ipc, router, it->second, peer);
    });

    bool spawned = true;
    for (auto& [role, child] : children) {
        (void)role;
        if (!spawn_child(child)) {
            spawned = false;
            break;
        }
    }
    if (!spawned) {
        std::fprintf(stderr, "doll-hub: failed to spawn child processes\n");
        doll::log::mark("hub", "spawn_fail");
        terminate_children(children);
        return 1;
    }

    std::atomic<bool> timed_out{false};
    std::thread monitor([&] {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(opt.timeout_s);
        while (!router.done() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (!router.done()) timed_out.store(true);
        disp::stop(*dispatcher);
    });

    disp::run(*dispatcher);
    monitor.join();
    terminate_children(children);
    ipc::stop(*ipc);
    ::unlink(opt.sock.c_str());

    if (timed_out.load()) {
        std::fprintf(stderr, "doll-hub: timed out after %u s\n", opt.timeout_s);
        doll::log::markf("hub", "exit", "code=3 timeout_s=%u", opt.timeout_s);
        doll::trace::markf("hub", "done", doll::trace::now_ns(), t_hub, "exit=3");
        return 3;
    }
    const int exit_code = router.exit_code();
    doll::log::markf("hub", "exit", "code=%d", exit_code);
    doll::trace::markf("hub", "done", doll::trace::now_ns(), t_hub, "exit=%d", exit_code);
    return exit_code;
}
