#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

#include "motor.h"
#include "motor_internal.h"

namespace {

constexpr const char* kI2cPath = "/dev/i2c-1";
constexpr uint32_t kWatchdogNs = 20'000'000;
constexpr uint32_t kUnknownAction = 99;
constexpr uint32_t kOtherI2cAddr = 0x5B;

constexpr uint8_t kRegMode = 0x01;
constexpr uint8_t kRegRtp = 0x02;
constexpr uint8_t kRegLibrary = 0x03;
constexpr uint8_t kRegWaveSeq1 = 0x04;
constexpr uint8_t kRegWaveSeq2 = 0x05;
constexpr uint8_t kRegWaveSeq3 = 0x06;
constexpr uint8_t kRegWaveSeq4 = 0x07;
constexpr uint8_t kRegWaveSeq5 = 0x08;
constexpr uint8_t kRegWaveSeq6 = 0x09;
constexpr uint8_t kRegWaveSeq7 = 0x0A;
constexpr uint8_t kRegWaveSeq8 = 0x0B;
constexpr uint8_t kRegGo = 0x0C;
constexpr uint8_t kRegFeedback = 0x1A;
constexpr uint8_t kRegControl3 = 0x1D;
constexpr uint8_t kModeInternal = 0x00;
constexpr uint8_t kModeRealtime = 0x05;
constexpr uint8_t kLibraryErm = 0x01;
// DRV2605L 默认反馈值：ERM（bit7=0），4x 刹车、medium loop、1.8x BEMF。
constexpr uint8_t kFeedbackErm = 0x36;
// 0x1D 默认 0xA0，置 DATA_FORMAT_RTP(bit3)=1，使 RTP 0x00..0x7F 表示无符号 0..100%。
constexpr uint8_t kControl3UnsignedRtp = 0xA8;

struct RegWrite {
    uint8_t reg;
    uint8_t value;
};

constexpr std::array<RegWrite, 13> kExpectedInitWrites{{
    {kRegMode, kModeInternal},
    {kRegRtp, 0},
    {kRegLibrary, kLibraryErm},
    {kRegFeedback, kFeedbackErm},
    {kRegControl3, kControl3UnsignedRtp},
    {kRegWaveSeq1, 0},
    {kRegWaveSeq2, 0},
    {kRegWaveSeq3, 0},
    {kRegWaveSeq4, 0},
    {kRegWaveSeq5, 0},
    {kRegWaveSeq6, 0},
    {kRegWaveSeq7, 0},
    {kRegWaveSeq8, 0},
}};

struct WriteOp {
    uint32_t addr;
    uint8_t reg;
    uint8_t value;
};

class FakeI2cBus final : public motor::I2cBus {
public:
    int write_reg(uint32_t addr, uint8_t reg, uint8_t value) override {
        writes.push_back(WriteOp{addr, reg, value});
        if (fail_at != 0 && writes.size() == fail_at) return fail_rc;
        return 0;
    }

    std::vector<WriteOp> writes;
    size_t fail_at = 0;
    int fail_rc = -EIO;
};

// DRV2605L ERM Library A 波形号：Double/Triple/Strong Click 的 100%/60%/30% 档。
constexpr uint32_t kDoubleClickStrong = 10;
constexpr uint32_t kDoubleClickMedium = 11;
constexpr uint32_t kDoubleClickWeak   = 12;
constexpr uint32_t kTripleClickStrong = 13;
constexpr uint32_t kTripleClickMedium = 14;
constexpr uint32_t kTripleClickWeak   = 15;
constexpr uint32_t kStrongClickStrong = 1;
constexpr uint32_t kStrongClickMedium = 2;
constexpr uint32_t kStrongClickWeak   = 3;

constexpr double kFullAmp      = 1.0;
constexpr double kStrongAmp    = 0.9;
constexpr double kMediumAmp    = 0.6;
constexpr double kStrongEdge   = 0.8;
constexpr double kBelowStrong  = 0.79;
constexpr double kMediumEdge   = 0.5;
constexpr double kBelowMedium  = 0.49;
constexpr double kZeroAmp      = 0.0;
constexpr double kHalfAmp      = 0.5;
constexpr double kNegativeAmp  = -0.25;
constexpr double kOverAmp      = 1.5;
// 0.5 × 127 = 63.5，lround 取整为 64。
constexpr uint8_t kRtpHalf     = 64;
constexpr uint8_t kRtpFull     = 127;

constexpr size_t kInitFailureWriteIndex = 3;
constexpr size_t kFailOnSecondWrite = 2;
constexpr size_t kWaveformCommandWrites = 3;
constexpr size_t kRealtimeCommandWrites = 2;
constexpr size_t kModeSwitchCommandWrites = 6;
constexpr size_t kFailedCommandWrites = 2;

}

