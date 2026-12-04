// 05 事务侧纯函数单测：错误分类、超时计算、450/451/452 事件构造、策略行。
// 全部用例为 Arrange-Act-Assert 三段式，每段一个具名函数（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <cerrno>
#include <cstdint>

#include "txio_internal.h"

namespace {

constexpr uint64_t kDefaultWatchdogNs = 500'000'000;
constexpr uint64_t kDeviceWatchdogNs = 20'000'000;
constexpr uint64_t kDeadlineNs = 5'000'000;
constexpr uint64_t kNowNs = 1'000'000'000;

}  // namespace

TEST_CASE("05：不可恢复错误才置死，瞬时错误走事务失败", "[05][txio]") {
    struct Fx {
        bool enodev = false;
        bool enxio = false;
        bool ebadf = false;
        bool eacces = false;
        bool eio = false;
        bool eagain = false;
        bool ok = false;
    };

    auto build_error_codes = [] {
        return std::make_unique<Fx>();
    };
    auto run_error_classification = [](Fx& fx) {
        fx.enodev = txio::is_fatal_periph_error(-ENODEV);
        fx.enxio = txio::is_fatal_periph_error(-ENXIO);
        fx.ebadf = txio::is_fatal_periph_error(-EBADF);
        fx.eacces = txio::is_fatal_periph_error(-EACCES);
        fx.eio = txio::is_fatal_periph_error(-EIO);
        fx.eagain = txio::is_fatal_periph_error(-EAGAIN);
        fx.ok = txio::is_fatal_periph_error(0);
    };
    auto expect_only_fatal_codes_true = [](const Fx& fx) {
        REQUIRE(fx.enodev);
        REQUIRE(fx.enxio);
        REQUIRE(fx.ebadf);
        REQUIRE(fx.eacces);
        REQUIRE_FALSE(fx.eio);
        REQUIRE_FALSE(fx.eagain);
        REQUIRE_FALSE(fx.ok);
    };

    auto fx = build_error_codes();
    run_error_classification(*fx);
    expect_only_fatal_codes_true(*fx);
}

TEST_CASE("05：命令超时取看门狗与 deadline 剩余时间的较小者", "[05][txio]") {
    struct Fx {
        DeviceSpec default_spec{kTransaction, kI2c, "/dev/i2c-1", 0x20, 0};
        DeviceSpec short_spec{kTransaction, kI2c, "/dev/i2c-1", 0x20, kDeviceWatchdogNs};
        ActuatorCommand no_deadline{1, 1, 0, 0};
        ActuatorCommand early_deadline{1, 1, 0, kNowNs + kDeadlineNs};
        uint64_t default_timeout = 0;
        uint64_t short_timeout = 0;
        uint64_t deadline_timeout = 0;
    };

    auto build_specs = [] {
        return std::make_unique<Fx>();
    };
    auto run_timeout_calculation = [](Fx& fx) {
        fx.default_timeout = txio::command_timeout_ns(fx.default_spec, fx.no_deadline, kNowNs);
        fx.short_timeout = txio::command_timeout_ns(fx.short_spec, fx.no_deadline, kNowNs);
        fx.deadline_timeout = txio::command_timeout_ns(fx.default_spec, fx.early_deadline, kNowNs);
    };
    auto expect_smaller_wins = [](const Fx& fx) {
        REQUIRE(fx.default_timeout == kDefaultWatchdogNs);
        REQUIRE(fx.short_timeout == kDeviceWatchdogNs);
        REQUIRE(fx.deadline_timeout == kDeadlineNs);
    };

    auto fx = build_specs();
    run_timeout_calculation(*fx);
    expect_smaller_wins(*fx);
}

