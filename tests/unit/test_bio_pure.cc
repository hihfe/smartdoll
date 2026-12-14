// 07 仿生设备服务纯函数单测（白盒：bio_internal.h）：事件行、BPM/温度换算、
// 迟滞闭环、呼吸曲线、触摸归一化/去抖、动作库与节律表查行。
// 全部用例为 Arrange-Act-Assert 三段式，每段一个具名函数（规范见 doc/testing.md）。
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "bio.h"
#include "bio_internal.h"

namespace {

constexpr uint64_t kSecondNs = 1'000'000'000ull;
constexpr uint64_t kNowNs = 1'000'000'000ull;
constexpr uint64_t kCalmBpm = 60;
constexpr uint64_t kExcitedBpm = 120;
constexpr double kBodyRaw = 592;       // 37.0 / kTempLsbC
constexpr double kBodyCelsius = 37.0;
constexpr double kTargetC = 37.0;
constexpr double kWindowC = 0.5;
constexpr double kCurveAmp = 0.5;
constexpr uint32_t kTouchPad = 2;
constexpr uint64_t kTouchTimeNs = 42;
constexpr uint64_t kReleaseTimeNs = 43;
constexpr double kBelowTargetC = kTargetC - 1.0;
constexpr double kInsideLowC = kTargetC - 0.2;
constexpr double kInsideHighC = kTargetC + 0.2;
constexpr double kAboveTargetC = kTargetC + 0.8;
constexpr uint32_t kTouchPart = 7;
constexpr uint64_t kDebounceNs = 20'000'000;
constexpr uint64_t kMergeNs = 30'000'000;

// 编译期审查表：按 doc/testing.md 规则 8 置于文件作用域，三段同域可见。
constexpr std::array kAllEventRows{kTypeSvcState,  kTypeSvcError, kTypeSvcDone,
                                   kTypeTouch,     kTypeBreathTick,
                                   kTypeTempReport, kTypeHeartTick};

bio::BreathCurve sine_curve(uint64_t period_ns, double amp) {
    return bio::BreathCurve{"calm", period_ns, amp, bio::kShapeSine};
}

bio::TouchState touch_state() {
    bio::TouchState state;
    state.debounce_ns = kDebounceNs;
    state.merge_ns = kMergeNs;
    state.part_map = {{kTouchPad, kTouchPart}};
    return state;
}

SvcReq req_with_args(std::string args) {
    return SvcReq{kSvcMotion, "play", std::move(args), 1};
}

}  // namespace

TEST_CASE("07：事件行落在 600–699 号段且编号唯一", "[07][bio][contract]") {
    struct Fx {
        bool in_segment = false;
        bool unique = false;
    };

    auto build_event_rows = [] {
        return std::make_unique<Fx>();
    };
    auto run_policy_checks = [](Fx& fx) {
        fx.in_segment = rows_in_segments(kAllEventRows);
        fx.unique = rows_unique(kAllEventRows);
    };
    auto expect_rows_valid = [](const Fx& fx) {
        static_assert(rows_in_segments(kAllEventRows));
        static_assert(rows_unique(kAllEventRows));
        REQUIRE(fx.in_segment);
        REQUIRE(fx.unique);
    };

    auto fx = build_event_rows();
    run_policy_checks(*fx);
    expect_rows_valid(*fx);
}

