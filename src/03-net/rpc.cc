// ===== rpc.cc：03 客户端门面的 02 RPC 对端半边（P2.2） =====
// 线上 JSON 约定见 doc/modules/03-network.md「客户端 RPC 映射」：
//   请求 {"op":"connect|send_text|send_http|close", ...}
//   响应 {"ok":true,...} / {"ok":false}
//   事件回程 {"ev":200|202|203|206|207,"pipe":N,"ts":...,<负载字段>}
//   200 文本块的原始字节可能切在 UTF-8 中间，用 chunk_b64 承载，避免 JSON dump 抛错。
// 语义：请求/响应与超时销账全用 02 既有裁决，03 不另立请求表；
// 03 进程侧 send_http 本地入队即返，事件经 notify 信封回客户端声明的管道。

#include "net_internal.h"

#include <limits>
#include <utility>

#include <nlohmann/json.hpp>

namespace net {
namespace {

using json = nlohmann::json;

constexpr char kBase64Alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int base64_value(char ch) {
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9') return ch - '0' + 52;
    if (ch == '+') return 62;
    if (ch == '/') return 63;
    return -1;
}

std::optional<uint64_t> read_u64(const json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer()) return std::nullopt;
    if (it->is_number_unsigned()) return it->get<uint64_t>();
    const int64_t value = it->get<int64_t>();
    if (value < 0) return std::nullopt;
    return uint64_t(value);
}

std::optional<uint32_t> read_u32(const json& object, const char* key) {
    const auto value = read_u64(object, key);
    if (!value || *value > std::numeric_limits<uint32_t>::max()) return std::nullopt;
    return uint32_t(*value);
}

std::optional<int32_t> read_i32(const json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end()) return std::nullopt;
    if (it->is_number_unsigned()) {
        const uint64_t value = it->get<uint64_t>();
        if (value > uint64_t(std::numeric_limits<int32_t>::max())) return std::nullopt;
        return int32_t(value);
    }
    if (!it->is_number_integer()) return std::nullopt;
    const int64_t value = it->get<int64_t>();
    if (value < std::numeric_limits<int32_t>::min() ||
        value > std::numeric_limits<int32_t>::max())
        return std::nullopt;
    return int32_t(value);
}

std::optional<std::string> read_str(const json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return std::nullopt;
    return it->get<std::string>();
}

std::expected<HttpRequestSpec, int32_t> parse_spec(const json& value) {
    if (!value.is_object()) return std::unexpected(int32_t(IpcError::kRejected));
    HttpRequestSpec spec;
    const auto method = read_str(value, "method");
    const auto path = read_str(value, "path");
    if (!method || !path) return std::unexpected(int32_t(IpcError::kRejected));
    spec.method = *method;
    spec.path = *path;
    if (const auto body = read_str(value, "body")) spec.body = *body;
    if (const auto headers = value.find("headers"); headers != value.end()) {
        if (!headers->is_array()) return std::unexpected(int32_t(IpcError::kRejected));
        for (const auto& item : *headers) {
            if (!item.is_object()) return std::unexpected(int32_t(IpcError::kRejected));
            const auto name = read_str(item, "name");
            const auto header_value = read_str(item, "value");
            if (!name || !header_value) return std::unexpected(int32_t(IpcError::kRejected));
            spec.headers.push_back(HttpHeader{*name, *header_value});
        }
    }
    return spec;
}

int32_t ipc_error_of(SendOutcome outcome) {
    switch (outcome) {
    case SendOutcome::kOk:       return int32_t(IpcError::kOk);
    case SendOutcome::kBroken:   return int32_t(IpcError::kBroken);
    case SendOutcome::kBusy:     return int32_t(IpcError::kBusy);
    case SendOutcome::kRejected: return int32_t(IpcError::kRejected);
    }
    return int32_t(IpcError::kRejected);
}

json headers_json(const std::vector<HttpHeader>& headers) {
    json out = json::array();
    for (const auto& header : headers)
        out.push_back(json{{"name", header.name}, {"value", header.value}});
    return out;
}

std::expected<std::vector<HttpHeader>, int32_t> parse_headers(const json& value) {
    std::vector<HttpHeader> headers;
    if (!value.is_array()) return std::unexpected(int32_t(IpcError::kRejected));
    for (const auto& item : value) {
        if (!item.is_object()) return std::unexpected(int32_t(IpcError::kRejected));
        const auto name = read_str(item, "name");
        const auto header_value = read_str(item, "value");
        if (!name || !header_value) return std::unexpected(int32_t(IpcError::kRejected));
        headers.push_back(HttpHeader{*name, *header_value});
    }
    return headers;
}

