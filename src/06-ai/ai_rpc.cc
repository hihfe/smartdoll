// 06 AI 域：02 RPC 请求解析 / 响应编码 / 事件 notify 信封。
// 纯函数住本文件（无 I/O、无锁）；分派与投递住 ai.cc。
// 线上 JSON 约定见 doc/modules/06-ai.md「客户端 RPC 映射」。
#include "ai_internal.h"

#include <cmath>
#include <limits>
#include <optional>

#include <nlohmann/json.hpp>

namespace ai {
namespace {

using json = nlohmann::json;
using Json = nlohmann::json;

std::optional<uint64_t> read_u64(const Json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_number_integer()) return std::nullopt;
    if (it->is_number_unsigned()) return it->get<uint64_t>();
    const int64_t value = it->get<int64_t>();
    if (value < 0) return std::nullopt;
    return uint64_t(value);
}

std::optional<uint32_t> read_u32(const Json& object, const char* key) {
    const auto value = read_u64(object, key);
    if (!value || *value > std::numeric_limits<uint32_t>::max()) return std::nullopt;
    return uint32_t(*value);
}

std::optional<int32_t> read_i32(const Json& object, const char* key) {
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

std::optional<std::string> read_str(const Json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return std::nullopt;
    return it->get<std::string>();
}

std::optional<std::string> read_json_text(const Json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end()) return std::nullopt;
    if (it->is_string()) return it->get<std::string>();
    if (it->is_object() || it->is_array()) return it->dump();
    return std::nullopt;
}

std::optional<AudioFormat> parse_format(const Json& object) {
    const auto sample_rate = read_u32(object, "sample_rate");
    const auto channels = read_u32(object, "channels");
    const auto bits = read_u32(object, "bits_per_sample");
    if (!sample_rate || !channels || !bits) return std::nullopt;
    if (*sample_rate == 0 || *channels == 0 ||
        *channels > std::numeric_limits<uint16_t>::max())
        return std::nullopt;
    if (*bits != 8 && *bits != 16) return std::nullopt;
    uint32_t period = 0;
    if (const auto value = read_u32(object, "period_frames")) period = *value;
    return AudioFormat{*sample_rate, uint16_t(*channels), uint16_t(*bits), period};
}

std::expected<RpcCall, int32_t> parse_asr_open_call(const Json& parsed) {
    RpcCall call;
    call.op = RpcOp::kAsrOpen;
    const auto src = read_u32(parsed, "src");
    const auto events = read_u32(parsed, "events");
    const auto seg = read_u32(parsed, "seg");
    const auto fmt = parsed.find("fmt");
    if (!src || *src == 0 || !events || *events == 0 || !seg)
        return std::unexpected(int32_t(AiErr::kRejected));
    if (*seg != kSegUpstream && *seg != kSegVad)
        return std::unexpected(int32_t(AiErr::kRejected));
    if (fmt == parsed.end() || !fmt->is_object())
        return std::unexpected(int32_t(AiErr::kRejected));
    const auto format = parse_format(*fmt);
    if (!format) return std::unexpected(int32_t(AiErr::kRejected));
    call.asr.src = *src;
    call.asr.fmt = *format;
    call.asr.seg_mode = uint8_t(*seg);
    call.asr.lang = read_str(parsed, "lang").value_or("");
    call.events = *events;
    call.hint = read_u64(parsed, "hint").value_or(0);
    return call;
}

std::expected<RpcCall, int32_t> parse_kws_open_call(const Json& parsed) {
    RpcCall call;
    call.op = RpcOp::kKwsOpen;
    const auto src = read_u32(parsed, "src");
    const auto events = read_u32(parsed, "events");
    const auto fmt = parsed.find("fmt");
    if (!src || *src == 0 || !events || *events == 0)
        return std::unexpected(int32_t(AiErr::kRejected));
    if (fmt == parsed.end() || !fmt->is_object())
        return std::unexpected(int32_t(AiErr::kRejected));
    const auto format = parse_format(*fmt);
    if (!format) return std::unexpected(int32_t(AiErr::kRejected));
    call.kws.src = *src;
    call.kws.fmt = *format;
    call.kws.keywords = read_str(parsed, "keywords").value_or("");
    call.kws.keywords_buf = read_str(parsed, "keywords_buf").value_or("");
    if (call.kws.keywords.empty() && call.kws.keywords_buf.empty())
        return std::unexpected(int32_t(AiErr::kRejected));
    const auto threshold = parsed.find("threshold");
    if (threshold != parsed.end()) {
        if (!threshold->is_number()) return std::unexpected(int32_t(AiErr::kRejected));
        call.kws.threshold = threshold->get<float>();
        if (!std::isfinite(call.kws.threshold)) return std::unexpected(int32_t(AiErr::kRejected));
    }
    const auto score = parsed.find("score");
    if (score != parsed.end()) {
        if (!score->is_number()) return std::unexpected(int32_t(AiErr::kRejected));
        call.kws.score = score->get<float>();
        if (!std::isfinite(call.kws.score)) return std::unexpected(int32_t(AiErr::kRejected));
    }
    call.kws.cooldown_ms = read_u32(parsed, "cooldown_ms").value_or(1500);
    call.events = *events;
    call.hint = read_u64(parsed, "hint").value_or(0);
    return call;
}

std::expected<RpcCall, int32_t> parse_llm_call(const Json& parsed) {
    RpcCall call;
    call.op = RpcOp::kLlm;
    const auto events = read_u32(parsed, "events");
    const auto messages = read_json_text(parsed, "messages");
    if (!events || *events == 0 || !messages)
        return std::unexpected(int32_t(AiErr::kRejected));
    call.llm.messages = *messages;
    call.llm.options = read_json_text(parsed, "options").value_or("{}");
    call.events = *events;
    call.timeout_ns = read_u64(parsed, "timeout_ns").value_or(0);
    call.hint = read_u64(parsed, "hint").value_or(0);
    return call;
}

std::expected<RpcCall, int32_t> parse_tts_call(const Json& parsed) {
    RpcCall call;
    call.op = RpcOp::kTts;
    const auto route = read_u32(parsed, "route");
    const auto events = read_u32(parsed, "events");
    const auto fmt = parsed.find("fmt");
    const auto text = read_str(parsed, "text");
    if (!route || *route == 0 || !events || *events == 0 || !text)
        return std::unexpected(int32_t(AiErr::kRejected));
    if (fmt == parsed.end() || !fmt->is_object())
        return std::unexpected(int32_t(AiErr::kRejected));
    const auto format = parse_format(*fmt);
    if (!format) return std::unexpected(int32_t(AiErr::kRejected));
    call.tts.route = *route;
    call.tts.fmt = *format;
    call.tts.voice = read_str(parsed, "voice").value_or("");
    call.text = *text;
    call.events = *events;
    call.hint = read_u64(parsed, "hint").value_or(0);
    return call;
}

std::expected<RpcCall, int32_t> parse_cancel_call(const Json& parsed) {
    RpcCall call;
    call.op = RpcOp::kCancel;
    const auto task = read_u64(parsed, "task");
    if (!task || *task == 0) return std::unexpected(int32_t(AiErr::kRejected));
    call.task = *task;
    return call;
}

const EventDef* event_def_of(EventType type) {
    switch (type) {
        case kTypeAiError:      return &kTypeAiError;
        case kTypeAiCancelDone: return &kTypeAiCancelDone;
        case kTypeAiDead:       return &kTypeAiDead;
        case kTypeSpeechBegin:  return &kTypeSpeechBegin;
        case kTypeSpeechEnd:    return &kTypeSpeechEnd;
        case kTypeAsrFinal:     return &kTypeAsrFinal;
        case kTypeAsrPartial:   return &kTypeAsrPartial;
        case kTypeWakeHit:      return &kTypeWakeHit;
        case kTypeLlmDelta:     return &kTypeLlmDelta;
        case kTypeLlmDone:      return &kTypeLlmDone;
        case kTypeTtsBegin:     return &kTypeTtsBegin;
        case kTypeTtsDone:      return &kTypeTtsDone;
        default:                return nullptr;
    }
}

bool is_task_id_event(EventType type) {
    return type == kTypeAiCancelDone || type == kTypeTtsBegin || type == kTypeTtsDone;
}

std::expected<void, int32_t> fill_event_payload(Json& body, const Event& ev) {
    if (ev.type == kTypeSpeechBegin || ev.type == kTypeSpeechEnd) {
        const auto* seg = std::any_cast<SpeechSeg>(&ev.payload);
        if (!seg) return std::unexpected(int32_t(AiErr::kBadStream));
        body["task"] = seg->task;
        body["seg_seq"] = seg->seg_seq;
        return {};
    }
    if (ev.type == kTypeAsrFinal || ev.type == kTypeAsrPartial) {
        const auto* result = std::any_cast<AsrResult>(&ev.payload);
        if (!result) return std::unexpected(int32_t(AiErr::kBadStream));
        body["task"] = result->task;
        body["seg_seq"] = result->seg_seq;
        body["text"] = result->text;
        body["confidence"] = result->confidence;
        return {};
    }
    if (ev.type == kTypeWakeHit) {
        const auto* hit = std::any_cast<WakeHit>(&ev.payload);
        if (!hit) return std::unexpected(int32_t(AiErr::kBadStream));
        body["keyword"] = hit->keyword;
        body["score"] = hit->score;
        return {};
    }
    if (ev.type == kTypeLlmDelta) {
        const auto* delta = std::any_cast<LlmDelta>(&ev.payload);
        if (!delta) return std::unexpected(int32_t(AiErr::kBadStream));
        body["task"] = delta->task;
        body["text"] = delta->text;
        return {};
    }
    if (ev.type == kTypeLlmDone) {
        const auto* done = std::any_cast<LlmDone>(&ev.payload);
        if (!done) return std::unexpected(int32_t(AiErr::kBadStream));
        body["task"] = done->task;
        body["status"] = done->status;
        body["usage"] = done->usage;
        return {};
    }
    if (ev.type == kTypeAiError) {
        const auto* error = std::any_cast<AiErrorInfo>(&ev.payload);
        if (!error) return std::unexpected(int32_t(AiErr::kBadStream));
        body["task"] = error->task;
        body["err"] = error->err;
        body["what"] = error->what;
        return {};
    }
    if (ev.type == kTypeAiDead) {
        const auto* dead = std::any_cast<AiDeadInfo>(&ev.payload);
        if (!dead) return std::unexpected(int32_t(AiErr::kBadStream));
        body["why"] = dead->why;
        body["component"] = dead->component;
        return {};
    }
    if (is_task_id_event(ev.type)) {
        const auto* task = std::any_cast<TaskId>(&ev.payload);
        if (!task) return std::unexpected(int32_t(AiErr::kBadStream));
        body["task"] = *task;
        return {};
    }
    return std::unexpected(int32_t(AiErr::kBadStream));
}

std::expected<std::any, int32_t> decode_event_payload(EventType type, const Json& parsed,
                                                      uint64_t timestamp_ns) {
    if (type == kTypeSpeechBegin || type == kTypeSpeechEnd) {
        const auto task = read_u64(parsed, "task");
        const auto seg_seq = read_u32(parsed, "seg_seq");
        if (!task || !seg_seq) return std::unexpected(int32_t(AiErr::kBadStream));
        return std::any(SpeechSeg{*task, *seg_seq, timestamp_ns});
    }
    if (type == kTypeAsrFinal || type == kTypeAsrPartial) {
        const auto task = read_u64(parsed, "task");
        const auto seg_seq = read_u32(parsed, "seg_seq");
        const auto text = read_str(parsed, "text");
        const auto confidence = parsed.find("confidence");
        if (!task || !seg_seq || !text) return std::unexpected(int32_t(AiErr::kBadStream));
        float score = 0.0f;
        if (confidence != parsed.end() && confidence->is_number()) {
            score = confidence->get<float>();
            if (!std::isfinite(score)) return std::unexpected(int32_t(AiErr::kBadStream));
        }
        return std::any(AsrResult{*task, *seg_seq, *text, score, timestamp_ns});
    }
    if (type == kTypeWakeHit) {
        const auto keyword = read_str(parsed, "keyword");
        if (!keyword) return std::unexpected(int32_t(AiErr::kBadStream));
        float score = 0.0f;
        if (const auto it = parsed.find("score"); it != parsed.end() && it->is_number())
            score = it->get<float>();
        if (!std::isfinite(score)) return std::unexpected(int32_t(AiErr::kBadStream));
        return std::any(WakeHit{*keyword, score, timestamp_ns});
    }
    if (type == kTypeLlmDelta) {
        const auto task = read_u64(parsed, "task");
        const auto text = read_str(parsed, "text");
        if (!task || !text) return std::unexpected(int32_t(AiErr::kBadStream));
        return std::any(LlmDelta{*task, *text, timestamp_ns});
    }
    if (type == kTypeLlmDone) {
        const auto task = read_u64(parsed, "task");
        const auto status = read_i32(parsed, "status");
        if (!task || !status) return std::unexpected(int32_t(AiErr::kBadStream));
        return std::any(
            LlmDone{*task, *status, read_str(parsed, "usage").value_or(""), timestamp_ns});
    }
    if (type == kTypeAiError) {
        const auto task = read_u64(parsed, "task");
        const auto err = read_i32(parsed, "err");
        if (!task || !err) return std::unexpected(int32_t(AiErr::kBadStream));
        return std::any(
            AiErrorInfo{*task, *err, read_str(parsed, "what").value_or(""), timestamp_ns});
    }
    if (type == kTypeAiDead) {
        const auto why = read_i32(parsed, "why");
        if (!why) return std::unexpected(int32_t(AiErr::kBadStream));
        return std::any(
            AiDeadInfo{*why, read_str(parsed, "component").value_or(""), timestamp_ns});
    }
    if (is_task_id_event(type)) {
        const auto task = read_u64(parsed, "task");
        if (!task) return std::unexpected(int32_t(AiErr::kBadStream));
        return std::any(*task);
    }
    return std::unexpected(int32_t(AiErr::kBadStream));
}

}  // namespace

