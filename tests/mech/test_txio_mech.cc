// 05 事务侧机制测：真 01 事件循环 + 04 定时器 + 02 资源，仅 DeviceShell 换假壳。
// 覆盖 read/command/watch/事件型/看门狗/取消/停止与并发账本。
// 全部用例为 Arrange-Act-Assert 三段式，每段一个具名函数（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <memory>
#include <optional>
#include <random>
#include <thread>
#include <vector>

#include "common/fixture.h"
#include "common/fake_device.h"
#include "txio_internal.h"

using namespace doll::test;

namespace {

constexpr auto kWait = std::chrono::milliseconds(2000);
constexpr auto kQuietWindow = std::chrono::milliseconds(60);
constexpr uint64_t kWatchPeriodNs = 5'000'000;
constexpr uint32_t kDeviceWatchdogNs = 20'000'000;
constexpr uint32_t kStressDeviceCount = 64;
constexpr uint32_t kStressSeed = 20261204;

struct TxnHarness {
    LoopFixture f;
    TimerPtr    t;
    IpcPtr      ip;
    TxnIoPtr    io;
    EventBox    box;
    std::vector<std::shared_ptr<FakeDeviceShell>> fakes;

    TxnHarness()
        : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)), io(txio::create(*f.d, *t, *ip)),
          box(*f.d) {}
    ~TxnHarness() {
        if (io) txio::stop(*io);   // 先停在飞：其 shell 仍由 io 持有
    }

    DeviceId attach(const DeviceSpec& spec, std::shared_ptr<FakeDeviceShell> fake) {
        fakes.push_back(fake);
        return txio::attach(*io, spec, box.pipe(), fake_factory(fake));
    }

    std::optional<Event> find(EventType type, size_t skip = 0) const {
        size_t matched = 0;
        for (const auto& ev : box.all())
            if (ev.type == type && matched++ == skip) return ev;
        return std::nullopt;
    }
};

DeviceSpec transaction_spec(uint32_t watchdog_ns = 0) {
    return DeviceSpec{kTransaction, kI2c, "/dev/i2c-test", 0x20, watchdog_ns};
}

DeviceSpec event_spec() {
    return DeviceSpec{kEvent, kGpio, "/dev/gpio-test", 7, 0};
}

}  // namespace

TEST_CASE("05 txio：read 经线程池代跑，450 带通道与读数", "[05][txio]") {
    struct Fx {
        std::unique_ptr<TxnHarness> h;
        std::shared_ptr<FakeDeviceShell> fake;
        DeviceId dev = 0;
        IoId req = 0;
        bool delivered = false;
        SensorSample sample{};
    };

    auto build_transaction_device = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<TxnHarness>();
        fx->fake = std::make_shared<FakeDeviceShell>();
        fx->fake->sample_value.store(36.5);
        fx->dev = fx->h->attach(transaction_spec(), fx->fake);
        return fx;
    };
    auto run_read = [](Fx& fx) {
        fx.req = txio::read(*fx.h->io, fx.dev, 3, fx.h->box.pipe());
        fx.delivered = fx.h->box.wait_type(kTypeSensorSample, kWait);
        if (auto ev = fx.h->find(kTypeSensorSample))
            fx.sample = std::any_cast<SensorSample>(ev->payload);
    };
    auto expect_sample_delivered = [](const Fx& fx) {
        REQUIRE(fx.req != 0);
        INFO("等待事件上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.sample.dev == fx.dev);
        REQUIRE(fx.sample.channel == 3);
        REQUIRE(fx.sample.value == 36.5);
        REQUIRE(fx.fake->last_channel.load() == 3);
    };

    auto fx = build_transaction_device();
    run_read(*fx);
    expect_sample_delivered(*fx);
}

TEST_CASE("05 txio：command 失败把错误码翻进 451 status", "[05][txio]") {
    struct Fx {
        std::unique_ptr<TxnHarness> h;
        std::shared_ptr<FakeDeviceShell> fake;
        DeviceId dev = 0;
        IoId req = 0;
        bool delivered = false;
        ActuatorResult result{};
    };

    auto build_transaction_device = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<TxnHarness>();
        fx->fake = std::make_shared<FakeDeviceShell>();
        fx->fake->command_rc.store(-EIO);
        fx->dev = fx->h->attach(transaction_spec(), fx->fake);
        return fx;
    };
    auto run_command = [](Fx& fx) {
        const ActuatorCommand cmd{fx.dev, 9, 1.5, 0};
        fx.req = txio::command(*fx.h->io, cmd, fx.h->box.pipe());
        fx.delivered = fx.h->box.wait_type(kTypeActuatorDone, kWait);
        if (auto ev = fx.h->find(kTypeActuatorDone))
            fx.result = std::any_cast<ActuatorResult>(ev->payload);
    };
    auto expect_error_status = [](const Fx& fx) {
        REQUIRE(fx.req != 0);
        INFO("等待事件上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.result.action == 9);
        REQUIRE(fx.result.status == -EIO);
    };

    auto fx = build_transaction_device();
    run_command(*fx);
    expect_error_status(*fx);
}