std::expected<OutgoingMessage, int32_t> parse_outgoing_message(const json& value) {
    if (!value.is_object()) return std::unexpected(int32_t(IpcError::kRejected));
    const auto target = read_u32(value, "target");
    if (!target) return std::unexpected(int32_t(IpcError::kRejected));
    OutgoingMessage message;
    message.target = *target;
    message.header.source = read_str(value, "source").value_or("");
    message.header.msg_type = read_str(value, "msg_type").value_or("");
    message.header.timestamp = value.value("timestamp", int64_t(0));
    if (message.header.msg_type == "event") {
        message.body = EventPayload{read_str(value, "event_name").value_or(""),
                                    read_str(value, "payload").value_or("{}")};
    } else if (message.header.msg_type == "command") {
        message.body = CommandPayload{read_str(value, "command").value_or(""),
                                      read_str(value, "params").value_or("{}")};
    } else {
        return std::unexpected(int32_t(IpcError::kRejected));
    }
    return message;
}

}  // namespace

std::string base64_encode(std::string_view bytes) {
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    size_t i = 0;
    while (i + 3 <= bytes.size()) {
        const uint32_t value = (uint32_t(uint8_t(bytes[i])) << 16) |
                               (uint32_t(uint8_t(bytes[i + 1])) << 8) |
                               uint32_t(uint8_t(bytes[i + 2]));
        out.push_back(kBase64Alphabet[(value >> 18) & 0x3f]);
        out.push_back(kBase64Alphabet[(value >> 12) & 0x3f]);
        out.push_back(kBase64Alphabet[(value >> 6) & 0x3f]);
        out.push_back(kBase64Alphabet[value & 0x3f]);
        i += 3;
    }
    const size_t rest = bytes.size() - i;
    if (rest == 1) {
        const uint32_t value = uint32_t(uint8_t(bytes[i])) << 16;
        out.push_back(kBase64Alphabet[(value >> 18) & 0x3f]);
        out.push_back(kBase64Alphabet[(value >> 12) & 0x3f]);
        out.append("==");
    } else if (rest == 2) {
        const uint32_t value = (uint32_t(uint8_t(bytes[i])) << 16) |
                               (uint32_t(uint8_t(bytes[i + 1])) << 8);
        out.push_back(kBase64Alphabet[(value >> 18) & 0x3f]);
        out.push_back(kBase64Alphabet[(value >> 12) & 0x3f]);
        out.push_back(kBase64Alphabet[(value >> 6) & 0x3f]);
        out.push_back('=');
    }
    return out;
}

std::expected<std::string, int32_t> base64_decode(std::string_view text) {
    if (text.empty()) return std::string{};
    if (text.size() % 4 != 0)
        return std::unexpected(int32_t(IpcError::kRejected));
    std::string out;
    out.reserve(text.size() / 4 * 3);
    for (size_t i = 0; i < text.size(); i += 4) {
        const char c0 = text[i];
        const char c1 = text[i + 1];
        const char c2 = text[i + 2];
        const char c3 = text[i + 3];
        const int v0 = base64_value(c0);
        const int v1 = base64_value(c1);
        if (v0 < 0 || v1 < 0) return std::unexpected(int32_t(IpcError::kRejected));

        const bool pad2 = c2 == '=';
        const bool pad1 = c3 == '=';
        if (pad2) {
            if (!pad1 || i + 4 != text.size())
                return std::unexpected(int32_t(IpcError::kRejected));
            out.push_back(char((v0 << 2) | (v1 >> 4)));
            continue;
        }

        const int v2 = base64_value(c2);
        if (v2 < 0) return std::unexpected(int32_t(IpcError::kRejected));
        out.push_back(char((v0 << 2) | (v1 >> 4)));
        out.push_back(char(((v1 & 0x0f) << 4) | (v2 >> 2)));
        if (pad1) {
            if (i + 4 != text.size())
                return std::unexpected(int32_t(IpcError::kRejected));
            continue;
        }

        const int v3 = base64_value(c3);
        if (v3 < 0) return std::unexpected(int32_t(IpcError::kRejected));
        out.push_back(char(((v2 & 0x03) << 6) | v3));
    }
    return out;
}