std::expected<RpcCall, int32_t> parse_rpc_call(std::string_view request_body) {
    const Json parsed = Json::parse(request_body.begin(), request_body.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object())
        return std::unexpected(int32_t(AiErr::kRejected));

    const auto op = read_str(parsed, "op");
    if (!op) return std::unexpected(int32_t(AiErr::kRejected));
    std::expected<RpcCall, int32_t> call = std::unexpected(int32_t(AiErr::kRejected));
    if (*op == "asr_open") call = parse_asr_open_call(parsed);
    else if (*op == "kws_open") call = parse_kws_open_call(parsed);
    else if (*op == "llm") call = parse_llm_call(parsed);
    else if (*op == "tts") call = parse_tts_call(parsed);
    else if (*op == "cancel") call = parse_cancel_call(parsed);
    if (!call) return call;
    // 客户端号段保护：hint 必须落在高位命名空间，避免与 06 自增号撞车。
    if (call->hint != 0 && call->hint < (1ull << 63))
        return std::unexpected(int32_t(AiErr::kRejected));
    return call;
}

std::string encode_rpc_ok(TaskId task) {
    Json body;
    body["ok"] = true;
    body["task"] = task;
    return body.dump();
}

std::string encode_rpc_fail() {
    Json body;
    body["ok"] = false;
    body["task"] = 0;
    return body.dump();
}