TEST_CASE("电机契约：DRV2605L 地址与心跳效果号固定", "[05][motor][contract]") {
    struct Fx {
        uint32_t addr = 0;
        uint32_t double_click = 0;
        uint32_t triple_click = 0;
        uint32_t strong_click = 0;
        uint32_t realtime = 0;
    };

    auto build_contract_inputs = [] {
        return std::make_unique<Fx>();
    };
    auto run_read_contract = [](Fx& fx) {
        fx.addr = motor::kDrv2605lAddr;
        fx.double_click = motor::kEffectDoubleClick;
        fx.triple_click = motor::kEffectTripleClick;
        fx.strong_click = motor::kEffectStrongClick;
        fx.realtime = motor::kEffectRealtime;
    };
    auto expect_contract_values = [](const Fx& fx) {
        static_assert(motor::kDrv2605lAddr == 0x5A);
        static_assert(motor::kEffectDoubleClick == 1);
        static_assert(motor::kEffectTripleClick == 2);
        static_assert(motor::kEffectStrongClick == 3);
        static_assert(motor::kEffectRealtime == 4);
        REQUIRE(fx.addr == 0x5A);
        REQUIRE(fx.double_click == 1);
        REQUIRE(fx.triple_click == 2);
        REQUIRE(fx.strong_click == 3);
        REQUIRE(fx.realtime == 4);
    };

    auto fx = build_contract_inputs();
    run_read_contract(*fx);
    expect_contract_values(*fx);
}

TEST_CASE("电机契约：drv2605l_spec 构造事务型 I2C 0x5A 规格", "[05][motor][contract]") {
    struct Fx {
        DeviceSpec spec{};
    };

    auto build_spec_inputs = [] {
        return std::make_unique<Fx>();
    };
    auto run_build_spec = [](Fx& fx) {
        fx.spec = motor::drv2605l_spec(kI2cPath, kWatchdogNs);
    };
    auto expect_spec_fields = [](const Fx& fx) {
        REQUIRE(fx.spec.kind == kTransaction);
        REQUIRE(fx.spec.bus == kI2c);
        REQUIRE(fx.spec.path == kI2cPath);
        REQUIRE(fx.spec.addr == motor::kDrv2605lAddr);
        REQUIRE(fx.spec.watchdog_ns == kWatchdogNs);
    };

    auto fx = build_spec_inputs();
    run_build_spec(*fx);
    expect_spec_fields(*fx);
}

TEST_CASE("电机契约：DRV2605L 规格只接受事务型 I2C 0x5A 且有路径", "[05][motor][contract]") {
    struct Fx {
        DeviceSpec valid{};
        DeviceSpec wrong_bus{};
        DeviceSpec wrong_addr{};
        DeviceSpec wrong_kind{};
        DeviceSpec empty_path{};
        bool valid_ok = false;
        bool wrong_bus_ok = false;
        bool wrong_addr_ok = false;
        bool wrong_kind_ok = false;
        bool empty_path_ok = false;
    };

    auto build_spec_variants = [] {
        auto fx = std::make_unique<Fx>();
        fx->valid = motor::drv2605l_spec(kI2cPath);
        fx->wrong_bus = DeviceSpec{kTransaction, kSpi, kI2cPath, motor::kDrv2605lAddr, 0};
        fx->wrong_addr = DeviceSpec{kTransaction, kI2c, kI2cPath, kOtherI2cAddr, 0};
        fx->wrong_kind = DeviceSpec{kEvent, kI2c, kI2cPath, motor::kDrv2605lAddr, 0};
        fx->empty_path = DeviceSpec{kTransaction, kI2c, "", motor::kDrv2605lAddr, 0};
        return fx;
    };
    auto run_spec_validation = [](Fx& fx) {
        fx.valid_ok = motor::is_drv2605l_spec(fx.valid);
        fx.wrong_bus_ok = motor::is_drv2605l_spec(fx.wrong_bus);
        fx.wrong_addr_ok = motor::is_drv2605l_spec(fx.wrong_addr);
        fx.wrong_kind_ok = motor::is_drv2605l_spec(fx.wrong_kind);
        fx.empty_path_ok = motor::is_drv2605l_spec(fx.empty_path);
    };
    auto expect_only_valid_spec_accepted = [](const Fx& fx) {
        REQUIRE(fx.valid_ok);
        REQUIRE_FALSE(fx.wrong_bus_ok);
        REQUIRE_FALSE(fx.wrong_addr_ok);
        REQUIRE_FALSE(fx.wrong_kind_ok);
        REQUIRE_FALSE(fx.empty_path_ok);
    };

    auto fx = build_spec_variants();
    run_spec_validation(*fx);
    expect_only_valid_spec_accepted(*fx);
}

