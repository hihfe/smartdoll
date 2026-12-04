// 05 纯函数单测（白盒：stio_internal.h）：门面生命周期（attach 发号/登记、重复流、detach、
// start 准入、stop 幂等与 live 拒绝、开壳失败）与 411/412 事件构造。
// 资源夹具不起事件循环（attach/stop 不依赖循环）；全部用例为 Arrange-Act-Assert 三段式。
#include <catch2/catch_test_macros.hpp>

#include <any>
#include <cerrno>
#include <memory>
#include <optional>
#include <vector>

#include "common/fake_pcm.h"
#include "stio.h"
#include "stio_internal.h"

using namespace doll::test;
using stio::StreamInfo;

namespace {

// 门面资源夹具：不跑事件循环，只造 01/02/04/05 的 RAII 资源（析构自底向上停）。
struct StioFixture {
    DispatcherPtr d = disp::create();
    TimerPtr      t = tmr::create(*d);
    IpcPtr        ip = ipc::create(*d, *t);
    StreamIoPtr   io = stio::create(*d, *ip);

    ~StioFixture() {
        stio::stop(*io);
        ipc::stop(*ip);
        tmr::stop(*t);
        disp::stop(*d);
    }
};

StreamSpec make_spec(uint8_t dir = kCapture, uint32_t period_frames = 16) {
    return StreamSpec{dir, "default", AudioFormat{16000, 1, 16, period_frames}};
}

PcmFactory fake_factory() {
    return [](const StreamSpec& spec) -> PcmShellPtr {
        return std::make_shared<FakePcmShell>(spec);
    };
}

}  // namespace

TEST_CASE("05：attach 分配递增 id 并登记 events/target", "[05]") {
    struct Fx {
        std::unique_ptr<StioFixture> r;
        DeviceId first = 0;
        DeviceId second = 0;
        std::optional<StreamInfo> info_a;
        std::optional<StreamInfo> info_b;
        size_t count = 0;
    };

    auto build_facade_resources = [] {
        auto fx = std::make_unique<Fx>();
        fx->r = std::make_unique<StioFixture>();
        return fx;
    };
    auto run_attach_two_streams = [](Fx& fx) {
        const PcmFactory factory = fake_factory();
        fx.first = stio::attach(*fx.r->io, make_spec(kCapture, 16), 11, 7, factory);
        fx.second = stio::attach(*fx.r->io, make_spec(kCapture, 32), 12, 8, factory);
        fx.info_a = stio::stream_info(*fx.r->io, fx.first);
        fx.info_b = stio::stream_info(*fx.r->io, fx.second);
        fx.count = stio::stream_count(*fx.r->io);
    };
    auto expect_increasing_ids_and_registration = [](const Fx& fx) {
        REQUIRE(fx.first != 0);
        REQUIRE(fx.second == fx.first + 1);
        REQUIRE(fx.count == 2);
        REQUIRE(fx.info_a.has_value());
        REQUIRE(fx.info_b.has_value());
        REQUIRE(fx.info_a->dir == kCapture);
        REQUIRE(fx.info_a->target == 7);
        REQUIRE(fx.info_a->events == 11);
        REQUIRE(fx.info_b->target == 8);
        REQUIRE(fx.info_b->events == 12);
    };

    auto fx = build_facade_resources();
    run_attach_two_streams(*fx);
    expect_increasing_ids_and_registration(*fx);
}

TEST_CASE("05：attach 同 spec 两次得到两条独立流", "[05]") {
    struct Fx {
        std::unique_ptr<StioFixture> r;
        StreamSpec spec = make_spec(kPlayback, 8);
        DeviceId first = 0;
        DeviceId second = 0;
        std::optional<StreamInfo> info_a;
        std::optional<StreamInfo> info_b;
        size_t count = 0;
    };

    auto build_facade_resources = [] {
        auto fx = std::make_unique<Fx>();
        fx->r = std::make_unique<StioFixture>();
        return fx;
    };
    auto run_attach_same_spec_twice = [](Fx& fx) {
        const PcmFactory factory = fake_factory();
        fx.first = stio::attach(*fx.r->io, fx.spec, 21, 3, factory);
        fx.second = stio::attach(*fx.r->io, fx.spec, 21, 3, factory);
        fx.info_a = stio::stream_info(*fx.r->io, fx.first);
        fx.info_b = stio::stream_info(*fx.r->io, fx.second);
        fx.count = stio::stream_count(*fx.r->io);
    };
    auto expect_two_distinct_streams = [](const Fx& fx) {
        REQUIRE(fx.first != 0);
        REQUIRE(fx.second != 0);
        REQUIRE(fx.first != fx.second);
        REQUIRE(fx.count == 2);
        REQUIRE(fx.info_a.has_value());
        REQUIRE(fx.info_b.has_value());
        REQUIRE(fx.info_a->dir == kPlayback);
        REQUIRE(fx.info_b->dir == kPlayback);
    };

    auto fx = build_facade_resources();
    run_attach_same_spec_twice(*fx);
    expect_two_distinct_streams(*fx);
}

