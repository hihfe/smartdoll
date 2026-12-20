#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <thread>
#include <vector>

#include "bio.h"
#include "bio_internal.h"
#include "common/fixture.h"
#include "common/mock_bionic_devices.h"

using namespace doll::test;

namespace {

constexpr auto kWait = std::chrono::milliseconds(3000);
constexpr auto kPauseWindow = std::chrono::milliseconds(1200);
constexpr uint64_t kMotionSeq = 42;
constexpr uint64_t kHaltSeq = 43;
constexpr uint64_t kCoverSeq = 44;
constexpr int kProducers = 64;
constexpr int kPerProducer = 100;
constexpr int kTotalRequests = kProducers * kPerProducer;
constexpr uint32_t kStressSeed = 20261214;
constexpr auto kStressWait = std::chrono::milliseconds(10000);
constexpr int kCoverCommandCount = 2;
constexpr uint32_t kPressPad = 2;
constexpr uint32_t kExpectedPart = 3;
constexpr int kMoveStepCount = 2;
constexpr uint32_t kMoveLastStepAction = 2;
constexpr double kCalmCurveAmp = 0.5;
constexpr double kExcitedCurveAmp = 0.8;
constexpr double kHeartExcitedAmp = 0.9;
constexpr uint32_t kHeartExcitedEffect = 2;
constexpr double kHeartScale = 0.5;
constexpr double kExpectedHeartArg = kHeartExcitedAmp * kHeartScale;
constexpr int kMinSoftwareCommands = 3;
constexpr double kLubdubAmp = 0.6;
constexpr double kEnvelopeMinAmp = 0.0;
constexpr double kUnsetAmp = -1.0;
constexpr const char* kLubdubRateArgs = R"({"name":"lubdub"})";
constexpr auto kSoftwareHeartWindow = std::chrono::milliseconds(500);
constexpr double kColdCelsius = 35.0;
constexpr double kDefaultTargetC = 37.0;
constexpr double kTempRawCold = 560;

struct BioHarness {
    LoopFixture loop;
    TimerPtr    timer;
    IpcPtr      ipc;
    TxnIoPtr    txn;
    EventBox    box;
    BioPtr      bio;
    MockBionicDevices devices;
    BioDevices  ids;

    BioHarness()
        : timer(tmr::create(*loop.d)), ipc(ipc::create(*loop.d, *timer)),
          txn(txio::create(*loop.d, *timer, *ipc)),
          box(*loop.d), bio(bio::create(*loop.d, *timer, *ipc, *txn)) {
        ids = devices.attach_all(*txn, bio::inbox(*bio));
        bio::bind(*bio, ids);
    }

    ~BioHarness() {
        if (bio) bio::stop(*bio);
        if (txn) txio::stop(*txn);
    }

    std::optional<Event> find(EventType type, size_t skip = 0) const {
        size_t matched = 0;
        for (const auto& ev : box.all())
            if (ev.type == type && matched++ == skip) return ev;
        return std::nullopt;
    }

    std::optional<SvcResult> find_done(uint64_t seq) const {
        for (const auto& ev : box.all()) {
            if (ev.type != kTypeSvcDone) continue;
            const auto result = std::any_cast<SvcResult>(ev.payload);
            if (result.seq == seq) return result;
        }
        return std::nullopt;
    }

    std::optional<SvcStateInfo> find_state(SvcId svc, size_t skip = 0) const {
        size_t matched = 0;
        for (const auto& ev : box.all()) {
            if (ev.type != kTypeSvcState) continue;
            const auto state = std::any_cast<SvcStateInfo>(ev.payload);
            if (state.svc == svc && matched++ == skip) return state;
        }
        return std::nullopt;
    }
};

bool wait_command_count(const std::shared_ptr<FakeDeviceShell>& shell, int count,
                        std::chrono::milliseconds timeout) {
    return wait_until([&] { return shell->command_calls.load() >= count; }, timeout);
}

int observe_command_count_for(const std::shared_ptr<FakeDeviceShell>& shell,
                              std::chrono::milliseconds window) {
    const auto deadline = Clock::now() + window;
    while (Clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return shell->command_calls.load();
}

SvcReq make_svc_req(const SvcId svc, std::string name, std::string args = {}, uint64_t seq = 0) {
    return SvcReq{svc, std::move(name), std::move(args), seq};
}

}

TEST_CASE("07 服务：start 回 600 启用", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool delivered = false;
        uint8_t state = kSvcDown;
    };

