// 03 02 RPC 纯函数单测（P2.2）：请求解析、响应编码、事件 notify 信封往返。
// 全部用例为 Arrange-Act-Assert 三段式（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <any>
#include <memory>
#include <string>
#include <utility>

#include "net_internal.h"

namespace {

Event make_event(EventType type, std::any payload) {
    Event ev{};
    ev.type = type;
    ev.source = 0;
    ev.pipe = 0;
    ev.ts_ns = 1;
    ev.payload = std::move(payload);
    return ev;
}

}  // namespace

TEST_CASE("03：RPC 解析 connect（addr/shape/events/timeout）", "[03][net_rpc]") {
    struct Fx {
        std::string body =
            R"({"op":"connect","addr":"127.0.0.1:8080","shape":3,"events":42,"timeout_ns":123})";
        std::expected<net::NetRpcCall, int32_t> call;
    };

    auto build_connect_request = [] { return std::make_unique<Fx>(); };
    auto run_parse_connect = [](Fx& fx) { fx.call = net::parse_net_rpc_call(fx.body); };
    auto expect_connect_fields = [](const Fx& fx) {
        REQUIRE(fx.call.has_value());
        REQUIRE(fx.call->op == net::NetRpcCall::Op::kConnect);
        REQUIRE(fx.call->addr == "127.0.0.1:8080");
        REQUIRE(fx.call->shape == kHttpStream);
        REQUIRE(fx.call->events == 42u);
        REQUIRE(fx.call->timeout_ns == 123u);
    };

    auto fx = build_connect_request();
    run_parse_connect(*fx);
    expect_connect_fields(*fx);
}

TEST_CASE("03：RPC 解析 send_http 的 spec（method/path/headers/body）", "[03][net_rpc]") {
    struct Fx {
        std::string body = R"({"op":"send_http","conn":7,"spec":{)"
                           R"("method":"POST","path":"/v1/chat/completions",)"
                           R"("headers":[{"name":"Accept","value":"text/event-stream"}],)"
                           R"("body":"{\"messages\":[]}"}})";
        std::expected<net::NetRpcCall, int32_t> call;
    };

    auto build_send_http_request = [] { return std::make_unique<Fx>(); };
    auto run_parse_send_http = [](Fx& fx) { fx.call = net::parse_net_rpc_call(fx.body); };
    auto expect_spec_fields = [](const Fx& fx) {
        REQUIRE(fx.call.has_value());
        REQUIRE(fx.call->op == net::NetRpcCall::Op::kSendHttp);
        REQUIRE(fx.call->conn == 7u);
        REQUIRE(fx.call->spec.method == "POST");
        REQUIRE(fx.call->spec.path == "/v1/chat/completions");
        REQUIRE(fx.call->spec.headers.size() == 1u);
        REQUIRE(fx.call->spec.headers[0].name == "Accept");
        REQUIRE(fx.call->spec.body == R"({"messages":[]})");
    };

    auto fx = build_send_http_request();
    run_parse_send_http(*fx);
    expect_spec_fields(*fx);
}

TEST_CASE("03：RPC 解析 send_message 的 target/msg", "[03][net_rpc]") {
    struct Fx {
        std::string body = R"({"op":"send_message","msg":{)"
                           R"("target":7,"source":"1","msg_type":"event",)"
                           R"("event_name":"tap","payload":"{}","timestamp":9}})";
        std::expected<net::NetRpcCall, int32_t> call;
    };

    auto build_send_message = [] { return std::make_unique<Fx>(); };
    auto run_parse_send_message = [](Fx& fx) { fx.call = net::parse_net_rpc_call(fx.body); };
    auto expect_message_fields = [](const Fx& fx) {
        REQUIRE(fx.call.has_value());
        REQUIRE(fx.call->op == net::NetRpcCall::Op::kSendMessage);
        REQUIRE(fx.call->message.target == 7u);
        REQUIRE(fx.call->message.header.source == "1");
        REQUIRE(fx.call->message.header.msg_type == "event");
        REQUIRE(std::get<EventPayload>(fx.call->message.body).event_name == "tap");
    };

    auto fx = build_send_message();
    run_parse_send_message(*fx);
    expect_message_fields(*fx);
}