TEST_CASE("07：事件号、Qos、SvcId、SvcErr 与文档契约一致", "[07][bio][contract]") {
    struct Fx {
        bool event_ids = false;
        bool qos_rows = false;
        bool service_ids = false;
        bool error_codes = false;
    };

    auto build_contract_snapshot = [] {
        return std::make_unique<Fx>();
    };
    auto run_contract_checks = [](Fx& fx) {
        fx.event_ids = kTypeSvcState == 600u && kTypeSvcError == 601u && kTypeSvcDone == 602u &&
                       kTypeTouch == 610u && kTypeBreathTick == 640u &&
                       kTypeTempReport == 670u && kTypeHeartTick == 690u;
        fx.qos_rows = kTypeSvcState.qos == Qos::kBlock && kTypeSvcError.qos == Qos::kBlock &&
                      kTypeSvcDone.qos == Qos::kBlock && kTypeTouch.qos == Qos::kBlock &&
                      kTypeTempReport.qos == Qos::kBlock &&
                      kTypeBreathTick.qos == Qos::kDropCount &&
                      kTypeHeartTick.qos == Qos::kDropCount;
        fx.service_ids = kSvcTouch == 1 && kSvcBreath == 2 && kSvcTemp == 3 &&
                         kSvcMotion == 4 && kSvcHeart == 5;
        fx.error_codes = int32_t(SvcErr::kOk) == 0 && int32_t(SvcErr::kNoSuchVerb) == -1 &&
                         int32_t(SvcErr::kNoSuchAsset) == -2 &&
                         int32_t(SvcErr::kBadArgs) == -3 && int32_t(SvcErr::kBusy) == -4 &&
                         int32_t(SvcErr::kDead) == -5 && int32_t(SvcErr::kCancelled) == -6;
    };
    auto expect_documented_contract = [](const Fx& fx) {
        static_assert(kTypeSvcState == 600u && kTypeSvcError == 601u && kTypeSvcDone == 602u);
        static_assert(kTypeTouch == 610u && kTypeBreathTick == 640u);
        static_assert(kTypeTempReport == 670u && kTypeHeartTick == 690u);
        static_assert(kTypeSvcState.qos == Qos::kBlock && kTypeBreathTick.qos == Qos::kDropCount);
        static_assert(kSvcTouch == 1 && kSvcHeart == 5);
        static_assert(int32_t(SvcErr::kOk) == 0 && int32_t(SvcErr::kCancelled) == -6);
        REQUIRE(fx.event_ids);
        REQUIRE(fx.qos_rows);
        REQUIRE(fx.service_ids);
        REQUIRE(fx.error_codes);
    };

    auto fx = build_contract_snapshot();
    run_contract_checks(*fx);
    expect_documented_contract(*fx);
}

TEST_CASE("07：heater_action 把加热状态翻成加热片动作号", "[07][bio][pure]") {
    struct Fx {
        uint32_t on = 0;
        uint32_t off = 0;
    };

    auto build_heating_states = [] {
        return std::make_unique<Fx>();
    };
    auto run_action_conversion = [](Fx& fx) {
        fx.on = bio::heater_action(true);
        fx.off = bio::heater_action(false);
    };
    auto expect_heat_actions = [](const Fx& fx) {
        REQUIRE(fx.on == bio::kActionHeatOn);
        REQUIRE(fx.off == bio::kActionHeatOff);
    };

    auto fx = build_heating_states();
    run_action_conversion(*fx);
    expect_heat_actions(*fx);
}

TEST_CASE("07：heart_period_ns 把 BPM 换算成纳秒周期，0 BPM 无周期", "[07][bio][pure]") {
    struct Fx {
        uint64_t calm = 0;
        uint64_t excited = 0;
        uint64_t invalid = 0;
    };

    auto build_bpm_inputs = [] {
        return std::make_unique<Fx>();
    };
    auto run_period_conversion = [](Fx& fx) {
        fx.calm = bio::heart_period_ns(kCalmBpm);
        fx.excited = bio::heart_period_ns(kExcitedBpm);
        fx.invalid = bio::heart_period_ns(0);
    };
    auto expect_nanosecond_period = [](const Fx& fx) {
        REQUIRE(fx.calm == kSecondNs);
        REQUIRE(fx.excited == kSecondNs / 2);
        REQUIRE(fx.invalid == 0);
    };

    auto fx = build_bpm_inputs();
    run_period_conversion(*fx);
    expect_nanosecond_period(*fx);
}

TEST_CASE("07：temp_convert 按 1/16°C 系数把原始读数换成摄氏", "[07][bio][pure]") {
    struct Fx {
        double body = 0;
        double zero = 0;
    };

    auto build_raw_readings = [] {
        return std::make_unique<Fx>();
    };
    auto run_conversion = [](Fx& fx) {
        fx.body = bio::temp_convert(kBodyRaw);
        fx.zero = bio::temp_convert(0);
    };
    auto expect_celsius = [](const Fx& fx) {
        REQUIRE(fx.body == kBodyCelsius);
        REQUIRE(fx.zero == 0.0);
    };

    auto fx = build_raw_readings();
    run_conversion(*fx);
    expect_celsius(*fx);
}

