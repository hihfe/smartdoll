#include <catch2/catch_test_macros.hpp>

#include <any>
#include <chrono>
#include <condition_variable>
#include <cerrno>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "bio.h"
#include "bio_internal.h"
#include "common/fixture.h"
#include "ipc.h"
#include "motor.h"
#include "motor_internal.h"
#include "tmr.h"
#include "txio.h"

using namespace doll::test;

namespace {

constexpr auto kWait = std::chrono::milliseconds(3000);
constexpr const char* kI2cTestPath = "/dev/i2c-test";

constexpr uint8_t kRegWaveSeq1 = 0x04;
constexpr uint8_t kRegWaveSeq2 = 0x05;
constexpr uint8_t kRegGo = 0x0C;
constexpr uint8_t kGoStart = 1;
constexpr uint8_t kTripleClickStrong = 13;
constexpr double kExcitedAmp = 0.9;
constexpr size_t kWaveformCommandWrites = 3;

struct WriteOp {
    uint32_t addr;
    uint8_t reg;
    uint8_t value;
};

bool has_waveform_go_sequence(const std::vector<WriteOp>& writes, uint8_t waveform) {
    for (size_t i = 0; i + 2 < writes.size(); ++i) {
        const bool waveform_ok = writes[i].reg == kRegWaveSeq1 && writes[i].value == waveform;
        const bool terminator_ok = writes[i + 1].reg == kRegWaveSeq2 && writes[i + 1].value == 0;
        const bool go_ok = writes[i + 2].reg == kRegGo && writes[i + 2].value == kGoStart;
        if (waveform_ok && terminator_ok && go_ok) return true;
    }
    return false;
}

class ThreadFakeI2cBus final : public motor::I2cBus {
public:
    int write_reg(uint32_t addr, uint8_t reg, uint8_t value) override {
        std::lock_guard lk(mu_);
        writes_.push_back(WriteOp{addr, reg, value});
        cv_.notify_all();
        return 0;
    }

    std::vector<WriteOp> snapshot() const {
        std::lock_guard lk(mu_);
        return writes_;
    }

    void clear() {
        std::lock_guard lk(mu_);
        writes_.clear();
    }

    bool wait_for_go(uint8_t waveform, std::chrono::milliseconds timeout) {
        std::unique_lock lk(mu_);
        return cv_.wait_for(lk, timeout,
                            [&] { return has_waveform_go_sequence(writes_, waveform); });
    }

private:
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::vector<WriteOp> writes_;
};

struct TxnHarness {
    LoopFixture loop;
    TimerPtr timer;
    IpcPtr ipc;
    TxnIoPtr txn;
    EventBox box;
    std::shared_ptr<ThreadFakeI2cBus> bus = std::make_shared<ThreadFakeI2cBus>();

    TxnHarness()
        : timer(tmr::create(*loop.d)), ipc(ipc::create(*loop.d, *timer)),
          txn(txio::create(*loop.d, *timer, *ipc)), box(*loop.d) {}

    ~TxnHarness() {
        if (txn) txio::stop(*txn);
    }

    DeviceFactory motor_factory() {
        return motor::make_drv2605l_factory([bus = this->bus](const DeviceSpec&) {
            return motor::I2cBusPtr(bus);
        });
    }

    std::optional<Event> find(EventType type) const {
        for (const auto& ev : box.all())
            if (ev.type == type) return ev;
        return std::nullopt;
    }
};

struct HeartHarness {
    LoopFixture loop;
    TimerPtr timer;
    IpcPtr ipc;
    TxnIoPtr txn;
    EventBox box;
    BioPtr bio;
    std::shared_ptr<ThreadFakeI2cBus> bus = std::make_shared<ThreadFakeI2cBus>();
    DeviceId heart = 0;

    HeartHarness()
        : timer(tmr::create(*loop.d)), ipc(ipc::create(*loop.d, *timer)),
          txn(txio::create(*loop.d, *timer, *ipc)), box(*loop.d),
          bio(bio::create(*loop.d, *timer, *ipc, *txn)) {
        const DeviceFactory factory = motor::make_drv2605l_factory(
            [bus = this->bus](const DeviceSpec&) { return motor::I2cBusPtr(bus); });
        heart = txio::attach(*txn, motor::drv2605l_spec(kI2cTestPath), bio::inbox(*bio),
                             factory);
        BioDevices ids{};
        ids.heart = heart;
        bio::bind(*bio, ids);
        bus->clear();
    }

