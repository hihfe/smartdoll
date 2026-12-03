// 03 终端线格式纯函数单测：12B 大端帧头、JSON 消息/语音元数据、限长与畸形拒绝。
// 全部用例为 Arrange-Act-Assert 三段式（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>
#include <vector>

#include "net_internal.h"

TEST_CASE("03：终端帧 encode/decode 往返保持 JSON 与 PCM", "[03][net][frame]") {
    struct Fx {
        net::Frame frame;
        std::vector<std::byte> wire;
        std::expected<net::Frame, NetErr> decoded;
    };

    auto build_frame = [] {
        auto fx = std::make_unique<Fx>();
        fx->frame.json = R"({"msg_type":"event","event_name":"tap"})";
        fx->frame.audio = {std::byte{0x01}, std::byte{0x02}, std::byte{0x03}};
        return fx;
    };
    auto run_roundtrip = [](Fx& fx) {
        fx.wire = net::encode_frame(fx.frame);
        fx.decoded = net::decode_frame(fx.wire);
    };
    auto expect_roundtrip = [](const Fx& fx) {
        REQUIRE(fx.wire.size() == 12u + fx.frame.json.size() + fx.frame.audio.size());
        REQUIRE(fx.decoded.has_value());
        REQUIRE(fx.decoded->json == fx.frame.json);
        REQUIRE(fx.decoded->audio == fx.frame.audio);
        REQUIRE(fx.decoded->head.total_len == fx.wire.size());
    };

    auto fx = build_frame();
    run_roundtrip(*fx);
    expect_roundtrip(*fx);
}

TEST_CASE("03：终端帧头校验拒绝长度不符与超限", "[03][net][frame]") {
    struct Fx {
        net::FrameHeader ok{.total_len = 14, .json_len = 2, .audio_len = 0};
        net::FrameHeader bad_total{.total_len = 13, .json_len = 2, .audio_len = 0};
        net::FrameHeader huge_json{.total_len = 12, .json_len = uint32_t(net::kMaxFrameJsonBytes + 1),
                                   .audio_len = 0};
        bool ok_valid = false;
        bool total_valid = true;
        bool json_valid = true;
    };

    auto build_headers = [] { return std::make_unique<Fx>(); };
    auto run_check = [](Fx& fx) {
        fx.ok_valid = net::check_frame_header(fx.ok);
        fx.total_valid = net::check_frame_header(fx.bad_total);
        fx.json_valid = net::check_frame_header(fx.huge_json);
    };
    auto expect_validation = [](const Fx& fx) {
        REQUIRE(fx.ok_valid);
        REQUIRE_FALSE(fx.total_valid);
        REQUIRE_FALSE(fx.json_valid);
    };

    auto fx = build_headers();
    run_check(*fx);
    expect_validation(*fx);
}

TEST_CASE("03：消息 JSON event/command 往返并保留 target/source", "[03][net][frame]") {
    struct Fx {
        OutgoingMessage event;
        OutgoingMessage command;
        std::expected<NetMessage, NetErr> event_in;
        std::expected<NetMessage, NetErr> command_in;
    };

    auto build_messages = [] {
        auto fx = std::make_unique<Fx>();
        fx->event.target = 9;
        fx->event.header = MessageHeader{"7", "event", 1234};
        fx->event.body = EventPayload{"tap", R"({"x":1})"};
        fx->command.target = 9;
        fx->command.header = MessageHeader{"7", "command", 5678};
        fx->command.body = CommandPayload{"move", R"({"dx":2})"};
        return fx;
    };
    auto run_message_roundtrip = [](Fx& fx) {
        fx.event_in = net::decode_message_json(net::encode_message_json(fx.event));
        fx.command_in = net::decode_message_json(net::encode_message_json(fx.command));
    };
    auto expect_message_fields = [](const Fx& fx) {
        REQUIRE(fx.event_in.has_value());
        REQUIRE(fx.event_in->from == 7u);
        REQUIRE(fx.event_in->header.msg_type == "event");
        REQUIRE(std::get<EventPayload>(fx.event_in->body).event_name == "tap");
        REQUIRE(fx.command_in.has_value());
        REQUIRE(fx.command_in->from == 7u);
        REQUIRE(fx.command_in->header.msg_type == "command");
        REQUIRE(std::get<CommandPayload>(fx.command_in->body).command == "move");
    };

    auto fx = build_messages();
    run_message_roundtrip(*fx);
    expect_message_fields(*fx);
}

TEST_CASE("03：语音元数据 JSON 往返，format 不占字段", "[03][net][frame]") {
    struct Fx {
        VoiceMeta meta{16000, 1, 16, 42, 1};
        std::string json_text;
        TerminalId terminal = 0;
        std::expected<VoiceMeta, NetErr> decoded;
    };

    auto build_voice = [] { return std::make_unique<Fx>(); };
    auto run_voice_roundtrip = [](Fx& fx) {
        fx.json_text = net::encode_voice_json(9, fx.meta);
        fx.decoded = net::decode_voice_json(fx.json_text, fx.terminal);
    };
    auto expect_voice_fields = [](const Fx& fx) {
        REQUIRE(fx.json_text.find("\"format\"") == std::string::npos);
        REQUIRE(fx.decoded.has_value());
        REQUIRE(fx.terminal == 9u);
        REQUIRE(fx.decoded->sample_rate == 16000u);
        REQUIRE(fx.decoded->channels == 1u);
        REQUIRE(fx.decoded->bits_per_sample == 16u);
        REQUIRE(fx.decoded->sequence == 42u);
        REQUIRE(fx.decoded->is_final == 1u);
    };

    auto fx = build_voice();
    run_voice_roundtrip(*fx);
    expect_voice_fields(*fx);
}

TEST_CASE("03：消息 JSON 非法 msg_type 返回 kBadStream", "[03][net][frame]") {
    struct Fx {
        std::expected<NetMessage, NetErr> decoded;
    };

    auto build_bad_message = [] { return std::make_unique<Fx>(); };
    auto run_decode_bad = [](Fx& fx) {
        fx.decoded = net::decode_message_json(R"({"source":"1","msg_type":"nope"})");
    };
    auto expect_bad_stream = [](const Fx& fx) {
        REQUIRE_FALSE(fx.decoded.has_value());
        REQUIRE(fx.decoded.error() == NetErr::kBadStream);
    };

    auto fx = build_bad_message();
    run_decode_bad(*fx);
    expect_bad_stream(*fx);
}