TEST_CASE("05：detach 摘除流，重复 detach 安全", "[05]") {
    struct Fx {
        std::unique_ptr<StioFixture> r;
        DeviceId id = 0;
        std::optional<StreamInfo> after_detach;
        std::optional<StreamInfo> after_second_detach;
        size_t count = 0;
    };

    auto build_facade_resources = [] {
        auto fx = std::make_unique<Fx>();
        fx->r = std::make_unique<StioFixture>();
        return fx;
    };
    auto run_detach_twice = [](Fx& fx) {
        const PcmFactory factory = fake_factory();
        fx.id = stio::attach(*fx.r->io, make_spec(kCapture), 31, 4, factory);
        stio::detach(*fx.r->io, fx.id);
        fx.after_detach = stio::stream_info(*fx.r->io, fx.id);
        stio::detach(*fx.r->io, fx.id);                 // 重复：应无害
        fx.after_second_detach = stio::stream_info(*fx.r->io, fx.id);
        fx.count = stio::stream_count(*fx.r->io);
    };
    auto expect_stream_removed = [](const Fx& fx) {
        REQUIRE(fx.id != 0);
        REQUIRE_FALSE(fx.after_detach.has_value());
        REQUIRE_FALSE(fx.after_second_detach.has_value());
        REQUIRE(fx.count == 0);
    };

    auto fx = build_facade_resources();
    run_detach_twice(*fx);
    expect_stream_removed(*fx);
}

TEST_CASE("05：start 未 attach 或已 detach 一律 false", "[05]") {
    struct Fx {
        std::unique_ptr<StioFixture> r;
        DeviceId id = 0;
        DeviceId unknown = 0;
        bool started_unknown = true;
        bool started_detached = true;
    };

    auto build_facade_resources = [] {
        auto fx = std::make_unique<Fx>();
        fx->r = std::make_unique<StioFixture>();
        return fx;
    };
    auto run_start_before_attach_and_after_detach = [](Fx& fx) {
        const PcmFactory factory = fake_factory();
        fx.started_unknown = stio::start(*fx.r->io, 424242);
        fx.id = stio::attach(*fx.r->io, make_spec(kCapture), 41, 5, factory);
        stio::detach(*fx.r->io, fx.id);
        fx.started_detached = stio::start(*fx.r->io, fx.id);
    };
    auto expect_start_rejected = [](const Fx& fx) {
        REQUIRE(fx.id != 0);
        REQUIRE_FALSE(fx.started_unknown);
        REQUIRE_FALSE(fx.started_detached);
    };

    auto fx = build_facade_resources();
    run_start_before_attach_and_after_detach(*fx);
    expect_start_rejected(*fx);
}

TEST_CASE("05：stop 后 attach 返 0、start false、detach 无害", "[05]") {
    struct Fx {
        std::unique_ptr<StioFixture> r;
        DeviceId id = 0;
        DeviceId reattached = 1;
        bool started_after_stop = true;
        size_t count = 0;
    };

    auto build_facade_resources = [] {
        auto fx = std::make_unique<Fx>();
        fx->r = std::make_unique<StioFixture>();
        return fx;
    };
    auto run_stop_then_facade_calls = [](Fx& fx) {
        const PcmFactory factory = fake_factory();
        fx.id = stio::attach(*fx.r->io, make_spec(kCapture), 51, 6, factory);
        stio::stop(*fx.r->io);
        fx.reattached = stio::attach(*fx.r->io, make_spec(kCapture), 51, 6, factory);
        fx.started_after_stop = stio::start(*fx.r->io, fx.id);
        stio::detach(*fx.r->io, fx.id);                 // live 拒绝后的摘除：无害
        fx.count = stio::stream_count(*fx.r->io);
    };
    auto expect_live_gate_closed = [](const Fx& fx) {
        REQUIRE(fx.id != 0);
        REQUIRE(fx.reattached == 0);
        REQUIRE_FALSE(fx.started_after_stop);
        REQUIRE(fx.count == 0);
    };

    auto fx = build_facade_resources();
    run_stop_then_facade_calls(*fx);
    expect_live_gate_closed(*fx);
}