    auto build_motion_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_start = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcMotion, fx.h->box.pipe());
        fx.delivered = fx.h->box.wait_type(kTypeSvcState, kWait);
        if (auto state = fx.h->find_state(kSvcMotion)) fx.state = state->state;
    };
    auto expect_service_up = [](const Fx& fx) {
        REQUIRE(fx.started);
        INFO("等待事件上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.state == kSvcUp);
    };

    auto fx = build_motion_service();
    run_start(*fx);
    expect_service_up(*fx);
}

TEST_CASE("07 服务：stop 回 600 停用", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool stopped = false;
        bool delivered = false;
        uint8_t state = kSvcUp;
    };

    auto build_running_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_stop = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcMotion, fx.h->box.pipe());
        fx.stopped = bio::stop(*fx.h->bio, kSvcMotion);
        fx.delivered = wait_until([&] { return fx.h->box.count(kTypeSvcState) >= 2; }, kWait);
        if (auto state = fx.h->find_state(kSvcMotion, 1)) fx.state = state->state;
    };
    auto expect_service_down = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.stopped);
        INFO("等待事件上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.state == kSvcDown);
    };

    auto fx = build_running_service();
    run_stop(*fx);
    expect_service_down(*fx);
}

TEST_CASE("07 触摸：05 事件经滤波归一化后投 kTypeTouch", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool delivered = false;
        TouchPoint point{};
    };

    auto build_touch_press = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        fx->h->devices.touch->event_rc.store(1);
        fx->h->devices.touch->event_code.store(bio::touch_code(kPressPad, true));
        return fx;
    };
    auto run_start_and_press = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcTouch, fx.h->box.pipe());
        fx.delivered = fx.h->box.wait_type(kTypeTouch, kWait);
        fx.h->devices.touch->event_rc.store(0);
        if (auto ev = fx.h->find(kTypeTouch)) fx.point = std::any_cast<TouchPoint>(ev->payload);
    };
    auto expect_normalized_touch = [](const Fx& fx) {
        REQUIRE(fx.started);
        INFO("等待事件上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.point.part == kExpectedPart);
        REQUIRE(fx.point.kind == kTouchDown);
        REQUIRE(fx.point.code == bio::touch_code(kPressPad, true));
    };

    auto fx = build_touch_press();
    run_start_and_press(*fx);
    expect_normalized_touch(*fx);
}

TEST_CASE("07 呼吸：curve 动词切曲线后节拍驱动呼吸执行器", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool accepted = false;
        bool commanded = false;
        uint32_t last_action = 0;
        double last_arg = 0;
    };

    auto build_breath_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_start_and_curve = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcBreath, fx.h->box.pipe());
        fx.accepted = bio::trigger(*fx.h->bio, make_svc_req(kSvcBreath, "curve", R"({"curve":"excited"})"));
        fx.commanded = wait_until([&] {
            const double arg = fx.h->devices.breath->last_arg.load();
            if (arg <= kCalmCurveAmp) return false;
            fx.last_arg = arg;
            return true;
        }, kWait);
        fx.last_action = fx.h->devices.breath->last_action.load();
    };
    auto expect_curve_drives_actuator = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.accepted);
        INFO("等待呼吸 command 上限 " << kWait.count() << "ms");
        REQUIRE(fx.commanded);
        REQUIRE(fx.last_action == bio::kActionBreathSet);
        REQUIRE(fx.last_arg > kCalmCurveAmp);
        REQUIRE(fx.last_arg <= kExcitedCurveAmp);
    };

    auto fx = build_breath_service();
    run_start_and_curve(*fx);
    expect_curve_drives_actuator(*fx);
}

TEST_CASE("07 体温：低温读数换算后以 kTypeTempReport 上报", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool delivered = false;
        TempReport report{};
    };

    auto build_cold_sensor = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        fx->h->devices.temp->sample_value.store(kTempRawCold);
        return fx;
    };
    auto run_temp_sample = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcTemp, fx.h->box.pipe());
        fx.delivered = fx.h->box.wait_type(kTypeTempReport, kWait);
        if (auto ev = fx.h->find(kTypeTempReport))
            fx.report = std::any_cast<TempReport>(ev->payload);
    };
    auto expect_temperature_report = [](const Fx& fx) {
        REQUIRE(fx.started);
        INFO("等待温度上报上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.report.celsius == Catch::Approx(kColdCelsius));
        REQUIRE(fx.report.target == Catch::Approx(kDefaultTargetC));
        REQUIRE(fx.report.heating);
    };

    auto fx = build_cold_sensor();
    run_temp_sample(*fx);
    expect_temperature_report(*fx);
}