TEST_CASE("电机映射：动作 1/2/3 查心跳波形行，4 与未知动作落空", "[05][motor][pure]") {
    struct Fx {
        const motor::Drv2605lEffectRow* double_click = nullptr;
        const motor::Drv2605lEffectRow* triple_click = nullptr;
        const motor::Drv2605lEffectRow* strong_click = nullptr;
        const motor::Drv2605lEffectRow* realtime = nullptr;
        const motor::Drv2605lEffectRow* unknown = nullptr;
    };

    auto build_action_inputs = [] {
        return std::make_unique<Fx>();
    };
    auto run_effect_lookup = [](Fx& fx) {
        fx.double_click = motor::lookup_effect(motor::kEffectDoubleClick);
        fx.triple_click = motor::lookup_effect(motor::kEffectTripleClick);
        fx.strong_click = motor::lookup_effect(motor::kEffectStrongClick);
        fx.realtime = motor::lookup_effect(motor::kEffectRealtime);
        fx.unknown = motor::lookup_effect(kUnknownAction);
    };
    auto expect_three_effect_rows = [](const Fx& fx) {
        REQUIRE(fx.double_click != nullptr);
        REQUIRE(fx.triple_click != nullptr);
        REQUIRE(fx.strong_click != nullptr);
        REQUIRE(fx.double_click->strong == kDoubleClickStrong);
        REQUIRE(fx.double_click->medium == kDoubleClickMedium);
        REQUIRE(fx.double_click->weak == kDoubleClickWeak);
        REQUIRE(fx.triple_click->strong == kTripleClickStrong);
        REQUIRE(fx.triple_click->medium == kTripleClickMedium);
        REQUIRE(fx.triple_click->weak == kTripleClickWeak);
        REQUIRE(fx.strong_click->strong == kStrongClickStrong);
        REQUIRE(fx.strong_click->medium == kStrongClickMedium);
        REQUIRE(fx.strong_click->weak == kStrongClickWeak);
        REQUIRE(fx.realtime == nullptr);
        REQUIRE(fx.unknown == nullptr);
    };

    auto fx = build_action_inputs();
    run_effect_lookup(*fx);
    expect_three_effect_rows(*fx);
}