TEST_CASE("05 txio：watch 周期订阅持续投 450，cancel 后停拍", "[05][txio]") {
    struct Fx {
        std::unique_ptr<TxnHarness> h;
        std::shared_ptr<FakeDeviceShell> fake;
        DeviceId dev = 0;
        IoId req = 0;
        size_t before_cancel = 0;
        size_t after_cancel = 0;
        bool got_two = false;
        bool cancelled = false;
    };

    auto build_transaction_device = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<TxnHarness>();
        fx->fake = std::make_shared<FakeDeviceShell>();
        fx->dev = fx->h->attach(transaction_spec(), fx->fake);
        return fx;
    };
    auto run_watch_then_cancel = [](Fx& fx) {
        fx.req = txio::watch(*fx.h->io, fx.dev, 0, kWatchPeriodNs, fx.h->box.pipe());
        fx.got_two = fx.h->box.wait_count(2, kWait);
        fx.cancelled = txio::cancel(*fx.h->io, fx.req);
        wait_until([&] { return txio::txn_info(*fx.h->io).tickets == 0; }, kWait);
        fx.before_cancel = fx.h->box.count(kTypeSensorSample);
        const auto deadline = Clock::now() + kQuietWindow;
        while (Clock::now() < deadline) {
            if (fx.h->box.count(kTypeSensorSample) > fx.before_cancel) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        fx.after_cancel = fx.h->box.count(kTypeSensorSample);
    };
    auto expect_samples_stop_after_cancel = [](const Fx& fx) {
        REQUIRE(fx.req != 0);
        INFO("等待两拍样本上限 " << kWait.count() << "ms");
        REQUIRE(fx.got_two);
        REQUIRE(fx.cancelled);
        REQUIRE(fx.after_cancel == fx.before_cancel);
    };

    auto fx = build_transaction_device();
    run_watch_then_cancel(*fx);
    expect_samples_stop_after_cancel(*fx);
}

TEST_CASE("05 txio：事件型设备 watch 轮询投 452 而非 450", "[05][txio]") {
    struct Fx {
        std::unique_ptr<TxnHarness> h;
        std::shared_ptr<FakeDeviceShell> fake;
        DeviceId dev = 0;
        IoId req = 0;
        bool got_event = false;
        bool got_sample = false;
        DeviceEventInfo info{};
    };

    auto build_event_device = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<TxnHarness>();
        fx->fake = std::make_shared<FakeDeviceShell>();
        fx->fake->event_rc.store(1);
        fx->fake->event_code.store(0x11);
        fx->dev = fx->h->attach(event_spec(), fx->fake);
        return fx;
    };
    auto run_event_watch = [](Fx& fx) {
        fx.req = txio::watch(*fx.h->io, fx.dev, 0, kWatchPeriodNs, fx.h->box.pipe());
        fx.got_event = fx.h->box.wait_type(kTypeDeviceEvent, kWait);
        fx.got_sample = fx.h->box.count(kTypeSensorSample) != 0;
        if (auto ev = fx.h->find(kTypeDeviceEvent))
            fx.info = std::any_cast<DeviceEventInfo>(ev->payload);
    };
    auto expect_device_event_only = [](const Fx& fx) {
        REQUIRE(fx.req != 0);
        REQUIRE(fx.got_event);
        REQUIRE_FALSE(fx.got_sample);
        REQUIRE(fx.info.code == 0x11);
    };

    auto fx = build_event_device();
    run_event_watch(*fx);
    expect_device_event_only(*fx);
}