TEST_CASE("05：450 传感器读数事件带设备/通道/值/时刻", "[05][txio]") {
    struct Fx {
        const DeviceId dev = 7;
        const uint32_t channel = 3;
        const double value = 36.5;
        const uint64_t now = 42;
        const PipeId pipe = 9;
        Event ev{};
    };

    auto build_sample_params = [] {
        return std::make_unique<Fx>();
    };
    auto run_make_sample_event = [](Fx& fx) {
        fx.ev = txio::make_sensor_sample(fx.dev, fx.channel, fx.value, fx.now, fx.pipe);
    };
    auto expect_sample_payload = [](const Fx& fx) {
        REQUIRE(fx.ev.type == kTypeSensorSample.id);
        REQUIRE(fx.ev.source == fx.dev);
        REQUIRE(fx.ev.pipe == fx.pipe);
        const auto sample = std::any_cast<SensorSample>(fx.ev.payload);
        REQUIRE(sample.dev == fx.dev);
        REQUIRE(sample.channel == fx.channel);
        REQUIRE(sample.value == fx.value);
        REQUIRE(sample.t_ns == fx.now);
    };

    auto fx = build_sample_params();
    run_make_sample_event(*fx);
    expect_sample_payload(*fx);
}

TEST_CASE("05：451 动作回执保留失败状态码", "[05][txio]") {
    struct Fx {
        const DeviceId dev = 8;
        const uint32_t action = 4;
        const int32_t status = -EIO;
        Event ev{};
    };

    auto build_command_result = [] {
        return std::make_unique<Fx>();
    };
    auto run_make_actuator_event = [](Fx& fx) {
        fx.ev = txio::make_actuator_done(fx.dev, fx.action, fx.status, 1, 2);
    };
    auto expect_status_preserved = [](const Fx& fx) {
        const auto result = std::any_cast<ActuatorResult>(fx.ev.payload);
        REQUIRE(result.dev == fx.dev);
        REQUIRE(result.action == fx.action);
        REQUIRE(result.status == fx.status);
    };

    auto fx = build_command_result();
    run_make_actuator_event(*fx);
    expect_status_preserved(*fx);
}

TEST_CASE("05：452 事件型设备事件带弱类型 code", "[05][txio]") {
    struct Fx {
        const DeviceId dev = 9;
        const uint32_t code = 0x11;
        Event ev{};
    };

    auto build_event_params = [] {
        return std::make_unique<Fx>();
    };
    auto run_make_device_event = [](Fx& fx) {
        fx.ev = txio::make_device_event(fx.dev, fx.code, 5, 6);
    };
    auto expect_event_payload = [](const Fx& fx) {
        REQUIRE(fx.ev.type == kTypeDeviceEvent.id);
        const auto info = std::any_cast<DeviceEventInfo>(fx.ev.payload);
        REQUIRE(info.dev == fx.dev);
        REQUIRE(info.code == fx.code);
    };

    auto fx = build_event_params();
    run_make_device_event(*fx);
    expect_event_payload(*fx);
}

TEST_CASE("05：事务策略行——看门狗置死、事件订阅无超时、事件型走 watch", "[05][txio]") {
    struct Fx {
        OpPolicy tx{};
        OpPolicy event{};
        DevicePolicy transaction{};
        DevicePolicy event_watch{};
    };

    auto build_policy_rows = [] {
        return std::make_unique<Fx>();
    };
    auto run_copy_rows = [](Fx& fx) {
        fx.tx = kOpTxIo;
        fx.event = kOpEventIo;
        fx.transaction = kDeviceTransaction;
        fx.event_watch = kDeviceEventWatch;
    };
    auto expect_rows_match_doc = [](const Fx& fx) {
        REQUIRE(fx.tx.kind == OpKind::kTxIo);
        REQUIRE(fx.tx.timeout_src == TimeoutSrc::kSpec);
        REQUIRE(fx.tx.on_timeout == OpTimeoutAct::kKillDevice);
        REQUIRE(fx.event.kind == OpKind::kEventIo);
        REQUIRE(fx.event.timeout_src == TimeoutSrc::kNone);
        REQUIRE(fx.transaction.mech == DevMech::kDeferRun);
        REQUIRE(fx.event_watch.mech == DevMech::kWatch);
    };

    auto fx = build_policy_rows();
    run_copy_rows(*fx);
    expect_rows_match_doc(*fx);
}
