#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "bio.h"
#include "bio_internal.h"
#include "bionic.h"
#include "child_link.h"
#include "disp.h"
#include "ipc.h"
#include "mock_devices.h"
#include "motor.h"
#include "tmr.h"
#include "trace.h"
#include "txio.h"

namespace {

struct Options {
    std::string sock;
};

void print_usage() {
    std::fprintf(stderr, "usage: doll-bionic --sock <uds> [--help]\n");
}

bool parse_args(int argc, char** argv, Options& opt) {
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "--sock") == 0 && i + 1 < argc) {
            opt.sock = argv[++i];
        } else if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
            print_usage();
            std::exit(0);
        } else {
            std::fprintf(stderr, "doll-bionic: unknown argument %s\n", arg);
            return false;
        }
    }
    return !opt.sock.empty();
}

struct MockDeviceRow {
    DeviceId BioDevices::*slot;
    DeviceSpec spec;
};

const MockDeviceRow kMockDeviceRows[] = {
    {&BioDevices::touch,  DeviceSpec{kEvent, kI2c, "mock:touch", 0x5B, 0}},
    {&BioDevices::breath, DeviceSpec{kTransaction, kI2c, "mock:breath", 0x50, 0}},
    {&BioDevices::temp,   DeviceSpec{kTransaction, kI2c, "mock:temp", 0x48, 0}},
    {&BioDevices::heater, DeviceSpec{kTransaction, kI2c, "mock:heater", 0x49, 0}},
    {&BioDevices::motion, DeviceSpec{kTransaction, kI2c, "mock:motion", 0x51, 0}},
    {&BioDevices::heart,  DeviceSpec{kTransaction, kI2c, "mock:heart", 0x5A, 0}},
};

const char* configured_heart_i2c() {
    const char* path = std::getenv("DOLL_HEART_I2C");
    return path != nullptr && path[0] != '\0' ? path : nullptr;
}

bool attach_devices(Bio& bio_service, TxnIo& txn, PipeId events, BioDevices& ids) {
    const DeviceFactory mock_factory = doll::app::make_mock_device_factory();
    const char* heart_i2c = configured_heart_i2c();
    const bool use_heart_driver = heart_i2c != nullptr;
    const DeviceFactory heart_factory =
        use_heart_driver ? motor::drv2605l_factory() : mock_factory;
    bool all_attached = true;
    for (const MockDeviceRow& row : kMockDeviceRows) {
        const bool is_heart = row.slot == &BioDevices::heart;
        const DeviceSpec spec =
            is_heart && use_heart_driver ? motor::drv2605l_spec(heart_i2c) : row.spec;
        const DeviceFactory& factory = is_heart ? heart_factory : mock_factory;
        ids.*(row.slot) = txio::attach(txn, spec, events, factory);
        if (ids.*(row.slot) == 0) all_attached = false;
    }
    bio::bind(bio_service, ids);
    return all_attached;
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
    auto bio_service = bio::create(*dispatcher, *timer, *ipc, *txn);
    auto behavior = bionic::create(*bio_service, *dispatcher, *timer, *ipc, kNoPipe);
    const PipeId behavior_inbox = bionic::inbox(*behavior);

    BioDevices ids{};
    if (!attach_devices(*bio_service, *txn, bio::inbox(*bio_service), ids)) {
        std::fprintf(stderr, "doll-bionic: attach devices failed\n");
        return 1;
    }

    const PeerId hub = doll::app::join_hub(*ipc, opt.sock, behavior_inbox, "bionic",
                                           [&](PeerId peer) { bionic::bind_hub(*behavior, peer); });
    if (hub == 0) {
        std::fprintf(stderr, "doll-bionic: join hub failed (%s)\n", opt.sock.c_str());
        return 1;
    }
    for (SvcId svc : {kSvcTouch, kSvcBreath, kSvcTemp, kSvcMotion, kSvcHeart}) {
        if (!bio::start(*bio_service, svc, behavior_inbox))
            std::fprintf(stderr, "doll-bionic: service %u start failed\n", unsigned(svc));
    }
    bionic::enter_mode(*behavior, kModeAwake);
    doll::trace::markf("bionic", "ready", doll::trace::now_ns(), t_boot, "devices=6");

    disp::run(*dispatcher);
    bionic::stop(*behavior);
    bio::stop(*bio_service);
    txio::stop(*txn);
    ipc::stop(*ipc);
    return 0;
}