TEST_CASE("03：RPC 解析 close 并对缺字段/未知 op 报 kRejected", "[03][net_rpc]") {
    struct Fx {
        std::string close_body = R"({"op":"close","conn":9})";
        std::string missing_conn = R"({"op":"close"})";
        std::string unknown_op = R"({"op":"nope"})";
        std::string bad_json = "{";
        std::expected<net::NetRpcCall, int32_t> close_call;
        std::expected<net::NetRpcCall, int32_t> missing_call;
        std::expected<net::NetRpcCall, int32_t> unknown_call;
        std::expected<net::NetRpcCall, int32_t> bad_call;
    };

    auto build_bad_requests = [] { return std::make_unique<Fx>(); };
    auto run_parse_requests = [](Fx& fx) {
        fx.close_call = net::parse_net_rpc_call(fx.close_body);
        fx.missing_call = net::parse_net_rpc_call(fx.missing_conn);
        fx.unknown_call = net::parse_net_rpc_call(fx.unknown_op);
        fx.bad_call = net::parse_net_rpc_call(fx.bad_json);
    };
    auto expect_close_ok_and_rest_rejected = [](const Fx& fx) {
        REQUIRE(fx.close_call.has_value());
        REQUIRE(fx.close_call->op == net::NetRpcCall::Op::kClose);
        REQUIRE(fx.close_call->conn == 9u);
        REQUIRE_FALSE(fx.missing_call.has_value());
        REQUIRE_FALSE(fx.unknown_call.has_value());
        REQUIRE_FALSE(fx.bad_call.has_value());
        REQUIRE(fx.missing_call.error() == int32_t(IpcError::kRejected));
        REQUIRE(fx.unknown_call.error() == int32_t(IpcError::kRejected));
        REQUIRE(fx.bad_call.error() == int32_t(IpcError::kRejected));
    };

    auto fx = build_bad_requests();
    run_parse_requests(*fx);
    expect_close_ok_and_rest_rejected(*fx);
}

TEST_CASE("03：事件 notify 信封 206/207 往返保持字段", "[03][net_rpc]") {
    struct Fx {
        HttpHead head{.conn = 7, .status = 206,
                      .headers = {HttpHeader{"retry-after", "1"}}};
        NetTextEnd end{.conn = 7, .why = -1, .bytes = 42};
        std::expected<std::string, int32_t> head_body;
        std::expected<std::string, int32_t> end_body;
        std::expected<Event, int32_t> head_event;
        std::expected<Event, int32_t> end_event;
    };

    auto build_event_samples = [] { return std::make_unique<Fx>(); };
    auto run_encode_and_decode = [](Fx& fx) {
        const Event head_event = make_event(kTypeNetHttpHead, fx.head);
        const Event end_event = make_event(kTypeNetTextEnd, fx.end);
        fx.head_body = net::encode_net_event_envelope(head_event, 42);
        fx.end_body = net::encode_net_event_envelope(end_event, 42);
        if (fx.head_body) fx.head_event = net::decode_net_event_envelope(*fx.head_body);
        if (fx.end_body) fx.end_event = net::decode_net_event_envelope(*fx.end_body);
    };
    auto expect_roundtrip_fields = [](const Fx& fx) {
        REQUIRE(fx.head_body.has_value());
        REQUIRE(fx.end_body.has_value());
        REQUIRE(fx.head_event.has_value());
        REQUIRE(fx.end_event.has_value());
        REQUIRE(fx.head_event->type == EventType(kTypeNetHttpHead));
        REQUIRE(fx.head_event->pipe == 42u);
        const auto* head = std::any_cast<HttpHead>(&fx.head_event->payload);
        REQUIRE(head != nullptr);
        REQUIRE(head->conn == 7u);
        REQUIRE(head->status == 206);
        REQUIRE(head->headers.size() == 1u);
        REQUIRE(head->headers[0].name == "retry-after");
        const auto* end = std::any_cast<NetTextEnd>(&fx.end_event->payload);
        REQUIRE(end != nullptr);
        REQUIRE(end->conn == 7u);
        REQUIRE(end->why == -1);
        REQUIRE(end->bytes == 42u);
    };

    auto fx = build_event_samples();
    run_encode_and_decode(*fx);
    expect_roundtrip_fields(*fx);
}