std::expected<std::string, int32_t> encode_event_envelope(const Event& ev) {
    if (event_def_of(ev.type) == nullptr)
        return std::unexpected(int32_t(AiErr::kBadStream));

    Json body;
    body["ev"] = ev.type;
    body["pipe"] = ev.pipe;
    body["ts"] = ev.ts_ns;
    if (const auto filled = fill_event_payload(body, ev); !filled)
        return std::unexpected(filled.error());
    return body.dump();
}

std::expected<Event, int32_t> decode_event_envelope(std::string_view envelope_body) {
    const Json parsed = Json::parse(envelope_body.begin(), envelope_body.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object())
        return std::unexpected(int32_t(AiErr::kBadStream));

    const auto type = read_u32(parsed, "ev");
    const auto pipe = read_u32(parsed, "pipe");
    if (!type || !pipe || *pipe == 0) return std::unexpected(int32_t(AiErr::kBadStream));
    const EventDef* def = event_def_of(*type);
    if (def == nullptr) return std::unexpected(int32_t(AiErr::kBadStream));

    Event ev{};
    ev.type = *type;
    ev.source = 0;
    ev.pipe = *pipe;
    ev.ts_ns = read_u64(parsed, "ts").value_or(0);
    ev.def = def;
    auto payload = decode_event_payload(*type, parsed, ev.ts_ns);
    if (!payload) return std::unexpected(payload.error());
    ev.payload = std::move(*payload);
    return ev;
}

}  // namespace ai
