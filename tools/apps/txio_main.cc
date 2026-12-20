#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "child_link.h"
#include "disp.h"
#include "ipc.h"
#include "mock_devices.h"
#include "tmr.h"
#include "trace.h"
#include "txio.h"

namespace {

struct Options {
    std::string sock;
    bool mock_devices = false;
};

void print_usage() {
    std::fprintf(stderr, "usage: doll-txio --sock <uds> [--mock-devices] [--help]\n");
}

bool parse_args(int argc, char** argv, Options& opt) {
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "--sock") == 0 && i + 1 < argc) {
            opt.sock = argv[++i];
        } else if (std::strcmp(arg, "--mock-devices") == 0) {
            opt.mock_devices = true;
        } else if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
            print_usage();
            std::exit(0);
        } else {
            std::fprintf(stderr, "doll-txio: unknown argument %s\n", arg);
            return false;
        }
    }
    return !opt.sock.empty();
}

}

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
    auto txn = txio::create(*dispatcher, *timer, *ipc);
    const PipeId events = disp::open_pipe(*dispatcher, [](const Event&) {});

    size_t attached = 0;
    if (opt.mock_devices) {
        const DeviceFactory factory = doll::app::make_mock_device_factory();
        if (txio::attach(*txn, DeviceSpec{kTransaction, kI2c, "mock:temp", 0x48, 0}, events,
                         factory) != 0)
            ++attached;
        if (txio::attach(*txn, DeviceSpec{kEvent, kGpio, "mock:touch", 1, 0}, events,
                         factory) != 0)
            ++attached;
    }

    const PeerId hub = doll::app::join_hub(*ipc, opt.sock, events, "txio");
    if (hub == 0) {
        std::fprintf(stderr, "doll-txio: join hub failed (%s)\n", opt.sock.c_str());
        return 1;
    }
    doll::trace::markf("txio", "ready", doll::trace::now_ns(), t_boot, "devices=%zu", attached);

    disp::run(*dispatcher);
    txio::stop(*txn);
    ipc::stop(*ipc);
    return 0;
}