TEST_CASE("07 体温：低于目标下界时向加热片下发 heat_on", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool commanded = false;
        uint32_t heater_action = 0;
    };

    auto build_cold_sensor = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        fx->h->devices.temp->sample_value.store(kTempRawCold);
        return fx;
    };
    auto run_heat_loop = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcTemp, fx.h->box.pipe());
        fx.commanded = wait_command_count(fx.h->devices.heater, 1, kWait);
        fx.heater_action = fx.h->devices.heater->last_action.load();
    };
    auto expect_heat_on_command = [](const Fx& fx) {
        REQUIRE(fx.started);
        INFO("等待加热 command 上限 " << kWait.count() << "ms");
        REQUIRE(fx.commanded);
        REQUIRE(fx.heater_action == bio::kActionHeatOn);
    };

    auto fx = build_cold_sensor();
    run_heat_loop(*fx);
    expect_heat_on_command(*fx);
}

TEST_CASE("07 动作：play 按动作库逐步下发，末步以 602 结案", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool accepted = false;
        bool delivered = false;
        SvcResult result{};
        int commands = 0;
        uint32_t last_action = 0;
    };

    auto build_motion_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_play = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcMotion, fx.h->box.pipe());
        fx.accepted = bio::trigger(*fx.h->bio,
                                   make_svc_req(kSvcMotion, "play", R"({"name":"wink_ear"})", kMotionSeq));
        fx.delivered = fx.h->box.wait_type(kTypeSvcDone, kWait);
        if (auto done = fx.h->find_done(kMotionSeq)) fx.result = *done;
        fx.commands = fx.h->devices.motion->command_calls.load();
        fx.last_action = fx.h->devices.motion->last_action.load();
    };
    auto expect_steps_then_done = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.accepted);
        INFO("等待动作回执上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.result.seq == kMotionSeq);
        REQUIRE(fx.result.status == int32_t(SvcErr::kOk));
        REQUIRE(fx.commands == kMoveStepCount);
        REQUIRE(fx.last_action == kMoveLastStepAction);
    };

    auto fx = build_motion_service();
    run_play(*fx);
    expect_steps_then_done(*fx);
}

TEST_CASE("07 动作：halt 打断在飞动作，旧单 kCancelled 结案", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool entered = false;
        bool accepted = false;
        bool halted = false;
        bool delivered = false;
        int32_t play_status = 0;
        int32_t halt_status = -1;
    };

    auto build_blocked_motion = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        fx->h->devices.motion->block_next_command();
        return fx;
    };
    auto run_play_then_halt = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcMotion, fx.h->box.pipe());
        fx.accepted = bio::trigger(*fx.h->bio,
                                   make_svc_req(kSvcMotion, "play", R"({"name":"wink_ear"})", kMotionSeq));
        fx.entered = fx.h->devices.motion->wait_command_entered(kWait);
        fx.halted = bio::trigger(*fx.h->bio, make_svc_req(kSvcMotion, "halt", {}, kHaltSeq));
        fx.delivered = wait_until([&] { return fx.h->box.count(kTypeSvcDone) >= 2; }, kWait);
        fx.h->devices.motion->unblock_command();
        if (auto done = fx.h->find_done(kMotionSeq)) fx.play_status = done->status;
        if (auto done = fx.h->find_done(kHaltSeq)) fx.halt_status = done->status;
    };
    auto expect_cancelled_play_keeps_halt = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.accepted);
        REQUIRE(fx.entered);
        REQUIRE(fx.halted);
        INFO("等待回执上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.play_status == int32_t(SvcErr::kCancelled));
        REQUIRE(fx.halt_status == int32_t(SvcErr::kOk));
    };

    auto fx = build_blocked_motion();
    run_play_then_halt(*fx);
    expect_cancelled_play_keeps_halt(*fx);
}

