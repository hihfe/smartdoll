// 06 AI 域：客户端半边（M2 对话进程）。
// 门面调用立即返回客户端任务号：请求带 hint，06 用同一号建任务；回执异步到本层，
// asr_open 成功回 502、失败回 500，其余任务失败也回 500。调用线程不等待网络往返。
// 线上格式见 doc/modules/06-ai.md「客户端 RPC 映射」。
#include "ai_internal.h"

#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "log.h"

namespace ai {
namespace {

using json = nlohmann::json;

json format_json(const AudioFormat& fmt) {
    return json{{"sample_rate", fmt.sample_rate},
                {"channels", fmt.channels},
                {"bits_per_sample", fmt.bits_per_sample},
                {"period_frames", fmt.period_frames}};
}

void post_app(ClientState& c, PipeId pipe, const EventDef& def, std::any payload) {
    if (pipe == kNoPipe) return;
    Event ev{};
    ev.type = def;
    ev.source = 0;
    ev.pipe = pipe;
    ev.ts_ns = clock_ns();
    ev.payload = std::move(payload);
    ev.def = &def;
    disp::post(*c.d, std::move(ev));
}

void post_failure(ClientState& c, PipeId pipe, TaskId task, int32_t err, std::string what) {
    doll::log::markf("ai", "error", "task=%llu err=%d what=%s", (unsigned long long)task,
                     int(err), what.c_str());
    post_app(c, pipe, kTypeAiError, AiErrorInfo{task, err, std::move(what), clock_ns()});
}

void forward_to_app(ClientState& c, Event ev) {
    if (c.app_events == kNoPipe) return;
    ev.pipe = c.app_events;
    disp::post(*c.d, std::move(ev));
}

const char* error_text(int32_t err) {
    switch (err) {
        case -1: return "rpc timeout";
        case -2: return "rpc broken";
        case -3: return "rpc rejected";
        default: return "rpc failed";
    }
}

void complete_response(ClientState& c, RequestId id, const IpcMessageView& view) {
    OutstandingCall call;
    {
        std::lock_guard lk(c.mu);
        auto it = c.outstanding.find(id);
        if (it == c.outstanding.end()) {
            if (c.early.size() > 64) c.early.clear();
            c.early[id] = view;
            return;
        }
        call = it->second;
        c.outstanding.erase(it);
    }

    RpcResult result;
    if (view.head.error_code == 0) {
        if (const auto parsed = parse_rpc_response(view.body)) result = *parsed;
    }
    if (!result.ok) {
        if (call.op == RpcOp::kCancel) return;   // 撤单失败不产生任务错误，避免误打断
        const int32_t err = view.head.error_code == int32_t(IpcError::kTimeout)
                                ? int32_t(AiErr::kTimeout)
                                : (view.head.error_code == int32_t(IpcError::kBroken)
                                       ? int32_t(AiErr::kBroken)
                                       : int32_t(AiErr::kRejected));
        post_failure(c, call.events, call.task, err, error_text(err));
        return;
    }
    if (call.op == RpcOp::kAsrOpen || call.op == RpcOp::kKwsOpen)
        post_app(c, call.events, kTypeAiOpenAck, call.task);
}

void fail_all(ClientState& c) {
    std::map<RequestId, OutstandingCall> outstanding;
    std::map<RequestId, IpcMessageView> early;
    {
        std::lock_guard lk(c.mu);
        outstanding.swap(c.outstanding);
        early.swap(c.early);
    }
    for (const auto& [id, call] : outstanding) {
        (void)id;
        if (call.op != RpcOp::kCancel && call.task != 0)
            post_failure(c, call.events, call.task, int32_t(AiErr::kBroken), "client stopped");
    }
}

}  // namespace

std::string encode_asr_open_request(const AsrSpec& spec, PipeId events, TaskId hint) {
    json body;
    body["op"] = "asr_open";
    body["hint"] = hint;
    body["src"] = spec.src;
    body["fmt"] = format_json(spec.fmt);
    body["seg"] = spec.seg_mode;
    body["lang"] = spec.lang;
    body["events"] = events;
    return body.dump();
}

std::string encode_kws_open_request(const KwsSpec& spec, PipeId events, TaskId hint) {
    json body;
    body["op"] = "kws_open";
    body["hint"] = hint;
    body["src"] = spec.src;
    body["fmt"] = format_json(spec.fmt);
    body["keywords"] = spec.keywords;
    body["keywords_buf"] = spec.keywords_buf;
    body["threshold"] = spec.threshold;
    body["score"] = spec.score;
    body["cooldown_ms"] = spec.cooldown_ms;
    body["events"] = events;
    return body.dump();
}

std::string encode_llm_request_call(const LlmRequest& request, PipeId events,
                                    uint64_t timeout_ns, TaskId hint) {
    json body;
    body["op"] = "llm";
    body["hint"] = hint;
    const json parsed_messages = json::parse(request.messages, nullptr, false);
    body["messages"] = parsed_messages.is_discarded() ? json(request.messages) : parsed_messages;
    const json parsed_options = json::parse(request.options, nullptr, false);
    body["options"] = parsed_options.is_discarded() ? json(request.options) : parsed_options;
    body["timeout_ns"] = timeout_ns;
    body["events"] = events;
    return body.dump();
}

std::string encode_tts_request(const TtsSpec& spec, std::string_view text, PipeId events,
                               TaskId hint) {
    json body;
    body["op"] = "tts";
    body["hint"] = hint;
    body["route"] = spec.route;
    body["fmt"] = format_json(spec.fmt);
    body["voice"] = spec.voice;
    body["text"] = std::string(text);
    body["events"] = events;
    return body.dump();
}

std::string encode_cancel_request(TaskId task) {
    return json{{"op", "cancel"}, {"task", task}}.dump();
}

std::expected<RpcResult, int32_t> parse_rpc_response(std::string_view body) {
    const json parsed = json::parse(body.begin(), body.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object())
        return std::unexpected(int32_t(AiErr::kBadStream));
    RpcResult result;
    result.ok = parsed.value("ok", false);
    result.task = TaskId(parsed.value("task", 0ull));
    return result;
}

void on_client_event(ClientState& c, const Event& ev) {
    switch (ev.type) {
        case kTypeIpcResponse: {
            const auto view = std::any_cast<IpcMessageView>(ev.payload);
            complete_response(c, view.head.request_id, view);
            break;
        }
        case kTypeIpcNotify: {
            const auto view = std::any_cast<IpcMessageView>(ev.payload);
            if (auto decoded = decode_event_envelope(view.body)) {
                forward_to_app(c, std::move(*decoded));
            } else {
                // 非 06 信封（hub 控制消息如 peer_down）：原样转投业务管道。
                forward_to_app(c, ev);
            }
            break;
        }
        case kTypeIpcDataReady:
            forward_to_app(c, ev);
            break;
        case kTypeIpcDataLost:
            forward_to_app(c, ev);
            break;
        case kTypeIpcBroken:
            fail_all(c);
            forward_to_app(c, ev);
            break;
        default:
            break;
    }
}

void client_shutdown(ClientState& c) {
    if (!c.live.exchange(false, std::memory_order_acq_rel)) return;
    fail_all(c);
}

TaskId client_next_task(Ai& ai) {
    ClientState* c = client_of(ai);
    if (!c || !c->live.load(std::memory_order_acquire)) return 0;
    if (c->hub.load(std::memory_order_acquire) == 0) return 0;
    return c->next_task.fetch_add(1, std::memory_order_relaxed);
}

bool client_send(Ai& ai, RpcOp op, TaskId task, PipeId events, std::string body,
                 uint64_t timeout_ns) {
    ClientState* c = client_of(ai);
    if (!c || !c->live.load(std::memory_order_acquire)) return false;
    const PeerId hub = c->hub.load(std::memory_order_acquire);
    if (hub == 0) return false;

    IpcMessage message{};
    message.body = std::move(body);
    const RequestId id = ipc::request(*c->ipc, hub, std::move(message), c->inbox, timeout_ns);
    if (id == 0) return false;   // 02 已停机/拒绝：未登记请求

    std::optional<IpcMessageView> early;
    {
        std::lock_guard lk(c->mu);
        c->outstanding[id] = OutstandingCall{task, op, events};
        if (auto it = c->early.find(id); it != c->early.end()) {
            early = std::move(it->second);
            c->early.erase(it);
        }
    }
    if (early) complete_response(*c, id, *early);
    return true;
}

bool client_cancel(Ai& ai, TaskId task) {
    if (task == 0) return false;
    return client_send(ai, RpcOp::kCancel, task, kNoPipe, encode_cancel_request(task),
                       5'000'000'000ull);
}

}  // namespace ai