std::expected<NetRpcCall, int32_t> parse_net_rpc_call(std::string_view body) {
    const json parsed = json::parse(body.begin(), body.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object())
        return std::unexpected(int32_t(IpcError::kRejected));
    const auto op = read_str(parsed, "op");
    if (!op) return std::unexpected(int32_t(IpcError::kRejected));

    NetRpcCall call;
    if (*op == "connect") {
        call.op = NetRpcCall::Op::kConnect;
        const auto addr = read_str(parsed, "addr");
        const auto events = read_u32(parsed, "events");
        const auto shape = read_u32(parsed, "shape");
        const auto timeout = read_u64(parsed, "timeout_ns");
        if (!addr || !events || *events == 0 || !shape) return std::unexpected(int32_t(IpcError::kRejected));
        if (*shape != kTextStream && *shape != kHttpStream)
            return std::unexpected(int32_t(IpcError::kRejected));
        call.addr = *addr;
        call.events = *events;
        call.shape = uint8_t(*shape);
        call.timeout_ns = timeout.value_or(0);
        return call;
    }
    if (*op == "send_text") {
        call.op = NetRpcCall::Op::kSendText;
        const auto conn = read_u64(parsed, "conn");
        const auto text = read_str(parsed, "text");
        if (!conn || !text) return std::unexpected(int32_t(IpcError::kRejected));
        call.conn = *conn;
        call.text = *text;
        return call;
    }
    if (*op == "send_http") {
        call.op = NetRpcCall::Op::kSendHttp;
        const auto conn = read_u64(parsed, "conn");
        const auto spec = parsed.find("spec");
        if (!conn || spec == parsed.end()) return std::unexpected(int32_t(IpcError::kRejected));
        auto parsed_spec = parse_spec(*spec);
        if (!parsed_spec) return std::unexpected(parsed_spec.error());
        call.conn = *conn;
        call.spec = std::move(*parsed_spec);
        return call;
    }
    if (*op == "send_message") {
        call.op = NetRpcCall::Op::kSendMessage;
        const auto message = parsed.find("msg");
        if (message == parsed.end()) return std::unexpected(int32_t(IpcError::kRejected));
        auto parsed_message = parse_outgoing_message(*message);
        if (!parsed_message) return std::unexpected(parsed_message.error());
        call.message = std::move(*parsed_message);
        return call;
    }
    if (*op == "close") {
        call.op = NetRpcCall::Op::kClose;
        const auto conn = read_u64(parsed, "conn");
        if (!conn) return std::unexpected(int32_t(IpcError::kRejected));
        call.conn = *conn;
        return call;
    }
    return std::unexpected(int32_t(IpcError::kRejected));
}

std::string encode_net_rpc_request(const NetRpcCall& call) {
    json body;
    switch (call.op) {
    case NetRpcCall::Op::kConnect:
        body["op"] = "connect";
        body["addr"] = call.addr;
        body["shape"] = call.shape;
        body["events"] = call.events;
        body["timeout_ns"] = call.timeout_ns;
        break;
    case NetRpcCall::Op::kSendText:
        body["op"] = "send_text";
        body["conn"] = call.conn;
        body["text"] = call.text;
        break;
    case NetRpcCall::Op::kSendHttp:
        body["op"] = "send_http";
        body["conn"] = call.conn;
        body["spec"] = json{{"method", call.spec.method},
                            {"path", call.spec.path},
                            {"headers", headers_json(call.spec.headers)},
                            {"body", call.spec.body}};
        break;
    case NetRpcCall::Op::kSendMessage: {
        body["op"] = "send_message";
        const json message = json::parse(encode_message_json(call.message), nullptr, false);
        body["msg"] = message.is_discarded() ? json::object() : message;
        break;
    }
    case NetRpcCall::Op::kClose:
        body["op"] = "close";
        body["conn"] = call.conn;
        break;
    }
    return body.dump();
}

std::expected<NetRpcResponse, int32_t> parse_net_rpc_response(std::string_view body) {
    const json parsed = json::parse(body.begin(), body.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object())
        return std::unexpected(int32_t(IpcError::kRejected));
    NetRpcResponse response;
    response.ok = parsed.value("ok", false);
    response.conn = parsed.value("conn", ConnId(0));
    return response;
}

std::string encode_net_rpc_ok_conn(ConnId conn) {
    return json{{"ok", true}, {"conn", conn}}.dump();
}

std::string encode_net_rpc_ok() { return json{{"ok", true}}.dump(); }