TEST_CASE("07 动作：在飞时新 play 覆盖，旧单 kCancelled、新单末步结案", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool first = false;
        bool cover = false;
        bool entered = false;
        bool delivered = false;
        int32_t old_status = 0;
        int32_t new_status = -1;
        int commands = 0;
    };

    auto build_blocked_motion = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        fx->h->devices.motion->block_next_command();
        return fx;
    };
    auto run_cover_while_inflight = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcMotion, fx.h->box.pipe());
        fx.first = bio::trigger(*fx.h->bio,
                                make_svc_req(kSvcMotion, "play", R"({"name":"wink_ear"})", kMotionSeq));
        fx.entered = fx.h->devices.motion->wait_command_entered(kWait);
        fx.cover = bio::trigger(*fx.h->bio,
                                make_svc_req(kSvcMotion, "play", R"({"name":"pat"})", kHaltSeq));
        fx.h->devices.motion->unblock_command();
        fx.delivered = wait_until([&] { return fx.h->box.count(kTypeSvcDone) >= 2; }, kWait);
        if (auto done = fx.h->find_done(kMotionSeq)) fx.old_status = done->status;
        if (auto done = fx.h->find_done(kHaltSeq)) fx.new_status = done->status;
        fx.commands = fx.h->devices.motion->command_calls.load();
    };
    auto expect_old_cancelled_new_completed = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.first);
        REQUIRE(fx.entered);
        REQUIRE(fx.cover);
        INFO("等待回执上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.old_status == int32_t(SvcErr::kCancelled));
        REQUIRE(fx.new_status == int32_t(SvcErr::kOk));
        REQUIRE(fx.commands == kCoverCommandCount);
    };

    auto fx = build_blocked_motion();
    run_cover_while_inflight(*fx);
    expect_old_cancelled_new_completed(*fx);
}

TEST_CASE("07 心跳：rate 切行后按新节律发 command，arg = amp×scale", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool rated = false;
        bool scaled = false;
        bool commanded = false;
        uint32_t last_action = 0;
        double last_arg = 0;
    };

    auto build_heart_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_rate_and_scale = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcHeart, fx.h->box.pipe());
        fx.rated = bio::trigger(*fx.h->bio, make_svc_req(kSvcHeart, "rate", R"({"name":"excited"})"));
        fx.scaled = bio::configure(*fx.h->bio, make_svc_req(kSvcHeart, "scale", R"({"scale":0.5})"));
        fx.commanded = wait_command_count(fx.h->devices.heart, 2, kWait);
        fx.last_action = fx.h->devices.heart->last_action.load();
        fx.last_arg = fx.h->devices.heart->last_arg.load();
    };
    auto expect_rate_drives_motor = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.rated);
        REQUIRE(fx.scaled);
        INFO("等待心跳 command 上限 " << kWait.count() << "ms");
        REQUIRE(fx.commanded);
        REQUIRE(fx.last_action == kHeartExcitedEffect);
        REQUIRE(fx.last_arg == Catch::Approx(kExpectedHeartArg));
    };

    auto fx = build_heart_service();
    run_rate_and_scale(*fx);
    expect_rate_drives_motor(*fx);
}

TEST_CASE("07 心跳：软件波形节律按渲染节拍连续下发包络 command", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool is_started = false;
        bool is_rated = false;
        bool is_commanded = false;
        int command_count = 0;
        uint32_t last_action = 0;
        double last_arg = kUnsetAmp;
    };

    auto build_heart_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_software_rate = [](Fx& fx) {
        fx.is_started = bio::start(*fx.h->bio, kSvcHeart, fx.h->box.pipe());
        fx.is_rated = bio::trigger(*fx.h->bio,
                                   make_svc_req(kSvcHeart, "rate", kLubdubRateArgs));
        fx.is_commanded = wait_command_count(fx.h->devices.heart, kMinSoftwareCommands,
                                             kSoftwareHeartWindow);
        fx.command_count = fx.h->devices.heart->command_calls.load();
        fx.last_action = fx.h->devices.heart->last_action.load();
        fx.last_arg = fx.h->devices.heart->last_arg.load();
    };
    auto expect_software_envelope_ticks = [](const Fx& fx) {
        REQUIRE(fx.is_started);
        REQUIRE(fx.is_rated);
        INFO("等待软件包络 command 上限 " << kSoftwareHeartWindow.count() << "ms");
        REQUIRE(fx.is_commanded);
        REQUIRE(fx.command_count >= kMinSoftwareCommands);
        REQUIRE(fx.last_action == bio::kHeartSoftwareEffect);
        REQUIRE(fx.last_arg >= kEnvelopeMinAmp);
        REQUIRE(fx.last_arg <= kLubdubAmp);
    };

    auto fx = build_heart_service();
    run_software_rate(*fx);
    expect_software_envelope_ticks(*fx);
}

