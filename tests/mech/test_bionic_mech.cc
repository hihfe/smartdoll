#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "bio.h"
#include "bio_internal.h"
#include "bionic.h"
#include "bionic_internal.h"
#include "common/fake_device.h"
#include "common/fixture.h"
#include "common/mock_bionic_devices.h"
#include "dlg.h"
#include "ipc.h"
#include "ipc_internal.h"
#include "tmr.h"
#include "txio.h"

using namespace doll::test;

namespace {

constexpr auto kWait = std::chrono::milliseconds(3000);
constexpr uint32_t kEarPart = 1;
constexpr uint32_t kUnknownPart = 99;
constexpr uint8_t kPatAction = 3;

std::atomic<int> g_bionic_sock{0};

struct BionicHarness {
    LoopFixture loop;
    TimerPtr    timer;
    IpcPtr      hub_ipc;
    IpcPtr      bion_ipc;
    TxnIoPtr    txn;
    EventBox    hub_box;
    BioPtr      bio;
    bionic::BionicPtr bb;
    MockBionicDevices devices;
    BioDevices  ids;
    PeerId      hub_peer = 0;
    std::string path;

    BionicHarness()
        : timer(tmr::create(*loop.d)),
          hub_ipc(ipc::create(*loop.d, *timer)),
          bion_ipc(ipc::create(*loop.d, *timer)),
          txn(txio::create(*loop.d, *timer, *bion_ipc)),
          hub_box(*loop.d),
          bio(bio::create(*loop.d, *timer, *bion_ipc, *txn)) {
        path = "/tmp/doll-bionic-" + std::to_string(::getpid()) + "-" +
               std::to_string(g_bionic_sock.fetch_add(1)) + ".sock";
        ipc::listen(*hub_ipc, path, hub_box.pipe());
        bb = bionic::create(*bio, *loop.d, *timer, *bion_ipc, kNoPipe);
        ids = devices.attach_all(*txn, bio::inbox(*bio));
        bio::bind(*bio, ids);
        hub_peer = ipc::connect(*bion_ipc, path, bionic::inbox(*bb));
        bionic::bind_hub(*bb, hub_peer);
        (void)wait_until([&] { return ipc::peer_ids(*hub_ipc).size() == 1; }, kWait);
    }

    ~BionicHarness() {
        if (bb) bionic::stop(*bb);
        if (bio) bio::stop(*bio);
        if (txn) txio::stop(*txn);
        if (bion_ipc) ipc::stop(*bion_ipc);
        if (hub_ipc) ipc::stop(*hub_ipc);
    }

    bool start_service(SvcId svc) {
        return bio::start(*bio, svc, bionic::inbox(*bb));
    }

    void post(Event ev) { disp::post(*loop.d, std::move(ev)); }
};

Event make_touch_event(PipeId pipe, uint32_t part, uint8_t kind) {
    Event ev{};
    const uint64_t now = clock_ns();
    ev.type = kTypeTouch;
    ev.source = 0;
    ev.pipe = pipe;
    ev.ts_ns = now;
    ev.def = &kTypeTouch;
    ev.payload = TouchPoint{part, 0, kind, now};
    return ev;
}

Event make_svc_state_event(PipeId pipe, SvcId svc, uint8_t state) {
    Event ev{};
    const uint64_t now = clock_ns();
    ev.type = kTypeSvcState;
    ev.pipe = pipe;
    ev.ts_ns = now;
    ev.def = &kTypeSvcState;
    ev.payload = SvcStateInfo{svc, state, 0, now};
    return ev;
}

std::vector<nlohmann::json> notifications(const EventBox& box) {
    std::vector<nlohmann::json> out;
    for (const auto& ev : box.all()) {
        if (ev.type != kTypeIpcNotify) continue;
        const auto& view = std::any_cast<const IpcMessageView&>(ev.payload);
        auto parsed = nlohmann::json::parse(view.body, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) continue;
        out.push_back(std::move(parsed));
    }
    return out;
}

std::optional<nlohmann::json> find_notify(const EventBox& box, int event_id, int field_mode = -1,
                                          int mode_value = -1) {
    for (const auto& parsed : notifications(box)) {
        if (parsed.value("ev", 0) != event_id) continue;
        if (field_mode >= 0 && parsed.value("mode", -1) != mode_value) continue;
        return parsed;
    }
    return std::nullopt;
}

std::optional<nlohmann::json> wait_notify(const EventBox& box, int event_id,
                                          std::chrono::milliseconds timeout,
                                          int field_mode = -1, int mode_value = -1) {
    std::optional<nlohmann::json> found;
    (void)wait_until([&] {
        found = find_notify(box, event_id, field_mode, mode_value);
        return found.has_value();
    }, timeout);
    return found;
}

void override_ttl(BionicHarness& h, uint8_t mode, uint32_t ttl_ms) {
    for (auto& row : h.bb->modes) {
        if (row.mode == mode && row.exit.has_value()) row.exit->ttl_ms = ttl_ms;
    }
}

Action say_action(uint8_t reason) {
    Action action{};
    action.kind = kActSay;
    action.reason = reason;
    return action;
}

}