TEST_CASE("07：hysteresis 在迟滞窗内保持、越过上下界才翻转", "[07][bio][pure]") {
    struct Fx {
        bool off_below = false;
        bool off_inside = false;
        bool on_inside = false;
        bool on_above = false;
        bool off_lower_edge = false;
        bool on_upper_edge = false;
    };

    auto build_temperature_points = [] {
        return std::make_unique<Fx>();
    };
    auto run_hysteresis = [](Fx& fx) {
        fx.off_below = bio::hysteresis(kBelowTargetC, kTargetC, kWindowC, false);
        fx.off_inside = bio::hysteresis(kInsideLowC, kTargetC, kWindowC, false);
        fx.on_inside = bio::hysteresis(kInsideHighC, kTargetC, kWindowC, true);
        fx.on_above = bio::hysteresis(kAboveTargetC, kTargetC, kWindowC, true);
        fx.off_lower_edge = bio::hysteresis(kTargetC - kWindowC, kTargetC, kWindowC, false);
        fx.on_upper_edge = bio::hysteresis(kTargetC + kWindowC, kTargetC, kWindowC, true);
    };
    auto expect_window_decisions = [](const Fx& fx) {
        REQUIRE(fx.off_below);
        REQUIRE_FALSE(fx.off_inside);
        REQUIRE(fx.on_inside);
        REQUIRE_FALSE(fx.on_above);
        REQUIRE_FALSE(fx.off_lower_edge);
        REQUIRE(fx.on_upper_edge);
    };

    auto fx = build_temperature_points();
    run_hysteresis(*fx);
    expect_window_decisions(*fx);
}

TEST_CASE("07：breath_curve 相位零点为 0、半周期为幅度、整周期回零", "[07][bio][pure]") {
    struct Fx {
        bio::BreathCurve curve = sine_curve(4 * kSecondNs, kCurveAmp);
        uint64_t anchor = kNowNs;
        double at_start = 0;
        double at_half = 0;
        double at_full = 0;
    };

    auto build_curve = [] {
        return std::make_unique<Fx>();
    };
    auto run_phase_sampling = [](Fx& fx) {
        fx.at_start = bio::breath_curve(fx.curve, 1.0, fx.anchor, fx.anchor);
        fx.at_half = bio::breath_curve(fx.curve, 1.0, fx.anchor, fx.anchor + 2 * kSecondNs);
        fx.at_full = bio::breath_curve(fx.curve, 1.0, fx.anchor, fx.anchor + 4 * kSecondNs);
    };
    auto expect_sine_shape = [](const Fx& fx) {
        REQUIRE(fx.at_start == Catch::Approx(0.0));
        REQUIRE(fx.at_half == Catch::Approx(kCurveAmp));
        REQUIRE(fx.at_full == Catch::Approx(0.0));
    };

    auto fx = build_curve();
    run_phase_sampling(*fx);
    expect_sine_shape(*fx);
}

TEST_CASE("07：normalize_touch 按电极映射出部位与按下/抬起", "[07][bio][pure]") {
    struct Fx {
        bio::TouchState state = touch_state();
        DeviceEventInfo down{5, bio::touch_code(kTouchPad, true), kTouchTimeNs};
        DeviceEventInfo up{5, bio::touch_code(kTouchPad, false), kReleaseTimeNs};
        std::optional<TouchPoint> down_point;
        std::optional<TouchPoint> up_point;
    };

    auto build_touch_state = [] {
        return std::make_unique<Fx>();
    };
    auto run_normalization = [](Fx& fx) {
        fx.down_point = bio::normalize_touch(fx.down, fx.state);
        fx.up_point = bio::normalize_touch(fx.up, fx.state);
    };
    auto expect_mapped_points = [](const Fx& fx) {
        REQUIRE(fx.down_point.has_value());
        REQUIRE(fx.down_point->part == kTouchPart);
        REQUIRE(fx.down_point->kind == kTouchDown);
        REQUIRE(fx.down_point->t_ns == kTouchTimeNs);
        REQUIRE(fx.up_point.has_value());
        REQUIRE(fx.up_point->part == kTouchPart);
        REQUIRE(fx.up_point->kind == kTouchUp);
    };

    auto fx = build_touch_state();
    run_normalization(*fx);
    expect_mapped_points(*fx);
}

TEST_CASE("07：normalize_touch 对映射表外的电极返回空", "[07][bio][pure]") {
    struct Fx {
        bio::TouchState state = touch_state();
        DeviceEventInfo unknown{5, bio::touch_code(9, true), kTouchTimeNs};
        std::optional<TouchPoint> point;
    };

    auto build_unknown_pad = [] {
        return std::make_unique<Fx>();
    };
    auto run_normalization = [](Fx& fx) {
        fx.point = bio::normalize_touch(fx.unknown, fx.state);
    };
    auto expect_unmapped_pad_dropped = [](const Fx& fx) {
        REQUIRE_FALSE(fx.point.has_value());
    };

    auto fx = build_unknown_pad();
    run_normalization(*fx);
    expect_unmapped_pad_dropped(*fx);
}