TEST_CASE("07 心跳：pause 期间不发 command，resume 后恢复发 command", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool paused = false;
        bool resumed = false;
        bool first_beat = false;
        int beats_at_pause = 0;
        int beats_while_paused = 0;
        bool beat_after_resume = false;
    };

    auto build_heart_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_pause_then_resume = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcHeart, fx.h->box.pipe());
        fx.first_beat = wait_command_count(fx.h->devices.heart, 1, kWait);
        fx.paused = bio::trigger(*fx.h->bio, make_svc_req(kSvcHeart, "pause", {}, 2));
        fx.beats_at_pause = fx.h->devices.heart->command_calls.load();
        fx.beats_while_paused = observe_command_count_for(fx.h->devices.heart, kPauseWindow);
        fx.resumed = bio::trigger(*fx.h->bio, make_svc_req(kSvcHeart, "resume", {}, 3));
        fx.beat_after_resume =
            wait_command_count(fx.h->devices.heart, fx.beats_at_pause + 1, kWait);
    };
    auto expect_pause_holds_and_resume_rearms = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.first_beat);
        REQUIRE(fx.paused);
        REQUIRE(fx.beats_while_paused == fx.beats_at_pause);
        REQUIRE(fx.resumed);
        INFO("等待恢复后心跳上限 " << kWait.count() << "ms");
        REQUIRE(fx.beat_after_resume);
    };

    auto fx = build_heart_service();
    run_pause_then_resume(*fx);
    expect_pause_holds_and_resume_rearms(*fx);
}

TEST_CASE("07 设备自保：05 上报 403 后服务降级为 600(kSvcDegraded)", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool delivered = false;
        SvcStateInfo degraded{};
    };

    auto build_dead_sensor = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        fx->h->devices.temp->sample_rc.store(-ENODEV);
        return fx;
    };
    auto run_start_with_dead_device = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcTemp, fx.h->box.pipe());
        fx.delivered = wait_until([&] { return fx.h->box.count(kTypeSvcState) >= 2; }, kWait);
        if (auto state = fx.h->find_state(kSvcTemp, 1)) fx.degraded = *state;
    };
    auto expect_service_degraded = [](const Fx& fx) {
        REQUIRE(fx.started);
        INFO("等待降级事件上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.degraded.svc == kSvcTemp);
        REQUIRE(fx.degraded.state == kSvcDegraded);
        REQUIRE(fx.degraded.why == int32_t(SvcErr::kDead));
    };

    auto fx = build_dead_sensor();
    run_start_with_dead_device(*fx);
    expect_service_degraded(*fx);
}

TEST_CASE("07 动词表：未知动词回 602 kNoSuchVerb", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool accepted = false;
        bool delivered = false;
        SvcResult result{};
    };

    auto build_touch_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_unknown_verb = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcTouch, fx.h->box.pipe());
        fx.accepted = bio::trigger(*fx.h->bio, make_svc_req(kSvcTouch, "nope", {}, 9));
        fx.delivered = fx.h->box.wait_type(kTypeSvcDone, kWait);
        if (auto done = fx.h->find_done(9)) fx.result = *done;
    };
    auto expect_no_such_verb = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE_FALSE(fx.accepted);
        INFO("等待回执上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.result.seq == 9);
        REQUIRE(fx.result.status == int32_t(SvcErr::kNoSuchVerb));
    };

    auto fx = build_touch_service();
    run_unknown_verb(*fx);
    expect_no_such_verb(*fx);
}

TEST_CASE("07 动词表：曲线名不存在回 602 kNoSuchAsset", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool accepted = false;
        bool delivered = false;
        SvcResult result{};
    };

    auto build_breath_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_missing_curve = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcBreath, fx.h->box.pipe());
        fx.accepted = bio::trigger(*fx.h->bio, make_svc_req(kSvcBreath, "curve", R"({"curve":"nope"})", 7));
        fx.delivered = fx.h->box.wait_type(kTypeSvcDone, kWait);
        if (auto done = fx.h->find_done(7)) fx.result = *done;
    };
    auto expect_no_such_asset = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.accepted);
        INFO("等待回执上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.result.svc == kSvcBreath);
        REQUIRE(fx.result.seq == 7);
        REQUIRE(fx.result.status == int32_t(SvcErr::kNoSuchAsset));
    };

    auto fx = build_breath_service();
    run_missing_curve(*fx);
    expect_no_such_asset(*fx);
}