TEST_CASE("05 txio：看门狗超时置死 + 403，迟到完成丢弃且拒新单", "[05][txio]") {
    struct Fx {
        std::unique_ptr<TxnHarness> h;
        std::shared_ptr<FakeDeviceShell> fake;
        DeviceId dev = 0;
        IoId first = 0;
        IoId after_dead = 0;
        bool entered = false;
        bool got_dead = false;
        bool late_dropped = false;
        DeviceDeadInfo dead{};
    };

    auto build_blocking_device = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<TxnHarness>();
        fx->fake = std::make_shared<FakeDeviceShell>();
        fx->dev = fx->h->attach(transaction_spec(kDeviceWatchdogNs), fx->fake);
        return fx;
    };
    auto run_blocked_read_until_watchdog = [](Fx& fx) {
        fx.fake->block_next_sample();
        fx.first = txio::read(*fx.h->io, fx.dev, 0, fx.h->box.pipe());
        fx.entered = fx.fake->wait_sample_entered(kWait);
        fx.got_dead = fx.h->box.wait_type(kTypeDeviceDead, kWait);
        if (auto ev = fx.h->find(kTypeDeviceDead))
            fx.dead = std::any_cast<DeviceDeadInfo>(ev->payload);
        fx.fake->unblock_sample();
        const uint64_t late_before = txio::txn_info(*fx.h->io).late_drops;
        fx.late_dropped = wait_until(
            [&] { return txio::txn_info(*fx.h->io).late_drops > late_before; }, kWait);
        fx.after_dead = txio::read(*fx.h->io, fx.dev, 0, fx.h->box.pipe());
    };
    auto expect_device_dead_and_late_completion_dropped = [](const Fx& fx) {
        REQUIRE(fx.first != 0);
        INFO("等待假壳进入 sample 上限 " << kWait.count() << "ms");
        REQUIRE(fx.entered);
        INFO("等待 403 上限 " << kWait.count() << "ms");
        REQUIRE(fx.got_dead);
        REQUIRE(fx.dead.why == -ETIMEDOUT);
        REQUIRE(fx.late_dropped);
        REQUIRE(fx.after_dead == 0);
    };

    auto fx = build_blocking_device();
    run_blocked_read_until_watchdog(*fx);
    expect_device_dead_and_late_completion_dropped(*fx);
}

TEST_CASE("05 txio：取消在飞单后完成仍到达，结果丢弃不回流", "[05][txio]") {
    struct Fx {
        std::unique_ptr<TxnHarness> h;
        std::shared_ptr<FakeDeviceShell> fake;
        DeviceId dev = 0;
        IoId req = 0;
        bool cancelled = false;
        bool entered = false;
        bool sample_delivered = false;
        bool late_dropped = false;
    };

    auto build_blocking_device = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<TxnHarness>();
        fx->fake = std::make_shared<FakeDeviceShell>();
        fx->dev = fx->h->attach(transaction_spec(), fx->fake);
        return fx;
    };
    auto run_cancel_then_unblock = [](Fx& fx) {
        fx.fake->block_next_sample();
        fx.req = txio::read(*fx.h->io, fx.dev, 0, fx.h->box.pipe());
        fx.entered = fx.fake->wait_sample_entered(kWait);
        fx.cancelled = txio::cancel(*fx.h->io, fx.req);
        fx.fake->unblock_sample();
        fx.late_dropped = wait_until(
            [&] { return txio::txn_info(*fx.h->io).late_drops != 0; }, kWait);
        fx.sample_delivered = fx.h->box.wait_type(kTypeSensorSample, std::chrono::milliseconds(20));
    };
    auto expect_no_result_after_cancel = [](const Fx& fx) {
        REQUIRE(fx.req != 0);
        INFO("等待假壳进入 sample 上限 " << kWait.count() << "ms");
        REQUIRE(fx.entered);
        REQUIRE(fx.cancelled);
        REQUIRE(fx.late_dropped);
        REQUIRE_FALSE(fx.sample_delivered);
    };

    auto fx = build_blocking_device();
    run_cancel_then_unblock(*fx);
    expect_no_result_after_cancel(*fx);
}

TEST_CASE("05 txio：设备忙时第二次读被拒并计数", "[05][txio]") {
    struct Fx {
        std::unique_ptr<TxnHarness> h;
        std::shared_ptr<FakeDeviceShell> fake;
        DeviceId dev = 0;
        IoId first = 0;
        IoId second = 0;
        bool entered = false;
        bool delivered = false;
        uint64_t dropped_after_second = 0;
    };

    auto build_blocking_device = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<TxnHarness>();
        fx->fake = std::make_shared<FakeDeviceShell>();
        fx->dev = fx->h->attach(transaction_spec(), fx->fake);
        return fx;
    };
    auto run_two_reads_on_one_device = [](Fx& fx) {
        fx.fake->block_next_sample();
        fx.first = txio::read(*fx.h->io, fx.dev, 0, fx.h->box.pipe());
        fx.entered = fx.fake->wait_sample_entered(kWait);
        fx.second = txio::read(*fx.h->io, fx.dev, 0, fx.h->box.pipe());
        fx.dropped_after_second = txio::txn_info(*fx.h->io).dropped_ops;
        fx.fake->unblock_sample();
        fx.delivered = fx.h->box.wait_type(kTypeSensorSample, kWait);
    };
    auto expect_second_rejected = [](const Fx& fx) {
        REQUIRE(fx.first != 0);
        INFO("等待假壳进入 sample 上限 " << kWait.count() << "ms");
        REQUIRE(fx.entered);
        REQUIRE(fx.second == 0);
        REQUIRE(fx.dropped_after_second >= 1);
        INFO("等待事件上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
    };

    auto fx = build_blocking_device();
    run_two_reads_on_one_device(*fx);
    expect_second_rejected(*fx);
}