std::string encode_net_rpc_fail() { return json{{"ok", false}}.dump(); }

std::expected<std::string, int32_t> encode_net_event_envelope(const Event& ev, PipeId pipe) {
    json body;
    body["ev"] = ev.type;
    body["pipe"] = pipe;
    body["ts"] = ev.ts_ns;

    const auto* conn_info = std::any_cast<NetConnInfo>(&ev.payload);
    if (ev.type == EventType(kTypeNetUp) || ev.type == EventType(kTypeNetDown)) {
        if (!conn_info) return std::unexpected(int32_t(IpcError::kRejected));
        body["conn"] = conn_info->conn;
        body["terminal"] = conn_info->terminal;
        body["why"] = conn_info->why;
        return body.dump();
    }
    if (ev.type == EventType(kTypeNetText)) {
        const auto* text = std::any_cast<NetText>(&ev.payload);
        if (!text) return std::unexpected(int32_t(IpcError::kRejected));
        body["conn"] = text->conn;
        body["chunk_b64"] = base64_encode(text->chunk);
        return body.dump();
    }
    if (ev.type == EventType(kTypeNetHttpHead)) {
        const auto* head = std::any_cast<HttpHead>(&ev.payload);
        if (!head) return std::unexpected(int32_t(IpcError::kRejected));
        body["conn"] = head->conn;
        body["status"] = head->status;
        body["headers"] = headers_json(head->headers);
        return body.dump();
    }
    if (ev.type == EventType(kTypeNetTextEnd)) {
        const auto* end = std::any_cast<NetTextEnd>(&ev.payload);
        if (!end) return std::unexpected(int32_t(IpcError::kRejected));
        body["conn"] = end->conn;
        body["why"] = end->why;
        body["bytes"] = end->bytes;
        return body.dump();
    }
    if (ev.type == EventType(kTypeNetMessage)) {
        const auto* message = std::any_cast<NetMessage>(&ev.payload);
        if (!message) return std::unexpected(int32_t(IpcError::kRejected));
        body["from"] = message->from;
        body["header"] = json{{"source", message->header.source},
                              {"msg_type", message->header.msg_type},
                              {"timestamp", message->header.timestamp}};
        if (const auto* event = std::get_if<EventPayload>(&message->body)) {
            body["event_name"] = event->event_name;
            body["payload"] = event->payload_json;
        } else if (const auto* command = std::get_if<CommandPayload>(&message->body)) {
            body["command"] = command->command;
            body["params"] = command->params_json;
        }
        return body.dump();
    }
    return std::unexpected(int32_t(IpcError::kRejected));
}