TEST_CASE("bionic：enter_mode 广播 1051 并更新当前模式", "[bionic][mech]") {
    struct Fx {
        std::unique_ptr<BionicHarness> h;
        uint8_t mode = 0;
        std::optional<nlohmann::json> notify;
    };

    auto build_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BionicHarness>();
        return fx;
    };
    auto run_enter_awake = [](Fx& fx) {
        bionic::enter_mode(*fx.h->bb, kModeAwake);
        fx.mode = bionic::current_mode(*fx.h->bb);
        fx.notify = wait_notify(fx.h->hub_box, kTypeBionicMode, kWait, 0, kModeAwake);
    };
    auto expect_mode_broadcast = [](const Fx& fx) {
        REQUIRE(fx.mode == kModeAwake);
        REQUIRE(fx.notify.has_value());
        REQUIRE((*fx.notify)["mode"] == kModeAwake);
    };

    auto fx = build_harness();
    run_enter_awake(*fx);
    expect_mode_broadcast(*fx);
}

TEST_CASE("bionic：清醒被摸进入舒服模式，下发 pat 并广播 1051 与 1050", "[bionic][mech]") {
    struct Fx {
        std::unique_ptr<BionicHarness> h;
        bool started = false;
        bool pat_called = false;
        std::optional<nlohmann::json> mode_notify;
        std::optional<nlohmann::json> say_notify;
        uint8_t mode = 0;
        uint32_t action = 0;
    };

    auto build_awake_motion = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BionicHarness>();
        return fx;
    };
    auto run_touch = [](Fx& fx) {
        fx.started = fx.h->start_service(kSvcMotion);
        fx.h->post(make_touch_event(bionic::inbox(*fx.h->bb), kEarPart, kTouchDown));
        fx.pat_called = wait_until([&] {
            return fx.h->devices.motion->command_calls.load() >= 1;
        }, kWait);
        fx.mode_notify = wait_notify(fx.h->hub_box, kTypeBionicMode, kWait, 0, kModeComfort);
        fx.say_notify = wait_notify(fx.h->hub_box, kTypeBionicSay, kWait);
        fx.mode = bionic::current_mode(*fx.h->bb);
        fx.action = fx.h->devices.motion->last_action.load();
    };
    auto expect_comfort_reflex = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.pat_called);
        REQUIRE(fx.mode == kModeComfort);
        REQUIRE(fx.action == kPatAction);
        REQUIRE(fx.mode_notify.has_value());
        REQUIRE(fx.say_notify.has_value());
        REQUIRE((*fx.say_notify)["reason"] == kSayHappy);
    };

    auto fx = build_awake_motion();
    run_touch(*fx);
    expect_comfort_reflex(*fx);
}