TEST_CASE("07 对账：seq=0 时 07 发号，回执序号非 0 且单调", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool first_accepted = false;
        bool second_accepted = false;
        bool delivered = false;
        SvcResult first{};
        SvcResult second{};
    };

    auto build_motion_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_two_unnumbered_requests = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcMotion, fx.h->box.pipe());
        fx.first_accepted = bio::trigger(*fx.h->bio, make_svc_req(kSvcMotion, "halt"));
        fx.second_accepted = bio::trigger(*fx.h->bio, make_svc_req(kSvcMotion, "halt"));
        fx.delivered = wait_until([&] { return fx.h->box.count(kTypeSvcDone) >= 2; }, kWait);
        if (auto ev = fx.h->find(kTypeSvcDone, 0))
            fx.first = std::any_cast<SvcResult>(ev->payload);
        if (auto ev = fx.h->find(kTypeSvcDone, 1))
            fx.second = std::any_cast<SvcResult>(ev->payload);
    };
    auto expect_internal_sequence_numbers = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.first_accepted);
        REQUIRE(fx.second_accepted);
        INFO("等待回执上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.first.seq != 0);
        REQUIRE(fx.second.seq > fx.first.seq);
        REQUIRE(fx.first.status == int32_t(SvcErr::kOk));
    };

    auto fx = build_motion_service();
    run_two_unnumbered_requests(*fx);
    expect_internal_sequence_numbers(*fx);
}

TEST_CASE("07 动词表：非法参数回 602 kBadArgs", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool accepted = false;
        bool delivered = false;
        SvcResult result{};
    };

    auto build_breath_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_bad_scale = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcBreath, fx.h->box.pipe());
        fx.accepted = bio::configure(*fx.h->bio, make_svc_req(kSvcBreath, "scale", R"({"scale":-1})", 5));
        fx.delivered = fx.h->box.wait_type(kTypeSvcDone, kWait);
        if (auto done = fx.h->find_done(5)) fx.result = *done;
    };
    auto expect_bad_args = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.accepted);
        INFO("等待回执上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.result.status == int32_t(SvcErr::kBadArgs));
    };

    auto fx = build_breath_service();
    run_bad_scale(*fx);
    expect_bad_args(*fx);
}

TEST_CASE("07 动作：待接力位已占时并发 play 回 602 kBusy", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool first = false;
        bool cover = false;
        bool busy = false;
        bool entered = false;
        bool delivered = false;
        SvcResult third{};
        int32_t cover_status = -1;
        size_t state_count = 0;
    };

    auto build_blocked_motion = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        fx->h->devices.motion->block_next_command();
        return fx;
    };
    auto run_three_plays = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcMotion, fx.h->box.pipe());
        fx.first = bio::trigger(*fx.h->bio,
                                make_svc_req(kSvcMotion, "play", R"({"name":"wink_ear"})", kMotionSeq));
        fx.entered = fx.h->devices.motion->wait_command_entered(kWait);
        fx.cover = bio::trigger(*fx.h->bio,
                                make_svc_req(kSvcMotion, "play", R"({"name":"pat"})", kHaltSeq));
        fx.busy = bio::trigger(*fx.h->bio,
                               make_svc_req(kSvcMotion, "play", R"({"name":"pat"})", kCoverSeq));
        fx.h->devices.motion->unblock_command();
        fx.delivered = wait_until([&] { return fx.h->box.count(kTypeSvcDone) >= 3; }, kWait);
        if (auto done = fx.h->find_done(kCoverSeq)) fx.third = *done;
        if (auto done = fx.h->find_done(kHaltSeq)) fx.cover_status = done->status;
        fx.state_count = fx.h->box.count(kTypeSvcState);
    };
    auto expect_second_cover_busy = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.first);
        REQUIRE(fx.entered);
        REQUIRE(fx.cover);
        REQUIRE(fx.busy);
        INFO("等待回执上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.cover_status == int32_t(SvcErr::kOk));
        REQUIRE(fx.third.seq == kCoverSeq);
        REQUIRE(fx.third.status == int32_t(SvcErr::kBusy));
        REQUIRE(fx.state_count == 1);
    };

    auto fx = build_blocked_motion();
    run_three_plays(*fx);
    expect_second_cover_busy(*fx);
}