std::expected<Event, int32_t> decode_net_event_envelope(std::string_view envelope_body) {
    const json parsed = json::parse(envelope_body.begin(), envelope_body.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object())
        return std::unexpected(int32_t(IpcError::kRejected));
    const auto type = read_u32(parsed, "ev");
    const auto pipe = read_u32(parsed, "pipe");
    if (!type || !pipe || *pipe == 0) return std::unexpected(int32_t(IpcError::kRejected));

    Event ev{};
    ev.type = *type;
    ev.pipe = *pipe;
    ev.ts_ns = read_u64(parsed, "ts").value_or(0);

    if (*type == EventType(kTypeNetUp) || *type == EventType(kTypeNetDown)) {
        const auto conn = read_u64(parsed, "conn");
        const auto terminal = read_u32(parsed, "terminal");
        const auto why = read_i32(parsed, "why");
        if (!conn || !terminal || !why) return std::unexpected(int32_t(IpcError::kRejected));
        ev.source = SourceId(*conn);
        ev.payload = NetConnInfo{*conn, *terminal, *why};
        ev.def = *type == EventType(kTypeNetUp) ? &kTypeNetUp : &kTypeNetDown;
        return ev;
    }
    if (*type == EventType(kTypeNetText)) {
        const auto conn = read_u64(parsed, "conn");
        const auto chunk_b64 = read_str(parsed, "chunk_b64");
        if (!conn || !chunk_b64) return std::unexpected(int32_t(IpcError::kRejected));
        auto chunk = base64_decode(*chunk_b64);
        if (!chunk) return std::unexpected(chunk.error());
        ev.source = SourceId(*conn);
        ev.payload = NetText{*conn, std::move(*chunk)};
        ev.def = &kTypeNetText;
        return ev;
    }
    if (*type == EventType(kTypeNetMessage)) {
        const auto from = read_u32(parsed, "from");
        const auto header = parsed.find("header");
        if (!from || header == parsed.end() || !header->is_object())
            return std::unexpected(int32_t(IpcError::kRejected));
        NetMessage message;
        message.from = *from;
        message.header.source = read_str(*header, "source").value_or("");
        message.header.msg_type = read_str(*header, "msg_type").value_or("");
        message.header.timestamp = header->value("timestamp", int64_t(0));
        if (message.header.msg_type == "event") {
            message.body = EventPayload{read_str(parsed, "event_name").value_or(""),
                                        read_str(parsed, "payload").value_or("{}")};
        } else if (message.header.msg_type == "command") {
            message.body = CommandPayload{read_str(parsed, "command").value_or(""),
                                          read_str(parsed, "params").value_or("{}")};
        } else {
            return std::unexpected(int32_t(IpcError::kRejected));
        }
        ev.source = SourceId(*from);
        ev.payload = std::move(message);
        ev.def = &kTypeNetMessage;
        return ev;
    }
    if (*type == EventType(kTypeNetHttpHead)) {
        const auto conn = read_u64(parsed, "conn");
        const auto status = read_i32(parsed, "status");
        const auto headers = parsed.find("headers");
        if (!conn || !status || headers == parsed.end())
            return std::unexpected(int32_t(IpcError::kRejected));
        auto parsed_headers = parse_headers(*headers);
        if (!parsed_headers) return std::unexpected(parsed_headers.error());
        ev.source = SourceId(*conn);
        ev.payload = HttpHead{*conn, *status, std::move(*parsed_headers)};
        ev.def = &kTypeNetHttpHead;
        return ev;
    }
    if (*type == EventType(kTypeNetTextEnd)) {
        const auto conn = read_u64(parsed, "conn");
        const auto why = read_i32(parsed, "why");
        const auto bytes = read_u64(parsed, "bytes");
        if (!conn || !why || !bytes) return std::unexpected(int32_t(IpcError::kRejected));
        ev.source = SourceId(*conn);
        ev.payload = NetTextEnd{*conn, *why, *bytes};
        ev.def = &kTypeNetTextEnd;
        return ev;
    }
    return std::unexpected(int32_t(IpcError::kRejected));
}

// ===== 02 请求分派（03 进程侧；与 02 既有请求/响应语义一致） =====

void on_net_rpc_request(Net& net, const Event& ev) {
    const auto view = std::any_cast<IpcMessageView>(ev.payload);
    auto call = parse_net_rpc_call(view.body);
    if (!call) {
        IpcMessage response{};
        response.body = encode_net_rpc_fail();
        ipc::respond(net.ipc, view.from, view.head.request_id, std::move(response),
                     call.error());
        return;
    }

    IpcMessage response{};
    int32_t err = 0;
    switch (call->op) {
    case NetRpcCall::Op::kConnect: {
        const ConnId conn = connect_impl(net, call->addr, call->shape, call->events,
                                         call->timeout_ns, view.from);
        if (conn == 0) {
            response.body = encode_net_rpc_fail();
            err = net.stopped() ? int32_t(IpcError::kBroken) : int32_t(IpcError::kRejected);
        } else {
            response.body = encode_net_rpc_ok_conn(conn);
        }
        break;
    }
    case NetRpcCall::Op::kSendText: {
        const SendOutcome outcome = send_text_outcome(net, call->conn, call->text);
        response.body = outcome == SendOutcome::kOk ? encode_net_rpc_ok() : encode_net_rpc_fail();
        err = ipc_error_of(outcome);
        break;
    }
    case NetRpcCall::Op::kSendHttp: {
        const SendOutcome outcome = send_http_outcome(net, call->conn, call->spec);
        response.body = outcome == SendOutcome::kOk ? encode_net_rpc_ok() : encode_net_rpc_fail();
        err = ipc_error_of(outcome);
        break;
    }
    case NetRpcCall::Op::kSendMessage: {
        const SendOutcome outcome = send_message_outcome(net, call->message);
        response.body = outcome == SendOutcome::kOk ? encode_net_rpc_ok() : encode_net_rpc_fail();
        err = ipc_error_of(outcome);
        break;
    }
    case NetRpcCall::Op::kClose: {
        (void)close_conn(net, call->conn);   // 幂等：已关也回 ok
        response.body = encode_net_rpc_ok();
        break;
    }
    }
    ipc::respond(net.ipc, view.from, view.head.request_id, std::move(response), err);
}

}  // namespace net