TEST_CASE("电机映射：幅度按 80%/50% 门槛映射到强/中/弱波形，非正与非有限值返回 0", "[05][motor][pure]") {
    struct Fx {
        motor::Drv2605lEffectRow row{motor::kEffectDoubleClick, kDoubleClickStrong,
                                     kDoubleClickMedium, kDoubleClickWeak};
        uint8_t full = 0;
        uint8_t strong_edge = 0;
        uint8_t below_strong = 0;
        uint8_t medium_edge = 0;
        uint8_t below_medium = 0;
        uint8_t zero = 0;
        uint8_t negative = 0;
        uint8_t nan_value = 0;
    };

    auto build_amplitude_inputs = [] {
        return std::make_unique<Fx>();
    };
    auto run_pick_waveform = [](Fx& fx) {
        fx.full = motor::pick_waveform(fx.row, kFullAmp);
        fx.strong_edge = motor::pick_waveform(fx.row, kStrongEdge);
        fx.below_strong = motor::pick_waveform(fx.row, kBelowStrong);
        fx.medium_edge = motor::pick_waveform(fx.row, kMediumEdge);
        fx.below_medium = motor::pick_waveform(fx.row, kBelowMedium);
        fx.zero = motor::pick_waveform(fx.row, kZeroAmp);
        fx.negative = motor::pick_waveform(fx.row, kNegativeAmp);
        fx.nan_value = motor::pick_waveform(fx.row, std::numeric_limits<double>::quiet_NaN());
    };
    auto expect_strength_tiers = [](const Fx& fx) {
        REQUIRE(fx.full == kDoubleClickStrong);
        REQUIRE(fx.strong_edge == kDoubleClickStrong);
        REQUIRE(fx.below_strong == kDoubleClickMedium);
        REQUIRE(fx.medium_edge == kDoubleClickMedium);
        REQUIRE(fx.below_medium == kDoubleClickWeak);
        REQUIRE(fx.zero == 0);
        REQUIRE(fx.negative == 0);
        REQUIRE(fx.nan_value == 0);
    };

    auto fx = build_amplitude_inputs();
    run_pick_waveform(*fx);
    expect_strength_tiers(*fx);
}

TEST_CASE("电机驱动：工厂拒绝非法规格且不打开总线", "[05][motor][driver]") {
    struct Fx {
        std::shared_ptr<FakeI2cBus> bus = std::make_shared<FakeI2cBus>();
        std::shared_ptr<size_t> bus_requests = std::make_shared<size_t>(0);
        motor::I2cBusFactory bus_factory;
        DeviceFactory factory;
        DeviceSpec bad_spec{};
        DeviceShellPtr shell;
        size_t requests_after = 0;
    };

    auto build_bad_spec = [] {
        auto fx = std::make_unique<Fx>();
        fx->bus_factory = [bus = fx->bus, count = fx->bus_requests](const DeviceSpec&) {
            ++*count;
            return motor::I2cBusPtr(bus);
        };
        fx->factory = motor::make_drv2605l_factory(fx->bus_factory);
        fx->bad_spec = DeviceSpec{kTransaction, kI2c, kI2cPath, kOtherI2cAddr, 0};
        return fx;
    };
    auto run_attach_bad_spec = [](Fx& fx) {
        fx.shell = fx.factory(fx.bad_spec);
        fx.requests_after = *fx.bus_requests;
    };
    auto expect_rejected_before_bus_open = [](const Fx& fx) {
        REQUIRE_FALSE(fx.shell);
        REQUIRE(fx.requests_after == 0);
    };

    auto fx = build_bad_spec();
    run_attach_bad_spec(*fx);
    expect_rejected_before_bus_open(*fx);
}

TEST_CASE("电机驱动：总线工厂缺失或返回空总线时工厂返回空壳", "[05][motor][driver]") {
    struct Fx {
        DeviceFactory missing_factory;
        DeviceFactory null_bus_factory;
        DeviceSpec spec{};
        DeviceShellPtr missing_shell;
        DeviceShellPtr null_bus_shell;
    };

    auto build_unavailable_factories = [] {
        auto fx = std::make_unique<Fx>();
        fx->missing_factory = motor::make_drv2605l_factory(motor::I2cBusFactory{});
        fx->null_bus_factory = motor::make_drv2605l_factory(
            [](const DeviceSpec&) { return motor::I2cBusPtr{}; });
        fx->spec = motor::drv2605l_spec(kI2cPath);
        return fx;
    };
    auto run_attach_with_unavailable_bus = [](Fx& fx) {
        fx.missing_shell = fx.missing_factory(fx.spec);
        fx.null_bus_shell = fx.null_bus_factory(fx.spec);
    };
    auto expect_no_shell_without_bus = [](const Fx& fx) {
        REQUIRE_FALSE(fx.missing_shell);
        REQUIRE_FALSE(fx.null_bus_shell);
    };

    auto fx = build_unavailable_factories();
    run_attach_with_unavailable_bus(*fx);
    expect_no_shell_without_bus(*fx);
}