TEST_CASE("03：事件 notify 信封 201 NetMessage 往返保持字段", "[03][net_rpc]") {
    struct Fx {
        NetMessage message{7, MessageHeader{"7", "event", 9},
                           EventPayload{"tap", R"({"x":1})"}};
        std::expected<std::string, int32_t> body;
        std::expected<Event, int32_t> decoded;
    };

    auto build_message_event = [] { return std::make_unique<Fx>(); };
    auto run_message_roundtrip = [](Fx& fx) {
        fx.body = net::encode_net_event_envelope(
            make_event(kTypeNetMessage, fx.message), 42);
        if (fx.body) fx.decoded = net::decode_net_event_envelope(*fx.body);
    };
    auto expect_message_fields = [](const Fx& fx) {
        REQUIRE(fx.body.has_value());
        REQUIRE(fx.decoded.has_value());
        const auto* message = std::any_cast<NetMessage>(&fx.decoded->payload);
        REQUIRE(message != nullptr);
        REQUIRE(message->from == 7u);
        REQUIRE(message->header.msg_type == "event");
        REQUIRE(std::get<EventPayload>(message->body).event_name == "tap");
    };

    auto fx = build_message_event();
    run_message_roundtrip(*fx);
    expect_message_fields(*fx);
}

TEST_CASE("03：事件 notify 信封 200/202/203 往返保持字段", "[03][net_rpc]") {
    struct Fx {
        NetText text{.conn = 8, .chunk = "data: hi\n"};
        NetConnInfo up{.conn = 8, .terminal = 0, .why = 0};
        NetConnInfo down{.conn = 8, .terminal = 0, .why = -1};
        std::expected<Event, int32_t> text_event;
        std::expected<Event, int32_t> up_event;
        std::expected<Event, int32_t> down_event;
    };

    auto build_event_samples = [] { return std::make_unique<Fx>(); };
    auto run_roundtrip = [](Fx& fx) {
        const auto text_body = net::encode_net_event_envelope(
            make_event(kTypeNetText, fx.text), 9);
        const auto up_body = net::encode_net_event_envelope(
            make_event(kTypeNetUp, fx.up), 9);
        const auto down_body = net::encode_net_event_envelope(
            make_event(kTypeNetDown, fx.down), 9);
        if (text_body) fx.text_event = net::decode_net_event_envelope(*text_body);
        if (up_body) fx.up_event = net::decode_net_event_envelope(*up_body);
        if (down_body) fx.down_event = net::decode_net_event_envelope(*down_body);
    };
    auto expect_fields = [](const Fx& fx) {
        REQUIRE(fx.text_event.has_value());
        REQUIRE(fx.up_event.has_value());
        REQUIRE(fx.down_event.has_value());
        const auto* text = std::any_cast<NetText>(&fx.text_event->payload);
        REQUIRE(text != nullptr);
        REQUIRE(text->chunk == "data: hi\n");
        const auto* up = std::any_cast<NetConnInfo>(&fx.up_event->payload);
        REQUIRE(up != nullptr);
        REQUIRE(up->conn == 8u);
        const auto* down = std::any_cast<NetConnInfo>(&fx.down_event->payload);
        REQUIRE(down != nullptr);
        REQUIRE(down->why == -1);
    };

    auto fx = build_event_samples();
    run_roundtrip(*fx);
    expect_fields(*fx);
}

TEST_CASE("03：事件 notify 信封承载切在 UTF-8 中间的原始字节", "[03][net_rpc]") {
    struct Fx {
        std::string chunk;
        std::expected<std::string, int32_t> body;
        std::expected<Event, int32_t> decoded;
    };

    auto build_split_chunk = [] {
        auto fx = std::make_unique<Fx>();
        fx->chunk = "data: ";
        fx->chunk.push_back(char(0xE4));   // “你”的首字节：故意停在 UTF-8 中间
        return fx;
    };
    auto run_roundtrip = [](Fx& fx) {
        fx.body = net::encode_net_event_envelope(
            make_event(kTypeNetText, NetText{3, fx.chunk}), 7);
        if (fx.body) fx.decoded = net::decode_net_event_envelope(*fx.body);
    };
    auto expect_bytes_preserved = [](const Fx& fx) {
        REQUIRE(fx.body.has_value());
        REQUIRE(fx.decoded.has_value());
        const auto* text = std::any_cast<NetText>(&fx.decoded->payload);
        REQUIRE(text != nullptr);
        REQUIRE(text->chunk == fx.chunk);
    };

    auto fx = build_split_chunk();
    run_roundtrip(*fx);
    expect_bytes_preserved(*fx);
}