TEST_CASE("07：debounce 去抖窗内重复按下被抑制、合并窗后放行", "[07][bio][pure]") {
    struct Fx {
        bio::TouchState state = touch_state();
        TouchPoint down{TouchPoint{kTouchPart, bio::touch_code(kTouchPad, true), kTouchDown, 0}};
        TouchPoint up{TouchPoint{kTouchPart, bio::touch_code(kTouchPad, false), kTouchUp, 0}};
        bool inside_debounce = true;
        bool inside_merge = true;
        bool after_merge = false;
        bool release_always = false;
    };

    auto build_last_touch = [] {
        auto fx = std::make_unique<Fx>();
        fx->state.last_ns = kNowNs;
        fx->state.last_part = kTouchPart;
        return fx;
    };
    auto run_debounce_checks = [](Fx& fx) {
        fx.inside_debounce = bio::debounce(fx.state, fx.down, kNowNs + kDebounceNs / 2);
        fx.inside_merge = bio::debounce(fx.state, fx.down, kNowNs + kDebounceNs);
        fx.after_merge = bio::debounce(fx.state, fx.down, kNowNs + kMergeNs + 1);
        fx.release_always = bio::debounce(fx.state, fx.up, kNowNs + 1);
    };
    auto expect_window_decisions = [](const Fx& fx) {
        REQUIRE_FALSE(fx.inside_debounce);
        REQUIRE_FALSE(fx.inside_merge);
        REQUIRE(fx.after_merge);
        REQUIRE(fx.release_always);
    };

    auto fx = build_last_touch();
    run_debounce_checks(*fx);
    expect_window_decisions(*fx);
}

TEST_CASE("07：lookup_move 按名字查动作库，缺名回 kNoSuchAsset", "[07][bio][pure]") {
    struct Fx {
        std::map<std::string, bio::Move> moves = {
            {"wink_ear", {"wink_ear", {{ActuatorCommand{0, 1, 0.6, 0}, 0}}}}};
        std::string_view found_name;
        int32_t missing_status = 0;
    };

    auto build_move_library = [] {
        return std::make_unique<Fx>();
    };
    auto run_lookup = [](Fx& fx) {
        auto found = bio::lookup_move(fx.moves, req_with_args(R"({"name":"wink_ear"})"));
        fx.found_name = found ? (*found)->name : std::string_view{};
        auto missing = bio::lookup_move(fx.moves, req_with_args(R"({"name":"nope"})"));
        fx.missing_status = missing ? 0 : missing.error();
    };
    auto expect_move_and_error = [](const Fx& fx) {
        REQUIRE(fx.found_name == "wink_ear");
        REQUIRE(fx.missing_status == int32_t(SvcErr::kNoSuchAsset));
    };

    auto fx = build_move_library();
    run_lookup(*fx);
    expect_move_and_error(*fx);
}

TEST_CASE("07：lookup_rate 按名字查节律表，缺名返回空", "[07][bio][pure]") {
    struct Fx {
        std::map<std::string, bio::HeartRateRow> rates = {{"calm", {"calm", 60, 0.6, 1}}};
        std::optional<bio::HeartRateRow> found;
        std::optional<bio::HeartRateRow> missing;
    };

    auto build_rate_library = [] {
        return std::make_unique<Fx>();
    };
    auto run_lookup = [](Fx& fx) {
        SvcReq calm_req{kSvcHeart, "rate", R"({"name":"calm"})", 1};
        SvcReq unknown_req{kSvcHeart, "rate", R"({"name":"nope"})", 1};
        fx.found = bio::lookup_rate(fx.rates, calm_req);
        fx.missing = bio::lookup_rate(fx.rates, unknown_req);
    };
    auto expect_rate_and_empty = [](const Fx& fx) {
        REQUIRE(fx.found.has_value());
        REQUIRE(fx.found->bpm == kCalmBpm);
        REQUIRE_FALSE(fx.missing.has_value());
    };

    auto fx = build_rate_library();
    run_lookup(*fx);
    expect_rate_and_empty(*fx);
}

TEST_CASE("07：lookup_move 对缺 name 的非法参数回 kBadArgs", "[07][bio][pure]") {
    struct Fx {
        std::map<std::string, bio::Move> moves = {
            {"wink_ear", {"wink_ear", {{ActuatorCommand{0, 1, 0.6, 0}, 0}}}}};
        int32_t status = 0;
    };

    auto build_move_library = [] {
        return std::make_unique<Fx>();
    };
    auto run_lookup_without_name = [](Fx& fx) {
        auto result = bio::lookup_move(fx.moves, req_with_args(R"({"other":"wink_ear"})"));
        fx.status = result ? 0 : result.error();
    };
    auto expect_bad_args = [](const Fx& fx) {
        REQUIRE(fx.status == int32_t(SvcErr::kBadArgs));
    };

    auto fx = build_move_library();
    run_lookup_without_name(*fx);
    expect_bad_args(*fx);
}