TEST_CASE("电机驱动：工厂打开总线并按表写 DRV2605L 初始化寄存器", "[05][motor][driver]") {
    struct Fx {
        std::shared_ptr<FakeI2cBus> bus = std::make_shared<FakeI2cBus>();
        motor::I2cBusFactory bus_factory;
        DeviceFactory factory;
        DeviceSpec spec{};
        DeviceShellPtr shell;
        std::vector<WriteOp> writes;
    };

    auto build_driver_factory = [] {
        auto fx = std::make_unique<Fx>();
        fx->bus_factory = [bus = fx->bus](const DeviceSpec&) {
            return motor::I2cBusPtr(bus);
        };
        fx->factory = motor::make_drv2605l_factory(fx->bus_factory);
        fx->spec = motor::drv2605l_spec(kI2cPath);
        return fx;
    };
    auto run_attach_driver = [](Fx& fx) {
        fx.shell = fx.factory(fx.spec);
        fx.writes = fx.bus->writes;
    };
    auto expect_init_sequence = [](const Fx& fx) {
        REQUIRE(fx.shell != nullptr);
        INFO("初始化写入条数期望 " << kExpectedInitWrites.size()
                                 << "，实际 " << fx.writes.size());
        REQUIRE(fx.writes.size() == kExpectedInitWrites.size());
        for (size_t i = 0; i < kExpectedInitWrites.size(); ++i) {
            INFO("第 " << i << " 条初始化写入：期望 reg="
                 << unsigned(kExpectedInitWrites[i].reg) << " value="
                 << unsigned(kExpectedInitWrites[i].value) << "，实际 reg="
                 << unsigned(fx.writes[i].reg) << " value="
                 << unsigned(fx.writes[i].value));
            REQUIRE(fx.writes[i].addr == motor::kDrv2605lAddr);
            REQUIRE(fx.writes[i].reg == kExpectedInitWrites[i].reg);
            REQUIRE(fx.writes[i].value == kExpectedInitWrites[i].value);
        }
    };

    auto fx = build_driver_factory();
    run_attach_driver(*fx);
    expect_init_sequence(*fx);
}

TEST_CASE("电机驱动：初始化写入失败时工厂返回空壳并停止后续写入", "[05][motor][driver]") {
    struct Fx {
        std::shared_ptr<FakeI2cBus> bus = std::make_shared<FakeI2cBus>();
        motor::I2cBusFactory bus_factory;
        DeviceFactory factory;
        DeviceSpec spec{};
        DeviceShellPtr shell;
        size_t writes_after = 0;
    };

    auto build_failing_bus = [] {
        auto fx = std::make_unique<Fx>();
        fx->bus->fail_at = kInitFailureWriteIndex;
        fx->bus->fail_rc = -EIO;
        fx->bus_factory = [bus = fx->bus](const DeviceSpec&) {
            return motor::I2cBusPtr(bus);
        };
        fx->factory = motor::make_drv2605l_factory(fx->bus_factory);
        fx->spec = motor::drv2605l_spec(kI2cPath);
        return fx;
    };
    auto run_attach_with_bus_failure = [](Fx& fx) {
        fx.shell = fx.factory(fx.spec);
        fx.writes_after = fx.bus->writes.size();
    };
    auto expect_null_shell_and_stopped_writes = [](const Fx& fx) {
        REQUIRE_FALSE(fx.shell);
        REQUIRE(fx.writes_after == kInitFailureWriteIndex);
    };

    auto fx = build_failing_bus();
    run_attach_with_bus_failure(*fx);
    expect_null_shell_and_stopped_writes(*fx);
}