TEST_CASE("07 生命周期：stop(Bio&) 之后门面调用一律拒绝", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool start_after_stop = true;
        bool configure_after_stop = true;
        bool trigger_after_stop = true;
    };

    auto build_running_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_stop_then_calls = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcMotion, fx.h->box.pipe());
        bio::stop(*fx.h->bio);
        fx.start_after_stop = bio::start(*fx.h->bio, kSvcMotion, fx.h->box.pipe());
        fx.configure_after_stop = bio::configure(*fx.h->bio, make_svc_req(kSvcMotion, "scale", R"({"scale":1})"));
        fx.trigger_after_stop = bio::trigger(*fx.h->bio, make_svc_req(kSvcMotion, "halt"));
    };
    auto expect_all_rejected = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE_FALSE(fx.start_after_stop);
        REQUIRE_FALSE(fx.configure_after_stop);
        REQUIRE_FALSE(fx.trigger_after_stop);
    };

    auto fx = build_running_service();
    run_stop_then_calls(*fx);
    expect_all_rejected(*fx);
}

TEST_CASE("07 观测：无收件管道的状态事件计入丢弃数", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        uint64_t dropped = 0;
    };

    auto build_motion_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_start_without_pipe = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcMotion, kNoPipe);
        fx.dropped = bio::dropped_event_count(*fx.h->bio);
    };
    auto expect_dropped_state_event = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.dropped >= 1);
    };

    auto fx = build_motion_service();
    run_start_without_pipe(*fx);
    expect_dropped_state_event(*fx);
}

TEST_CASE("07 并发：64 线程 × 100 次 trigger 无丢失、seq 唯一（seed=20261214）",
          "[07][bio][mech][stress]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        std::atomic<int> accepted{0};
        bool delivered = false;
        size_t done_count = 0;
        size_t unique_seq = 0;
        bool all_ok = false;
    };

    auto build_motion_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_concurrent_triggers = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcMotion, fx.h->box.pipe());
        std::vector<std::thread> producers;
        producers.reserve(kProducers);
        for (int producer = 0; producer < kProducers; ++producer) {
            producers.emplace_back([&fx, producer] {
                std::mt19937 rng(kStressSeed + uint32_t(producer));
                std::uniform_int_distribution<int> delay_us(0, 200);
                for (int i = 0; i < kPerProducer; ++i) {
                    std::this_thread::sleep_for(std::chrono::microseconds(delay_us(rng)));
                    if (bio::trigger(*fx.h->bio, make_svc_req(kSvcMotion, "halt")))
                        fx.accepted.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (auto& thread : producers) thread.join();
        fx.delivered = wait_until(
            [&] { return fx.h->box.count(kTypeSvcDone) >= size_t(kTotalRequests); },
            kStressWait);
        std::set<uint64_t> seqs;
        bool all_ok = true;
        for (const auto& ev : fx.h->box.all()) {
            if (ev.type != kTypeSvcDone) continue;
            const auto result = std::any_cast<SvcResult>(ev.payload);
            ++fx.done_count;
            seqs.insert(result.seq);
            if (result.status != int32_t(SvcErr::kOk) || result.seq == 0) all_ok = false;
        }
        fx.unique_seq = seqs.size();
        fx.all_ok = all_ok;
    };
    auto expect_no_loss_no_duplicate = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.accepted.load() == kTotalRequests);
        INFO("等待 " << kTotalRequests << " 条回执上限 " << kStressWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.done_count == size_t(kTotalRequests));
        REQUIRE(fx.unique_seq == size_t(kTotalRequests));
        REQUIRE(fx.all_ok);
    };

    auto fx = build_motion_service();
    run_concurrent_triggers(*fx);
    expect_no_loss_no_duplicate(*fx);
}

TEST_CASE("07 服务：未绑定设备时 start 拒绝并回 601", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = true;
        bool delivered = false;
        SvcErrorInfo error{};
    };

    auto build_unbound_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        bio::bind(*fx->h->bio, BioDevices{});
        return fx;
    };
    auto run_start_without_devices = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcMotion, fx.h->box.pipe());
        fx.delivered = fx.h->box.wait_type(kTypeSvcError, kWait);
        if (auto ev = fx.h->find(kTypeSvcError))
            fx.error = std::any_cast<SvcErrorInfo>(ev->payload);
    };
    auto expect_start_rejected = [](const Fx& fx) {
        REQUIRE_FALSE(fx.started);
        INFO("等待错误事件上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.error.svc == kSvcMotion);
        REQUIRE(fx.error.err == int32_t(SvcErr::kDead));
    };

    auto fx = build_unbound_service();
    run_start_without_devices(*fx);
    expect_start_rejected(*fx);
}

