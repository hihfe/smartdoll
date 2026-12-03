// ===== net_main.cc：03 网络子进程入口（HTTP 客户端 + 可选 mock SSE） =====
// 装配：01+02+04 → net::create → serve → join hub（role=net）→ 事件循环。
// --mock：不建 TCP；对 send_http 回脚本 SSE，供 --engine mock / 无 LLM URL 的 e2e 使用。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <nlohmann/json.hpp>

#include "child_link.h"
#include "disp.h"
#include "ipc.h"
#include "net.h"
#include "net_internal.h"
#include "tmr.h"
#include "trace.h"

namespace {

void print_usage() {
    std::fprintf(stderr,
                 "usage: doll-net --sock <uds> [--mock] [--reply <text>] [--listen <port>] [--help]\n");
}

struct Options {
    std::string sock;
    bool        mock = false;
    std::string reply = "你好，我是小希。";
    uint16_t    listen_port = 0;
};

bool parse_args(int argc, char** argv, Options& opt) {
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "--sock") == 0 && i + 1 < argc) {
            opt.sock = argv[++i];
        } else if (std::strcmp(arg, "--mock") == 0) {
            opt.mock = true;
        } else if (std::strcmp(arg, "--reply") == 0 && i + 1 < argc) {
            opt.reply = argv[++i];
        } else if (std::strcmp(arg, "--listen") == 0 && i + 1 < argc) {
            char* end = nullptr;
            const unsigned long port = std::strtoul(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || port > 65535) return false;
            opt.listen_port = uint16_t(port);
        } else if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
            print_usage();
            std::exit(0);
        } else {
            std::fprintf(stderr, "doll-net: unknown argument %s\n", arg);
            return false;
        }
    }
    return !opt.sock.empty();
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parse_args(argc, argv, opt)) {
        print_usage();
        return 2;
    }
    const uint64_t t_boot = doll::trace::now_ns();

    auto dispatcher = disp::create();
    auto timer = tmr::create(*dispatcher);
    auto ipc = ipc::create(*dispatcher, *timer);
    auto net = net::create(*dispatcher, *timer, *ipc);
    if (opt.mock) net::set_mock(*net, opt.reply);
    net::serve(*net);

    const PeerId hub = doll::app::join_hub(*ipc, opt.sock, net::inbox(*net), "net");
    if (hub == 0) {
        std::fprintf(stderr, "doll-net: join hub failed (%s)\n", opt.sock.c_str());
        return 1;
    }
    net::bind_hub(*net, hub);   // 终端语音回程的 02 数据面对端

    PipeId terminal_events = kNoPipe;
    if (opt.listen_port != 0) {
        terminal_events = disp::open_pipe(*dispatcher, [&](const Event& ev) {
            const auto body = net::encode_net_event_envelope(ev, terminal_events);
            if (!body) return;
            auto envelope = nlohmann::json::parse(*body, nullptr, false);
            if (envelope.is_discarded()) return;
            envelope["dst"] = "dialog";   // 终端 201/202/203 经 hub 转 M2
            IpcMessage message{};
            message.body = envelope.dump();
            ipc::notify(*ipc, hub, std::move(message));
        });
        net::listen(*net, opt.listen_port, terminal_events);
    }
    doll::trace::markf("net", "ready", doll::trace::now_ns(), t_boot,
                       "mock=%d terminal_port=%u", opt.mock ? 1 : 0,
                       unsigned(opt.listen_port));

    disp::run(*dispatcher);
    net::stop(*net);
    ipc::stop(*ipc);
    return 0;
}