TEST_CASE("电机驱动：硬件效果命令写波形槽与 GO", "[05][motor][driver]") {
    struct Fx {
        std::shared_ptr<FakeI2cBus> bus = std::make_shared<FakeI2cBus>();
        motor::I2cBusFactory bus_factory;
        DeviceFactory factory;
        DeviceSpec spec{};
        DeviceShellPtr shell;
        int command_rc = 1;
        std::vector<WriteOp> writes;
    };

    auto build_ready_driver = [] {
        auto fx = std::make_unique<Fx>();
        fx->bus_factory = [bus = fx->bus](const DeviceSpec&) {
            return motor::I2cBusPtr(bus);
        };
        fx->factory = motor::make_drv2605l_factory(fx->bus_factory);
        fx->spec = motor::drv2605l_spec(kI2cPath);
        fx->shell = fx->factory(fx->spec);
        fx->bus->writes.clear();
        return fx;
    };
    auto run_hardware_effect_command = [](Fx& fx) {
        if (fx.shell) fx.command_rc = fx.shell->command(motor::kEffectTripleClick, kStrongAmp);
        fx.writes = fx.bus->writes;
    };
    auto expect_waveform_and_go = [](const Fx& fx) {
        REQUIRE(fx.shell != nullptr);
        REQUIRE(fx.command_rc == 0);
        REQUIRE(fx.writes.size() == kWaveformCommandWrites);
        REQUIRE(fx.writes[0].addr == motor::kDrv2605lAddr);
        REQUIRE(fx.writes[0].reg == kRegWaveSeq1);
        REQUIRE(fx.writes[0].value == kTripleClickStrong);
        REQUIRE(fx.writes[1].reg == kRegWaveSeq2);
        REQUIRE(fx.writes[1].value == 0);
        REQUIRE(fx.writes[2].reg == kRegGo);
        REQUIRE(fx.writes[2].value == 1);
    };

    auto fx = build_ready_driver();
    run_hardware_effect_command(*fx);
    expect_waveform_and_go(*fx);
}

TEST_CASE("电机驱动：实时效果命令切到 RTP 模式并写入量化幅度", "[05][motor][driver]") {
    struct Fx {
        std::shared_ptr<FakeI2cBus> bus = std::make_shared<FakeI2cBus>();
        motor::I2cBusFactory bus_factory;
        DeviceFactory factory;
        DeviceShellPtr shell;
        int command_rc = 1;
        std::vector<WriteOp> writes;
    };

    auto build_ready_driver = [] {
        auto fx = std::make_unique<Fx>();
        fx->bus_factory = [bus = fx->bus](const DeviceSpec&) {
            return motor::I2cBusPtr(bus);
        };
        fx->factory = motor::make_drv2605l_factory(fx->bus_factory);
        fx->shell = fx->factory(motor::drv2605l_spec(kI2cPath));
        fx->bus->writes.clear();
        return fx;
    };
    auto run_realtime_command = [](Fx& fx) {
        if (fx.shell) fx.command_rc = fx.shell->command(motor::kEffectRealtime, kHalfAmp);
        fx.writes = fx.bus->writes;
    };
    auto expect_rtp_mode_and_value = [](const Fx& fx) {
        REQUIRE(fx.shell != nullptr);
        REQUIRE(fx.command_rc == 0);
        REQUIRE(fx.writes.size() == kRealtimeCommandWrites);
        REQUIRE(fx.writes[0].reg == kRegMode);
        REQUIRE(fx.writes[0].value == kModeRealtime);
        REQUIRE(fx.writes[1].reg == kRegRtp);
        REQUIRE(fx.writes[1].value == kRtpHalf);
    };

    auto fx = build_ready_driver();
    run_realtime_command(*fx);
    expect_rtp_mode_and_value(*fx);
}

TEST_CASE("电机驱动：实时模式后发硬件效果先切回内部触发模式", "[05][motor][driver]") {
    struct Fx {
        std::shared_ptr<FakeI2cBus> bus = std::make_shared<FakeI2cBus>();
        motor::I2cBusFactory bus_factory;
        DeviceFactory factory;
        DeviceShellPtr shell;
        int realtime_rc = 1;
        int waveform_rc = 1;
        std::vector<WriteOp> writes;
    };

    auto build_ready_driver = [] {
        auto fx = std::make_unique<Fx>();
        fx->bus_factory = [bus = fx->bus](const DeviceSpec&) {
            return motor::I2cBusPtr(bus);
        };
        fx->factory = motor::make_drv2605l_factory(fx->bus_factory);
        fx->shell = fx->factory(motor::drv2605l_spec(kI2cPath));
        fx->bus->writes.clear();
        return fx;
    };
    auto run_realtime_then_waveform = [](Fx& fx) {
        if (!fx.shell) return;
        fx.realtime_rc = fx.shell->command(motor::kEffectRealtime, kHalfAmp);
        fx.waveform_rc = fx.shell->command(motor::kEffectDoubleClick, kMediumAmp);
        fx.writes = fx.bus->writes;
    };
    auto expect_mode_switch_sequence = [](const Fx& fx) {
        REQUIRE(fx.shell != nullptr);
        REQUIRE(fx.realtime_rc == 0);
        REQUIRE(fx.waveform_rc == 0);
        REQUIRE(fx.writes.size() == kModeSwitchCommandWrites);
        REQUIRE(fx.writes[0].reg == kRegMode);
        REQUIRE(fx.writes[0].value == kModeRealtime);
        REQUIRE(fx.writes[1].reg == kRegRtp);
        REQUIRE(fx.writes[1].value == kRtpHalf);
        REQUIRE(fx.writes[2].reg == kRegMode);
        REQUIRE(fx.writes[2].value == kModeInternal);
        REQUIRE(fx.writes[3].reg == kRegWaveSeq1);
        REQUIRE(fx.writes[3].value == kDoubleClickMedium);
        REQUIRE(fx.writes[4].reg == kRegWaveSeq2);
        REQUIRE(fx.writes[4].value == 0);
        REQUIRE(fx.writes[5].reg == kRegGo);
        REQUIRE(fx.writes[5].value == 1);
    };

    auto fx = build_ready_driver();
    run_realtime_then_waveform(*fx);
    expect_mode_switch_sequence(*fx);
}