TEST_CASE("05 txio：不可恢复读错误置死并投 403", "[05][txio]") {
    struct Fx {
        std::unique_ptr<TxnHarness> h;
        std::shared_ptr<FakeDeviceShell> fake;
        DeviceId dev = 0;
        IoId req = 0;
        bool got_dead = false;
        IoId after_dead = 0;
    };

    auto build_failing_device = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<TxnHarness>();
        fx->fake = std::make_shared<FakeDeviceShell>();
        fx->fake->sample_rc.store(-ENODEV);
        fx->dev = fx->h->attach(transaction_spec(), fx->fake);
        return fx;
    };
    auto run_fatal_read = [](Fx& fx) {
        fx.req = txio::read(*fx.h->io, fx.dev, 0, fx.h->box.pipe());
        fx.got_dead = fx.h->box.wait_type(kTypeDeviceDead, kWait);
        fx.after_dead = txio::read(*fx.h->io, fx.dev, 0, fx.h->box.pipe());
    };
    auto expect_device_dead = [](const Fx& fx) {
        REQUIRE(fx.req != 0);
        INFO("等待 403 上限 " << kWait.count() << "ms");
        REQUIRE(fx.got_dead);
        REQUIRE(fx.after_dead == 0);
    };

    auto fx = build_failing_device();
    run_fatal_read(*fx);
    expect_device_dead(*fx);
}

TEST_CASE("05 txio：64 设备并行读，450 无丢失（seed=20261204）", "[05][txio][concurrency]") {
    struct Fx {
        std::unique_ptr<TxnHarness> h;
        std::vector<DeviceId> devices;
        std::vector<std::thread> workers;
        size_t delivered = 0;
        size_t expected = kStressDeviceCount;
    };

    auto build_many_devices = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<TxnHarness>();
        for (uint32_t i = 0; i < kStressDeviceCount; ++i) {
            auto fake = std::make_shared<FakeDeviceShell>();
            fake->sample_value.store(double(i));
            fx->devices.push_back(fx->h->attach(transaction_spec(), fake));
        }
        return fx;
    };
    auto run_parallel_reads = [](Fx& fx) {
        std::mt19937 rng(kStressSeed);
        std::uniform_int_distribution<int> jitter(0, 3);
        for (uint32_t i = 0; i < kStressDeviceCount; ++i) {
            fx.workers.emplace_back([&fx, i, delay = jitter(rng)] {
                std::this_thread::sleep_for(std::chrono::microseconds(delay * 100));
                txio::read(*fx.h->io, fx.devices[i], i, fx.h->box.pipe());
            });
        }
        for (auto& worker : fx.workers) worker.join();
        fx.h->box.wait_count(kStressDeviceCount, kWait);
        fx.delivered = fx.h->box.count(kTypeSensorSample);
    };
    auto expect_all_samples_delivered = [](const Fx& fx) {
        REQUIRE(fx.devices.size() == kStressDeviceCount);
        REQUIRE(fx.delivered == fx.expected);
    };

    auto fx = build_many_devices();
    run_parallel_reads(*fx);
    expect_all_samples_delivered(*fx);
}

TEST_CASE("05 txio：stop 后门面一律拒绝且设备清空", "[05][txio]") {
    struct Fx {
        std::unique_ptr<TxnHarness> h;
        std::shared_ptr<FakeDeviceShell> fake;
        DeviceId dev = 0;
        IoId read_after_stop = 0;
        DeviceId attach_after_stop = 0;
        size_t devices_after_stop = 0;
        size_t tickets_after_stop = 0;
    };

    auto build_transaction_device = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<TxnHarness>();
        fx->fake = std::make_shared<FakeDeviceShell>();
        fx->dev = fx->h->attach(transaction_spec(), fx->fake);
        return fx;
    };
    auto run_stop_then_calls = [](Fx& fx) {
        txio::stop(*fx.h->io);
        fx.read_after_stop = txio::read(*fx.h->io, fx.dev, 0, fx.h->box.pipe());
        fx.attach_after_stop = fx.h->attach(transaction_spec(), std::make_shared<FakeDeviceShell>());
        const auto info = txio::txn_info(*fx.h->io);
        fx.devices_after_stop = info.devices;
        fx.tickets_after_stop = info.tickets;
    };
    auto expect_facades_rejected = [](const Fx& fx) {
        REQUIRE(fx.dev != 0);
        REQUIRE(fx.read_after_stop == 0);
        REQUIRE(fx.attach_after_stop == 0);
        REQUIRE(fx.devices_after_stop == 0);
        REQUIRE(fx.tickets_after_stop == 0);
    };

    auto fx = build_transaction_device();
    run_stop_then_calls(*fx);
    expect_facades_rejected(*fx);
}