TEST_CASE("07 心跳：停服再启动清除暂停态并恢复节拍", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool paused = false;
        bool stopped = false;
        bool restarted = false;
        bool commanded = false;
    };

    auto build_heart_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_pause_stop_restart = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcHeart, fx.h->box.pipe());
        fx.paused = bio::trigger(*fx.h->bio, make_svc_req(kSvcHeart, "pause"));
        fx.stopped = bio::stop(*fx.h->bio, kSvcHeart);
        fx.restarted = bio::start(*fx.h->bio, kSvcHeart, fx.h->box.pipe());
        fx.commanded = wait_command_count(fx.h->devices.heart, 1, kWait);
    };
    auto expect_beats_resume_after_restart = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.paused);
        REQUIRE(fx.stopped);
        REQUIRE(fx.restarted);
        INFO("等待重启后心跳上限 " << kWait.count() << "ms");
        REQUIRE(fx.commanded);
    };

    auto fx = build_heart_service();
    run_pause_stop_restart(*fx);
    expect_beats_resume_after_restart(*fx);
}

TEST_CASE("07 呼吸：pause 期间不发 command，resume 后恢复", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool first = false;
        bool paused = false;
        bool resumed = false;
        int at_pause = 0;
        int while_paused = 0;
        bool after_resume = false;
    };

    auto build_breath_service = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        return fx;
    };
    auto run_pause_then_resume = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcBreath, fx.h->box.pipe());
        fx.first = wait_command_count(fx.h->devices.breath, 1, kWait);
        fx.paused = bio::trigger(*fx.h->bio, make_svc_req(kSvcBreath, "pause"));
        fx.at_pause = fx.h->devices.breath->command_calls.load();
        fx.while_paused = observe_command_count_for(fx.h->devices.breath, kPauseWindow);
        fx.resumed = bio::trigger(*fx.h->bio, make_svc_req(kSvcBreath, "resume"));
        fx.after_resume = wait_command_count(fx.h->devices.breath, fx.at_pause + 1, kWait);
    };
    auto expect_pause_holds_and_resume_rearms = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.first);
        REQUIRE(fx.paused);
        REQUIRE(fx.while_paused == fx.at_pause);
        REQUIRE(fx.resumed);
        INFO("等待恢复后呼吸上限 " << kWait.count() << "ms");
        REQUIRE(fx.after_resume);
    };

    auto fx = build_breath_service();
    run_pause_then_resume(*fx);
    expect_pause_holds_and_resume_rearms(*fx);
}

TEST_CASE("07 动作：执行失败把传输错误码翻成 SvcErr kDead", "[07][bio][mech]") {
    struct Fx {
        std::unique_ptr<BioHarness> h;
        bool started = false;
        bool accepted = false;
        bool delivered = false;
        SvcResult result{};
        int commands = 0;
        size_t state_count = 0;
    };

    auto build_failing_actuator = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<BioHarness>();
        fx->h->devices.motion->command_rc.store(-EINVAL);
        return fx;
    };
    auto run_failing_play = [](Fx& fx) {
        fx.started = bio::start(*fx.h->bio, kSvcMotion, fx.h->box.pipe());
        fx.accepted = bio::trigger(
            *fx.h->bio, make_svc_req(kSvcMotion, "play", R"({"name":"wink_ear"})", kMotionSeq));
        fx.delivered = fx.h->box.wait_type(kTypeSvcDone, kWait);
        if (auto done = fx.h->find_done(kMotionSeq)) fx.result = *done;
        fx.commands = fx.h->devices.motion->command_calls.load();
        fx.state_count = fx.h->box.count(kTypeSvcState);
    };
    auto expect_transport_error_folded = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.accepted);
        INFO("等待回执上限 " << kWait.count() << "ms");
        REQUIRE(fx.delivered);
        REQUIRE(fx.result.status == int32_t(SvcErr::kDead));
        REQUIRE(fx.commands == 1);
        REQUIRE(fx.state_count == 1);
    };

    auto fx = build_failing_actuator();
    run_failing_play(*fx);
    expect_transport_error_folded(*fx);
}