TEST_CASE("bionic：睡觉时摸左耳进入惊吓，TTL 到期回清醒", "[bionic][mech]") {
    struct Fx {
        std::unique_ptr<BionicHarness> h;
        bool started = false;
        bool scared_called = false;
        bool saw_scared = false;
        bool saw_say = false;
        bool back_awake = false;
        uint8_t mode = kModeSleep;
        uint32_t action = 0;
        std::optional<nlohmann::json> say_notify;
    };

    auto build_sleep = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BionicHarness>();
        override_ttl(*fx->h, kModeScared, 30);
        return fx;
    };
    auto run_sleep_touch = [](Fx& fx) {
        fx.started = fx.h->start_service(kSvcMotion);
        bionic::enter_mode(*fx.h->bb, kModeSleep);
        fx.h->post(make_touch_event(bionic::inbox(*fx.h->bb), kEarPart, kTouchDown));
        fx.scared_called = wait_until([&] {
            return fx.h->devices.motion->last_action.load() == 5;
        }, kWait);
        fx.action = fx.h->devices.motion->last_action.load();
        fx.saw_scared = wait_notify(fx.h->hub_box, kTypeBionicMode, kWait, 0, kModeScared).has_value();
        fx.say_notify = wait_notify(fx.h->hub_box, kTypeBionicSay, kWait);
        fx.saw_say = fx.say_notify.has_value();
        fx.back_awake = wait_until([&] {
            return bionic::current_mode(*fx.h->bb) == kModeAwake;
        }, kWait);
        (void)wait_notify(fx.h->hub_box, kTypeBionicMode, kWait, 0, kModeAwake);
        fx.mode = bionic::current_mode(*fx.h->bb);
    };
    auto expect_scared_then_awake = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.scared_called);
        REQUIRE(fx.action == 5);
        REQUIRE(fx.saw_scared);
        REQUIRE(fx.saw_say);
        REQUIRE(fx.say_notify.has_value());
        REQUIRE((*fx.say_notify)["reason"] == kSayScared);
        REQUIRE(fx.back_awake);
        REQUIRE(fx.mode == kModeAwake);
    };

    auto fx = build_sleep();
    run_sleep_touch(*fx);
    expect_scared_then_awake(*fx);
}

TEST_CASE("bionic：服务降级时跳过命中降级服务的 Bio 动作", "[bionic][mech]") {
    struct Fx {
        std::unique_ptr<BionicHarness> h;
        bool started = false;
        uint64_t skipped = 0;
        int commands = 0;
        std::optional<nlohmann::json> say_notify;
    };

    auto build_with_degraded_motion = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BionicHarness>();
        return fx;
    };
    auto run_degraded_touch = [](Fx& fx) {
        fx.started = fx.h->start_service(kSvcMotion);
        fx.h->post(make_svc_state_event(bionic::inbox(*fx.h->bb), kSvcMotion, kSvcDegraded));
        fx.h->post(make_touch_event(bionic::inbox(*fx.h->bb), kEarPart, kTouchDown));
        fx.say_notify = wait_notify(fx.h->hub_box, kTypeBionicSay, kWait);
        (void)wait_notify(fx.h->hub_box, kTypeBionicMode, kWait, 0, kModeComfort);
        fx.skipped = bionic::skipped_action_count(*fx.h->bb);
        fx.commands = fx.h->devices.motion->command_calls.load();
    };
    auto expect_motion_skipped = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.skipped >= 2);
        REQUIRE(fx.commands == 0);
        REQUIRE(fx.say_notify.has_value());
    };

    auto fx = build_with_degraded_motion();
    run_degraded_touch(*fx);
    expect_motion_skipped(*fx);
}

TEST_CASE("bionic：查表未命中不动作并计数，当前模式不变", "[bionic][mech]") {
    struct Fx {
        std::unique_ptr<BionicHarness> h;
        uint64_t before = 0;
        uint64_t after = 0;
        uint8_t mode = 0;
    };

    auto build_sleep = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BionicHarness>();
        return fx;
    };
    auto run_unknown_touch = [](Fx& fx) {
        bionic::enter_mode(*fx.h->bb, kModeSleep);
        (void)wait_notify(fx.h->hub_box, kTypeBionicMode, kWait, 0, kModeSleep);
        fx.before = bionic::dropped_event_count(*fx.h->bb);
        fx.h->post(make_touch_event(bionic::inbox(*fx.h->bb), kUnknownPart, kTouchDown));
        (void)wait_until([&] {
            return bionic::dropped_event_count(*fx.h->bb) > fx.before;
        }, kWait);
        fx.after = bionic::dropped_event_count(*fx.h->bb);
        fx.mode = bionic::current_mode(*fx.h->bb);
    };
    auto expect_drop_and_same_mode = [](const Fx& fx) {
        REQUIRE(fx.after == fx.before + 1);
        REQUIRE(fx.mode == kModeSleep);
    };

    auto fx = build_sleep();
    run_unknown_touch(*fx);
    expect_drop_and_same_mode(*fx);
}