    ~HeartHarness() {
        if (bio) bio::stop(*bio);
        if (txn) txio::stop(*txn);
    }
};

}

TEST_CASE("05 事务：DRV2605L 壳经 txio::command 驱动并回 451", "[05][motor][mech]") {
    struct Fx {
        std::unique_ptr<TxnHarness> h;
        DeviceId dev = 0;
        IoId req = 0;
        bool delivered = false;
        ActuatorResult result{};
        std::vector<WriteOp> writes;
    };

    auto build_motor_device = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<TxnHarness>();
        fx->dev = txio::attach(*fx->h->txn, motor::drv2605l_spec(kI2cTestPath),
                               fx->h->box.pipe(), fx->h->motor_factory());
        fx->h->bus->clear();
        return fx;
    };
    auto run_command = [](Fx& fx) {
        const ActuatorCommand cmd{fx.dev, motor::kEffectTripleClick, kExcitedAmp, 0};
        fx.req = txio::command(*fx.h->txn, cmd, fx.h->box.pipe());
        fx.delivered = fx.h->box.wait_type(kTypeActuatorDone, kWait);
        if (auto ev = fx.h->find(kTypeActuatorDone))
            fx.result = std::any_cast<ActuatorResult>(ev->payload);
        fx.writes = fx.h->bus->snapshot();
    };
    auto expect_command_acknowledged = [](const Fx& fx) {
        REQUIRE(fx.dev != 0);
        REQUIRE(fx.req != 0);
        INFO("等待 451 回执上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.result.dev == fx.dev);
        REQUIRE(fx.result.action == motor::kEffectTripleClick);
        REQUIRE(fx.result.status == 0);
        REQUIRE(fx.writes.size() == kWaveformCommandWrites);
        REQUIRE(fx.writes[0].reg == kRegWaveSeq1);
        REQUIRE(fx.writes[0].value == kTripleClickStrong);
        REQUIRE(fx.writes[1].reg == kRegWaveSeq2);
        REQUIRE(fx.writes[1].value == 0);
        REQUIRE(fx.writes[2].reg == kRegGo);
        REQUIRE(fx.writes[2].value == kGoStart);
    };

    auto fx = build_motor_device();
    run_command(*fx);
    expect_command_acknowledged(*fx);
}

TEST_CASE("07 心跳：excited 节律经 DRV2605L 壳写出三击波形", "[07][bio][motor][mech]") {
    struct Fx {
        std::unique_ptr<HeartHarness> h;
        bool started = false;
        bool rated = false;
        bool delivered = false;
        std::vector<WriteOp> writes;
    };

    auto build_heart_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<HeartHarness>();
        return fx;
    };
    auto run_excited_heart = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcHeart, fx.h->box.pipe());
        fx.rated = bio::trigger(*fx.h->bio,
                                SvcReq{kSvcHeart, "rate", R"({"name":"excited"})", 1});
        fx.delivered = fx.h->bus->wait_for_go(kTripleClickStrong, kWait);
        fx.writes = fx.h->bus->snapshot();
    };
    auto expect_triple_click_waveform = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.rated);
        INFO("等待心跳波形写入上限 " << kWait.count() << "ms，期望波形="
                                    << unsigned(kTripleClickStrong) << " 后跟 GO，写入条数 "
                                    << fx.writes.size());
        for (size_t i = 0; i < fx.writes.size(); ++i) {
            INFO("写入[" << i << "] addr=" << fx.writes[i].addr << " reg="
                         << unsigned(fx.writes[i].reg) << " value="
                         << unsigned(fx.writes[i].value));
        }
        REQUIRE(fx.delivered);
        REQUIRE(has_waveform_go_sequence(fx.writes, kTripleClickStrong));
    };

    auto fx = build_heart_service();
    run_excited_heart(*fx);
    expect_triple_click_waveform(*fx);
}
