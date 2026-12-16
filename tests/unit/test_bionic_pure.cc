#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "bionic.h"
#include "bionic_internal.h"

namespace {

constexpr std::array kAllEventRows{kTypeBionicSay, kTypeBionicMode, kTypeBionicModeTimer};
constexpr uint32_t kModeBitAwake = 1u << kModeAwake;
constexpr uint32_t kModeBitSleep = 1u << kModeSleep;
constexpr uint32_t kModeBitScared = 1u << kModeScared;
constexpr uint32_t kTouchPartEar = 1;

Trigger make_trigger(uint8_t source, uint32_t match, uint8_t kind, uint32_t mask) {
    return Trigger{source, match, kind, mask};
}

Action say_action(uint8_t reason) {
    Action action{};
    action.kind = kActSay;
    action.reason = reason;
    return action;
}

BehaviorRow make_row(Trigger when, std::vector<Action> then) {
    BehaviorRow row{};
    row.when = when;
    row.then = std::move(then);
    return row;
}

}

TEST_CASE("bionic：事件行落在 1050–1099 号段且编号唯一", "[bionic][contract]") {
    struct Fx {
        bool in_segment = false;
        bool unique = false;
    };

    auto build_event_rows = [] { return std::make_unique<Fx>(); };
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

TEST_CASE("bionic：1050–1052 事件号与 Qos 为文档契约", "[bionic][contract]") {
    struct Fx {
        bool event_ids = false;
        bool qos_rows = false;
        bool mode_consts = false;
        bool say_and_trigger_consts = false;
    };

    auto build_contract_snapshot = [] { return std::make_unique<Fx>(); };
    auto run_contract_checks = [](Fx& fx) {
        fx.event_ids = kTypeBionicSay == 1050u && kTypeBionicMode == 1051u &&
                       kTypeBionicModeTimer == 1052u;
        fx.qos_rows = kTypeBionicSay.qos == Qos::kBlock &&
                      kTypeBionicMode.qos == Qos::kBlock &&
                      kTypeBionicModeTimer.qos == Qos::kBlock;
        fx.mode_consts = kModeAwake == 1 && kModeSleep == 2 && kModeQuiet == 3 &&
                         kModeScared == 4 && kModeComfort == 5;
        fx.say_and_trigger_consts =
            kSayScared == 1 && kSayHappy == 2 && kSayRelieved == 3 &&
            kTrigTouch == 1 && kTrigDlgState == 2 && kTrigDlgCue == 3 &&
            kTrigModeTimer == 4;
    };
    auto expect_documented_contract = [](const Fx& fx) {
        static_assert(kTypeBionicSay == 1050u && kTypeBionicMode == 1051u &&
                      kTypeBionicModeTimer == 1052u);
        static_assert(kTypeBionicSay.qos == Qos::kBlock && kTypeBionicMode.qos == Qos::kBlock &&
                      kTypeBionicModeTimer.qos == Qos::kBlock);
        REQUIRE(fx.event_ids);
        REQUIRE(fx.qos_rows);
        REQUIRE(fx.mode_consts);
        REQUIRE(fx.say_and_trigger_consts);
    };

    auto fx = build_contract_snapshot();
    run_contract_checks(*fx);
    expect_documented_contract(*fx);
}

TEST_CASE("bionic：to_event 为 BionicSay 填入 1050 事件与负载", "[bionic][pure]") {
    struct Fx {
        BionicSay say{};
        Event event{};
    };

    auto build_say = [] {
        auto fx = std::make_unique<Fx>();
        fx->say = BionicSay{kSayScared, "你好", 123};
        return fx;
    };
    auto run_to_event = [](Fx& fx) { fx.event = bionic::to_event(fx.say, 7, 456); };
    auto expect_say_event = [](const Fx& fx) {
        REQUIRE(fx.event.type == kTypeBionicSay);
        REQUIRE(fx.event.pipe == 7u);
        REQUIRE(fx.event.ts_ns == 456u);
        REQUIRE(fx.event.def == &kTypeBionicSay);
        const auto* payload = std::any_cast<BionicSay>(&fx.event.payload);
        REQUIRE(payload != nullptr);
        REQUIRE(payload->reason == kSayScared);
        REQUIRE(payload->text == "你好");
    };

    auto fx = build_say();
    run_to_event(*fx);
    expect_say_event(*fx);
}

TEST_CASE("bionic：to_event 为 BionicMode 与 BionicModeTimer 填入对应事件号", "[bionic][pure]") {
    struct Fx {
        Event mode_event{};
        Event timer_event{};
    };

    auto build_payloads = [] { return std::make_unique<Fx>(); };
    auto run_to_event = [](Fx& fx) {
        fx.mode_event = bionic::to_event(BionicMode{kModeAwake, 11}, 8, 12);
        fx.timer_event = bionic::to_event(BionicModeTimer{kModeScared, 13}, 9, 14);
    };
    auto expect_events = [](const Fx& fx) {
        REQUIRE(fx.mode_event.type == kTypeBionicMode);
        REQUIRE(fx.mode_event.pipe == 8u);
        REQUIRE(fx.mode_event.ts_ns == 12u);
        REQUIRE(fx.mode_event.def == &kTypeBionicMode);
        REQUIRE(fx.timer_event.type == kTypeBionicModeTimer);
        REQUIRE(fx.timer_event.pipe == 9u);
        REQUIRE(fx.timer_event.ts_ns == 14u);
        REQUIRE(fx.timer_event.def == &kTypeBionicModeTimer);
    };

    auto fx = build_payloads();
    run_to_event(*fx);
    expect_events(*fx);
}

TEST_CASE("bionic：lookup_behavior 精确 match/kind 优先于 0 通配行", "[bionic][pure]") {
    struct Fx {
        std::vector<BehaviorRow> table;
        const BehaviorRow* hit = nullptr;
        Trigger query{};
    };

    auto build_table_with_wildcard_first = [] {
        auto fx = std::make_unique<Fx>();
        fx->table.push_back(make_row(make_trigger(kTrigTouch, 0, 0, 0),
                                     {say_action(kSayHappy)}));
        fx->table.push_back(make_row(make_trigger(kTrigTouch, kTouchPartEar, kTouchDown, 0),
                                     {say_action(kSayScared)}));
        fx->table.reserve(4);
        return fx;
    };
    auto run_lookup = [](Fx& fx) {
        fx.query = make_trigger(kTrigTouch, kTouchPartEar, kTouchDown, kModeBitAwake);
        fx.hit = bionic::lookup_behavior(fx.table, fx.query, kModeBitAwake);
    };
    auto expect_exact_row = [](const Fx& fx) {
        REQUIRE(fx.hit != nullptr);
        REQUIRE(fx.hit == &fx.table[1]);
    };

    auto fx = build_table_with_wildcard_first();
    run_lookup(*fx);
    expect_exact_row(*fx);
}

TEST_CASE("bionic：lookup_behavior 过滤 mode_mask 并首个精确命中即停", "[bionic][pure]") {
    struct Fx {
        std::vector<BehaviorRow> table;
        const BehaviorRow* hit = nullptr;
    };

    auto build_ordered_rows = [] {
        auto fx = std::make_unique<Fx>();
        fx->table.reserve(4);
        fx->table.push_back(make_row(make_trigger(kTrigTouch, kTouchPartEar, kTouchDown, kModeBitSleep),
                                     {say_action(kSayScared)}));
        fx->table.push_back(make_row(make_trigger(kTrigTouch, kTouchPartEar, kTouchDown, kModeBitAwake),
                                     {say_action(kSayHappy)}));
        fx->table.push_back(make_row(make_trigger(kTrigTouch, kTouchPartEar, kTouchDown, kModeBitAwake),
                                     {say_action(kSayRelieved)}));
        return fx;
    };
    auto run_lookup = [](Fx& fx) {
        fx.hit = bionic::lookup_behavior(fx.table,
                                         make_trigger(kTrigTouch, kTouchPartEar, kTouchDown, kModeBitAwake),
                                         kModeBitAwake);
    };
    auto expect_first_awake_row = [](const Fx& fx) {
        REQUIRE(fx.hit != nullptr);
        REQUIRE(fx.hit == &fx.table[1]);
    };

    auto fx = build_ordered_rows();
    run_lookup(*fx);
    expect_first_awake_row(*fx);
}

TEST_CASE("bionic：lookup_behavior 无行可配返回 nullptr", "[bionic][pure]") {
    struct Fx {
        std::vector<BehaviorRow> table;
        const BehaviorRow* hit = nullptr;
    };

    auto build_sleep_only_table = [] {
        auto fx = std::make_unique<Fx>();
        fx->table.push_back(make_row(make_trigger(kTrigTouch, kTouchPartEar, kTouchDown, kModeBitSleep),
                                     {say_action(kSayScared)}));
        return fx;
    };
    auto run_lookup = [](Fx& fx) {
        fx.hit = bionic::lookup_behavior(fx.table,
                                         make_trigger(kTrigTouch, 99, kTouchDown, kModeBitAwake),
                                         kModeBitAwake);
    };
    auto expect_no_row = [](const Fx& fx) { REQUIRE(fx.hit == nullptr); };

    auto fx = build_sleep_only_table();
    run_lookup(*fx);
    expect_no_row(*fx);
}

TEST_CASE("bionic：一期默认表含五种模式与惊吓/舒服限时退出", "[bionic][pure]") {
    struct Fx {
        std::vector<ModeRow> modes;
        std::vector<BehaviorRow> table;
        bool awake = false;
        bool scared_exit = false;
        bool comfort_exit = false;
    };

    auto build_default_tables = [] { return std::make_unique<Fx>(); };
    auto run_inspect_defaults = [](Fx& fx) {
        fx.modes = bionic::make_default_mode_table();
        fx.table = bionic::make_default_behavior_table();
        fx.awake = fx.modes.size() >= 1 && fx.modes[0].mode == kModeAwake &&
                   !fx.modes[0].exit.has_value();
        for (const auto& row : fx.modes) {
            if (row.mode == kModeScared)
                fx.scared_exit = row.exit.has_value() && row.exit->ttl_ms > 0 &&
                                 row.exit->next_mode == kModeAwake;
            if (row.mode == kModeComfort)
                fx.comfort_exit = row.exit.has_value() && row.exit->ttl_ms > 0 &&
                                  row.exit->next_mode == kModeAwake;
        }
    };
    auto expect_default_tables = [](const Fx& fx) {
        REQUIRE(fx.modes.size() == 5);
        REQUIRE(fx.table.size() == 7);
        REQUIRE(fx.awake);
        REQUIRE(fx.scared_exit);
        REQUIRE(fx.comfort_exit);
    };

    auto fx = build_default_tables();
    run_inspect_defaults(*fx);
    expect_default_tables(*fx);
}