TEST_CASE("bionic：1000 会话状态 notify 信封按行为表翻译为 1050 说话", "[bionic][mech]") {
    struct Fx {
        std::unique_ptr<BionicHarness> h;
        std::optional<nlohmann::json> say_notify;
    };

    auto build_row = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BionicHarness>();
        BehaviorRow row{};
        row.when = Trigger{kTrigDlgState, kDlgSpeaking, 0, 1u << kModeAwake};
        row.then = {say_action(kSayRelieved)};
        fx->h->bb->table.push_back(row);
        return fx;
    };
    auto run_notify = [](Fx& fx) {
        IpcMessageView view{};
        view.body = R"({"ev":1000,"session":9,"state":3,"turn_seq":1,"ts":77})";
        Event ev{};
        ev.type = kTypeIpcNotify;
        ev.pipe = bionic::inbox(*fx.h->bb);
        ev.ts_ns = clock_ns();
        ev.def = &kTypeIpcNotify;
        ev.payload = view;
        fx.h->post(std::move(ev));
        fx.say_notify = wait_notify(fx.h->hub_box, kTypeBionicSay, kWait);
    };
    auto expect_translated_say = [](const Fx& fx) {
        REQUIRE(fx.say_notify.has_value());
        REQUIRE((*fx.say_notify)["reason"] == kSayRelieved);
    };

    auto fx = build_row();
    run_notify(*fx);
    expect_translated_say(*fx);
}

TEST_CASE("bionic：模式 TTL 无行为行时回退 exit.next_mode", "[bionic][mech]") {
    struct Fx {
        std::unique_ptr<BionicHarness> h;
        bool back_awake = false;
    };

    auto build_custom_mode = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BionicHarness>();
        ModeRow row{};
        row.mode = 9;
        row.exit = ModeExit{30, kModeAwake};
        fx->h->bb->modes.push_back(row);
        return fx;
    };
    auto run_custom_timer = [](Fx& fx) {
        bionic::enter_mode(*fx.h->bb, 9);
        fx.back_awake = wait_until([&] {
            return bionic::current_mode(*fx.h->bb) == kModeAwake;
        }, kWait);
        (void)wait_notify(fx.h->hub_box, kTypeBionicMode, kWait, 0, kModeAwake);
    };
    auto expect_fallback_to_awake = [](const Fx& fx) {
        REQUIRE(fx.back_awake);
        REQUIRE(bionic::current_mode(*fx.h->bb) == kModeAwake);
    };

    auto fx = build_custom_mode();
    run_custom_timer(*fx);
    expect_fallback_to_awake(*fx);
}

TEST_CASE("bionic：迟到或旧模式定时器事件被丢弃", "[bionic][mech]") {
    struct Fx {
        std::unique_ptr<BionicHarness> h;
        uint64_t before = 0;
        uint64_t after = 0;
        uint8_t mode = 0;
    };

    auto build_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BionicHarness>();
        return fx;
    };
    auto run_stale_timer = [](Fx& fx) {
        bionic::enter_mode(*fx.h->bb, kModeAwake);
        (void)wait_notify(fx.h->hub_box, kTypeBionicMode, kWait, 0, kModeAwake);
        fx.before = bionic::dropped_event_count(*fx.h->bb);
        bionic::on_mode_timer(*fx.h->bb, BionicModeTimer{kModeScared, clock_ns()});
        fx.after = bionic::dropped_event_count(*fx.h->bb);
        fx.mode = bionic::current_mode(*fx.h->bb);
    };
    auto expect_stale_dropped = [](const Fx& fx) {
        REQUIRE(fx.after == fx.before + 1);
        REQUIRE(fx.mode == kModeAwake);
    };

    auto fx = build_harness();
    run_stale_timer(*fx);
    expect_stale_dropped(*fx);
}

TEST_CASE("bionic：stop 取消模式 TTL 句柄且不再响应模式切换", "[bionic][mech]") {
    struct Fx {
        std::unique_ptr<BionicHarness> h;
        TimerHandle timer_after_stop = 0;
        uint8_t mode = 0;
    };

    auto build_comfort_timer = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BionicHarness>();
        override_ttl(*fx->h, kModeComfort, 30);
        return fx;
    };
    auto run_stop = [](Fx& fx) {
        bionic::enter_mode(*fx.h->bb, kModeComfort);
        (void)wait_notify(fx.h->hub_box, kTypeBionicMode, kWait, 0, kModeComfort);
        bionic::stop(*fx.h->bb);
        fx.timer_after_stop = fx.h->bb->mode_timer;
        bionic::enter_mode(*fx.h->bb, kModeAwake);
        fx.mode = bionic::current_mode(*fx.h->bb);
    };
    auto expect_stopped = [](const Fx& fx) {
        REQUIRE(fx.timer_after_stop == 0);
        REQUIRE(fx.mode == kModeComfort);
    };

    auto fx = build_comfort_timer();
    run_stop(*fx);
    expect_stopped(*fx);
}