TEST_CASE("电机驱动：零幅度硬件命令写停止序列", "[05][motor][driver]") {
    struct Fx {
        std::shared_ptr<FakeI2cBus> bus = std::make_shared<FakeI2cBus>();
        motor::I2cBusFactory bus_factory;
        DeviceFactory factory;
        DeviceShellPtr shell;
        int command_rc = 1;
        std::vector<WriteOp> writes;
    };

    auto build_ready_driver = [] {
        auto fx = std::make_unique<Fx>();
        fx->bus_factory = [bus = fx->bus](const DeviceSpec&) {
            return motor::I2cBusPtr(bus);
        };
        fx->factory = motor::make_drv2605l_factory(fx->bus_factory);
        fx->shell = fx->factory(motor::drv2605l_spec(kI2cPath));
        fx->bus->writes.clear();
        return fx;
    };
    auto run_zero_amplitude_command = [](Fx& fx) {
        if (fx.shell) fx.command_rc = fx.shell->command(motor::kEffectDoubleClick, kZeroAmp);
        fx.writes = fx.bus->writes;
    };
    auto expect_stop_sequence = [](const Fx& fx) {
        REQUIRE(fx.shell != nullptr);
        REQUIRE(fx.command_rc == 0);
        REQUIRE(fx.writes.size() == kWaveformCommandWrites);
        REQUIRE(fx.writes[0].reg == kRegWaveSeq1);
        REQUIRE(fx.writes[0].value == 0);
        REQUIRE(fx.writes[1].reg == kRegWaveSeq2);
        REQUIRE(fx.writes[1].value == 0);
        REQUIRE(fx.writes[2].reg == kRegGo);
        REQUIRE(fx.writes[2].value == 1);
    };

    auto fx = build_ready_driver();
    run_zero_amplitude_command(*fx);
    expect_stop_sequence(*fx);
}

TEST_CASE("电机驱动：未知动作返回 -EINVAL 且不写总线", "[05][motor][driver]") {
    struct Fx {
        std::shared_ptr<FakeI2cBus> bus = std::make_shared<FakeI2cBus>();
        motor::I2cBusFactory bus_factory;
        DeviceFactory factory;
        DeviceShellPtr shell;
        int command_rc = 0;
        std::vector<WriteOp> writes;
    };

    auto build_ready_driver = [] {
        auto fx = std::make_unique<Fx>();
        fx->bus_factory = [bus = fx->bus](const DeviceSpec&) {
            return motor::I2cBusPtr(bus);
        };
        fx->factory = motor::make_drv2605l_factory(fx->bus_factory);
        fx->shell = fx->factory(motor::drv2605l_spec(kI2cPath));
        fx->bus->writes.clear();
        return fx;
    };
    auto run_unknown_action = [](Fx& fx) {
        if (fx.shell) fx.command_rc = fx.shell->command(kUnknownAction, kHalfAmp);
        fx.writes = fx.bus->writes;
    };
    auto expect_invalid_argument_without_writes = [](const Fx& fx) {
        REQUIRE(fx.shell != nullptr);
        REQUIRE(fx.command_rc == -EINVAL);
        REQUIRE(fx.writes.empty());
    };

    auto fx = build_ready_driver();
    run_unknown_action(*fx);
    expect_invalid_argument_without_writes(*fx);
}

