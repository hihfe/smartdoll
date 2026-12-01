// 05 观测事件编码：411 播放完成 / 412 xrun → hub 控制面 JSON。
#include <catch2/catch_test_macros.hpp>

#include <string>

#include <nlohmann/json.hpp>

#include "dev.h"
#include "stio_events.h"

namespace {

using json = nlohmann::json;

Event make_played(uint32_t dev, uint64_t seq, uint64_t now) {
    Event ev{};
    ev.type = kTypeAudioPlayed;
    ev.source = dev;
    ev.ts_ns = now;
    ev.payload = StreamBlockAck{dev, seq, now};
    ev.def = &kTypeAudioPlayed;
    return ev;
}

Event make_xrun(uint32_t dev, uint64_t total, uint64_t now) {
    Event ev{};
    ev.type = kTypeStreamXrun;
    ev.source = dev;
    ev.ts_ns = now;
    ev.payload = StreamHealth{dev, total, now};
    ev.def = &kTypeStreamXrun;
    return ev;
}

}  // namespace

TEST_CASE("05：411 编码为 device_event 并带 dst=dialog", "[05][pure]") {
    struct Fx {
        Event event = make_played(3, 9, 1234);
        std::optional<std::string> body;
        json parsed;
    };

    auto build_event = [] { return std::make_unique<Fx>(); };
    auto run_encode = [](Fx& fx) {
        fx.body = doll::app::encode_stio_event(fx.event);
        if (fx.body) fx.parsed = json::parse(*fx.body, nullptr, false);
    };
    auto expect_json = [](const Fx& fx) {
        REQUIRE(fx.body.has_value());
        REQUIRE_FALSE(fx.parsed.is_discarded());
        REQUIRE(fx.parsed["op"] == "device_event");
        REQUIRE(fx.parsed["dst"] == "dialog");
        REQUIRE(fx.parsed["ev"] == 411);
        REQUIRE(fx.parsed["dev"] == 3);
        REQUIRE(fx.parsed["seq"] == 9);
        REQUIRE(fx.parsed["t"] == 1234);
    };

    auto fx = build_event();
    run_encode(*fx);
    expect_json(*fx);
}

TEST_CASE("05：412 编码为 device_event 并带 xruns", "[05][pure]") {
    struct Fx {
        Event event = make_xrun(4, 7, 5678);
        std::optional<std::string> body;
        json parsed;
    };

    auto build_event = [] { return std::make_unique<Fx>(); };
    auto run_encode = [](Fx& fx) {
        fx.body = doll::app::encode_stio_event(fx.event);
        if (fx.body) fx.parsed = json::parse(*fx.body, nullptr, false);
    };
    auto expect_json = [](const Fx& fx) {
        REQUIRE(fx.body.has_value());
        REQUIRE(fx.parsed["ev"] == 412);
        REQUIRE(fx.parsed["dev"] == 4);
        REQUIRE(fx.parsed["xruns"] == 7);
    };

    auto fx = build_event();
    run_encode(*fx);
    expect_json(*fx);
}

TEST_CASE("05：非观测事件不编码", "[05][pure]") {
    struct Fx {
        Event event{};
        std::optional<std::string> body;
    };

    auto build_other_event = [] {
        auto fx = std::make_unique<Fx>();
        fx->event.type = kTypeDeviceDead;
        fx->event.def = &kTypeDeviceDead;
        return fx;
    };
    auto run_encode = [](Fx& fx) { fx.body = doll::app::encode_stio_event(fx.event); };
    auto expect_empty = [](const Fx& fx) { REQUIRE_FALSE(fx.body.has_value()); };

    auto fx = build_other_event();
    run_encode(*fx);
    expect_empty(*fx);
}