TEST_CASE("05：stop 幂等，重复 stop 不改变结果", "[05]") {
    struct Fx {
        std::unique_ptr<StioFixture> r;
        DeviceId id = 0;
        bool started_after_stop = true;
        size_t count = 0;
    };

    auto build_facade_resources = [] {
        auto fx = std::make_unique<Fx>();
        fx->r = std::make_unique<StioFixture>();
        return fx;
    };
    auto run_stop_twice = [](Fx& fx) {
        const PcmFactory factory = fake_factory();
        fx.id = stio::attach(*fx.r->io, make_spec(kCapture), 61, 7, factory);
        stio::stop(*fx.r->io);
        stio::stop(*fx.r->io);                          // 第二次：应直接返回
        fx.started_after_stop = stio::start(*fx.r->io, fx.id);
        fx.count = stio::stream_count(*fx.r->io);
    };
    auto expect_state_unchanged = [](const Fx& fx) {
        REQUIRE(fx.id != 0);
        REQUIRE_FALSE(fx.started_after_stop);
        REQUIRE(fx.count == 0);
    };

    auto fx = build_facade_resources();
    run_stop_twice(*fx);
    expect_state_unchanged(*fx);
}

TEST_CASE("05：411/412 事件负载按契约构造", "[05]") {
    struct Fx {
        Event played{};
        Event health{};
    };

    auto build_no_resources = [] { return std::make_unique<Fx>(); };
    auto run_make_events = [](Fx& fx) {
        fx.played = stio::make_audio_played(7, 42, 1234, 9);
        fx.health = stio::make_stream_health(7, 3, 5678, 9);
    };
    auto expect_event_shape = [](const Fx& fx) {
        REQUIRE(fx.played.type == kTypeAudioPlayed);
        REQUIRE(fx.played.source == 7);
        REQUIRE(fx.played.pipe == 9);
        REQUIRE(fx.played.ts_ns == 1234);
        REQUIRE(fx.played.def == &kTypeAudioPlayed);
        const auto ack = std::any_cast<StreamBlockAck>(fx.played.payload);
        REQUIRE(ack.dev == 7);
        REQUIRE(ack.seq == 42);
        REQUIRE(ack.t_ns == 1234);

        REQUIRE(fx.health.type == kTypeStreamXrun);
        REQUIRE(fx.health.source == 7);
        REQUIRE(fx.health.pipe == 9);
        REQUIRE(fx.health.ts_ns == 5678);
        REQUIRE(fx.health.def == &kTypeStreamXrun);
        const auto health = std::any_cast<StreamHealth>(fx.health.payload);
        REQUIRE(health.dev == 7);
        REQUIRE(health.xruns == 3);
        REQUIRE(health.t_ns == 5678);
    };

    auto fx = build_no_resources();
    run_make_events(*fx);
    expect_event_shape(*fx);
}

TEST_CASE("05：attach 开壳失败返回 0 且不登记流", "[05]") {
    struct Fx {
        std::unique_ptr<StioFixture> r;
        DeviceId id = 1;
        size_t count = 1;
    };

    auto build_facade_resources = [] {
        auto fx = std::make_unique<Fx>();
        fx->r = std::make_unique<StioFixture>();
        return fx;
    };
    auto run_attach_with_failing_factory = [](Fx& fx) {
        const PcmFactory factory = [](const StreamSpec&) -> PcmShellPtr { return nullptr; };
        fx.id = stio::attach(*fx.r->io, make_spec(kCapture), 71, 8, factory);
        fx.count = stio::stream_count(*fx.r->io);
    };
    auto expect_attach_rejected = [](const Fx& fx) {
        REQUIRE(fx.id == 0);
        REQUIRE(fx.count == 0);
    };

    auto fx = build_facade_resources();
    run_attach_with_failing_factory(*fx);
    expect_attach_rejected(*fx);
}

TEST_CASE("05：流式错误分类——xrun 自愈、设备消失置死、EINTR 重试", "[05]") {
    struct Fx {
        stio::PcmErrorAction eintr{};
        stio::PcmErrorAction epipe{};
        stio::PcmErrorAction enodev{};
        stio::PcmErrorAction eio{};
    };

    auto build_error_codes = [] {
        return std::make_unique<Fx>();
    };
    auto run_classify = [](Fx& fx) {
        fx.eintr = stio::pcm_error_action(-EINTR);
        fx.epipe = stio::pcm_error_action(-EPIPE);
        fx.enodev = stio::pcm_error_action(-ENODEV);
        fx.eio = stio::pcm_error_action(-EIO);
    };
    auto expect_actions = [](const Fx& fx) {
        REQUIRE(fx.eintr == stio::PcmErrorAction::kRetry);
        REQUIRE(fx.epipe == stio::PcmErrorAction::kXrun);
        REQUIRE(fx.enodev == stio::PcmErrorAction::kFatal);
        REQUIRE(fx.eio == stio::PcmErrorAction::kXrun);
    };

    auto fx = build_error_codes();
    run_classify(*fx);
    expect_actions(*fx);
}