TEST_CASE("电机驱动：总线写失败返回负错误码并停止后续写入", "[05][motor][driver]") {
    struct Fx {
        std::shared_ptr<FakeI2cBus> bus = std::make_shared<FakeI2cBus>();
        motor::I2cBusFactory bus_factory;
        DeviceFactory factory;
        DeviceShellPtr shell;
        int command_rc = 1;
        std::vector<WriteOp> writes;
    };

    auto build_ready_driver_with_failing_bus = [] {
        auto fx = std::make_unique<Fx>();
        fx->bus_factory = [bus = fx->bus](const DeviceSpec&) {
            return motor::I2cBusPtr(bus);
        };
        fx->factory = motor::make_drv2605l_factory(fx->bus_factory);
        fx->shell = fx->factory(motor::drv2605l_spec(kI2cPath));
        fx->bus->writes.clear();
        fx->bus->fail_at = kFailOnSecondWrite;
        fx->bus->fail_rc = -EIO;
        return fx;
    };
    auto run_failing_command = [](Fx& fx) {
        if (fx.shell) fx.command_rc = fx.shell->command(motor::kEffectTripleClick, kFullAmp);
        fx.writes = fx.bus->writes;
    };
    auto expect_error_and_partial_writes = [](const Fx& fx) {
        REQUIRE(fx.shell != nullptr);
        REQUIRE(fx.command_rc == -EIO);
        REQUIRE(fx.writes.size() == kFailedCommandWrites);
    };

    auto fx = build_ready_driver_with_failing_bus();
    run_failing_command(*fx);
    expect_error_and_partial_writes(*fx);
}

TEST_CASE("电机驱动：默认工厂在 I2C 设备路径不存在时返回空壳", "[05][motor][driver]") {
    struct Fx {
        DeviceFactory factory;
        DeviceSpec spec{};
        DeviceShellPtr shell;
    };

    auto build_missing_path_spec = [] {
        auto fx = std::make_unique<Fx>();
        fx->factory = motor::drv2605l_factory();
        fx->spec = DeviceSpec{kTransaction, kI2c, "/dev/doll-no-such-i2c",
                              motor::kDrv2605lAddr, 0};
        return fx;
    };
    auto run_attach_missing_path = [](Fx& fx) {
        fx.shell = fx.factory(fx.spec);
    };
    auto expect_no_shell_on_missing_path = [](const Fx& fx) {
        REQUIRE_FALSE(fx.shell);
    };

    auto fx = build_missing_path_spec();
    run_attach_missing_path(*fx);
    expect_no_shell_on_missing_path(*fx);
}

TEST_CASE("电机映射：RTP 幅度线性量化到 0..127 并钳位", "[05][motor][pure]") {
    struct Fx {
        uint8_t zero = 0;
        uint8_t half = 0;
        uint8_t full = 0;
        uint8_t negative = 0;
        uint8_t over = 0;
        uint8_t nan_value = 0;
    };

    auto build_rtp_inputs = [] {
        return std::make_unique<Fx>();
    };
    auto run_rtp_conversion = [](Fx& fx) {
        fx.zero = motor::rtp_value(kZeroAmp);
        fx.half = motor::rtp_value(kHalfAmp);
        fx.full = motor::rtp_value(kFullAmp);
        fx.negative = motor::rtp_value(kNegativeAmp);
        fx.over = motor::rtp_value(kOverAmp);
        fx.nan_value = motor::rtp_value(std::numeric_limits<double>::quiet_NaN());
    };
    auto expect_rtp_bytes = [](const Fx& fx) {
        REQUIRE(fx.zero == 0);
        REQUIRE(fx.half == kRtpHalf);
        REQUIRE(fx.full == kRtpFull);
        REQUIRE(fx.negative == 0);
        REQUIRE(fx.over == kRtpFull);
        REQUIRE(fx.nan_value == 0);
    };

    auto fx = build_rtp_inputs();
    run_rtp_conversion(*fx);
    expect_rtp_bytes(*fx);
}
