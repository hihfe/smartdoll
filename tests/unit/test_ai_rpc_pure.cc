// 06 RPC 纯函数测：请求解析、响应编码、事件 notify 信封编解码、语音块头线格式。
// 全部用例为 Arrange-Act-Assert 三段式（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "ai_internal.h"

namespace {

using json = nlohmann::json;

std::string asr_open_body() {
    return R"({"op":"asr_open","src":7,"fmt":{"sample_rate":16000,"channels":1,)"
           R"("bits_per_sample":16,"period_frames":320},"seg":2,"lang":"zh","events":42})";
}

std::string llm_body() {
    return R"({"op":"llm","messages":{"role":"user","content":"你好"},)"
           R"("options":{"temperature":0.2},"timeout_ns":20000000000,"events":43})";
}

std::string tts_body() {
    return R"({"op":"tts","route":3,"fmt":{"sample_rate":16000,"channels":1,)"
           R"("bits_per_sample":16,"period_frames":320},"voice":"1","text":"你好","events":44})";
}

std::string cancel_body() {
    return R"({"op":"cancel","task":10})";
}

std::expected<Event, int32_t> envelope_roundtrip(const Event& original) {
    const auto body = ai::encode_event_envelope(original);
    if (!body) return std::unexpected(body.error());
    return ai::decode_event_envelope(*body);
}

}  // namespace

TEST_CASE("06 RPC：asr_open 请求解析出全部字段", "[06][rpc]") {
    struct Fx {
        std::string body;
        std::expected<ai::RpcCall, int32_t> call;
    };

    auto build_asr_open_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->body = asr_open_body();
        return fx;
    };
    auto run_parse_asr_open = [](Fx& fx) { fx.call = ai::parse_rpc_call(fx.body); };
    auto expect_asr_fields_restored = [](const Fx& fx) {
        REQUIRE(fx.call.has_value());
        const ai::RpcCall& call = *fx.call;
        REQUIRE(call.op == ai::RpcOp::kAsrOpen);
        REQUIRE(call.asr.src == 7u);
        REQUIRE(call.asr.fmt.sample_rate == 16000u);
        REQUIRE(call.asr.fmt.channels == 1u);
        REQUIRE(call.asr.fmt.bits_per_sample == 16u);
        REQUIRE(call.asr.fmt.period_frames == 320u);
        REQUIRE(call.asr.seg_mode == kSegVad);
        REQUIRE(call.asr.lang == "zh");
        REQUIRE(call.events == 42u);
    };

    auto fx = build_asr_open_request();
    run_parse_asr_open(*fx);
    expect_asr_fields_restored(*fx);
}

TEST_CASE("06 RPC：llm 请求解析出 messages/options/超时/管道", "[06][rpc]") {
    struct Fx {
        std::string body;
        std::expected<ai::RpcCall, int32_t> call;
    };

    auto build_llm_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->body = llm_body();
        return fx;
    };
    auto run_parse_llm = [](Fx& fx) { fx.call = ai::parse_rpc_call(fx.body); };
    auto expect_llm_fields_restored = [](const Fx& fx) {
        REQUIRE(fx.call.has_value());
        const ai::RpcCall& call = *fx.call;
        REQUIRE(call.op == ai::RpcOp::kLlm);
        REQUIRE(call.events == 43u);
        REQUIRE(call.timeout_ns == 20'000'000'000ull);
        const json messages = json::parse(call.llm.messages);
        REQUIRE(messages["role"] == "user");
        REQUIRE(messages["content"] == "你好");
        const json options = json::parse(call.llm.options);
        REQUIRE(options["temperature"] == 0.2);
    };

    auto fx = build_llm_request();
    run_parse_llm(*fx);
    expect_llm_fields_restored(*fx);
}

TEST_CASE("06 RPC：tts 请求解析出 route/fmt/voice/text/管道", "[06][rpc]") {
    struct Fx {
        std::string body;
        std::expected<ai::RpcCall, int32_t> call;
    };

    auto build_tts_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->body = tts_body();
        return fx;
    };
    auto run_parse_tts = [](Fx& fx) { fx.call = ai::parse_rpc_call(fx.body); };
    auto expect_tts_fields_restored = [](const Fx& fx) {
        REQUIRE(fx.call.has_value());
        const ai::RpcCall& call = *fx.call;
        REQUIRE(call.op == ai::RpcOp::kTts);
        REQUIRE(call.tts.route == 3u);
        REQUIRE(call.tts.fmt.sample_rate == 16000u);
        REQUIRE(call.tts.fmt.period_frames == 320u);
        REQUIRE(call.tts.voice == "1");
        REQUIRE(call.text == "你好");
        REQUIRE(call.events == 44u);
    };

    auto fx = build_tts_request();
    run_parse_tts(*fx);
    expect_tts_fields_restored(*fx);
}

TEST_CASE("06 RPC：cancel 请求解析出 task", "[06][rpc]") {
    struct Fx {
        std::string body;
        std::expected<ai::RpcCall, int32_t> call;
    };

    auto build_cancel_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->body = cancel_body();
        return fx;
    };
    auto run_parse_cancel = [](Fx& fx) { fx.call = ai::parse_rpc_call(fx.body); };
    auto expect_cancel_task_restored = [](const Fx& fx) {
        REQUIRE(fx.call.has_value());
        REQUIRE(fx.call->op == ai::RpcOp::kCancel);
        REQUIRE(fx.call->task == 10u);
    };

    auto fx = build_cancel_request();
    run_parse_cancel(*fx);
    expect_cancel_task_restored(*fx);
}

TEST_CASE("06 RPC：非法 JSON 与非对象请求被拒绝", "[06][rpc]") {
    struct Fx {
        std::vector<std::string> bodies;
        std::vector<bool> accepted;
    };

    auto build_malformed_bodies = [] {
        auto fx = std::make_unique<Fx>();
        fx->bodies = {"", "{", "[]", "\"op\"", "null"};
        return fx;
    };
    auto run_parse_each = [](Fx& fx) {
        for (const std::string& body : fx.bodies)
            fx.accepted.push_back(ai::parse_rpc_call(body).has_value());
    };
    auto expect_all_rejected = [](const Fx& fx) {
        for (size_t i = 0; i < fx.accepted.size(); ++i)
            REQUIRE_FALSE(fx.accepted[i]);
    };

    auto fx = build_malformed_bodies();
    run_parse_each(*fx);
    expect_all_rejected(*fx);
}

TEST_CASE("06 RPC：未知 op 被拒绝", "[06][rpc]") {
    struct Fx {
        std::string body;
        bool accepted = true;
    };

    auto build_unknown_op_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->body = R"({"op":"translate","events":1})";
        return fx;
    };
    auto run_parse_unknown_op = [](Fx& fx) {
        fx.accepted = ai::parse_rpc_call(fx.body).has_value();
    };
    auto expect_rejected = [](const Fx& fx) { REQUIRE_FALSE(fx.accepted); };

    auto fx = build_unknown_op_request();
    run_parse_unknown_op(*fx);
    expect_rejected(*fx);
}

TEST_CASE("06 RPC：asr_open 非法字段被拒绝", "[06][rpc]") {
    struct Fx {
        std::vector<std::pair<std::string, std::string>> cases;
        std::vector<bool> accepted;
    };

    auto build_invalid_field_cases = [] {
        auto fx = std::make_unique<Fx>();
        fx->cases.emplace_back("缺 fmt",
            R"({"op":"asr_open","src":1,"seg":1,"events":1})");
        fx->cases.emplace_back("sample_rate=0",
            R"({"op":"asr_open","src":1,"seg":1,"events":1,)"
            R"("fmt":{"sample_rate":0,"channels":1,"bits_per_sample":16}})");
        fx->cases.emplace_back("bits=32",
            R"({"op":"asr_open","src":1,"seg":1,"events":1,)"
            R"("fmt":{"sample_rate":16000,"channels":1,"bits_per_sample":32}})");
        fx->cases.emplace_back("seg=3",
            R"({"op":"asr_open","src":1,"seg":3,"events":1,)"
            R"("fmt":{"sample_rate":16000,"channels":1,"bits_per_sample":16}})");
        fx->cases.emplace_back("src=0",
            R"({"op":"asr_open","src":0,"seg":1,"events":1,)"
            R"("fmt":{"sample_rate":16000,"channels":1,"bits_per_sample":16}})");
        return fx;
    };
    auto run_parse_each = [](Fx& fx) {
        for (const auto& [name, body] : fx.cases) {
            INFO(name);
            fx.accepted.push_back(ai::parse_rpc_call(body).has_value());
        }
    };
    auto expect_all_rejected = [](const Fx& fx) {
        for (size_t i = 0; i < fx.accepted.size(); ++i)
            REQUIRE_FALSE(fx.accepted[i]);
    };

    auto fx = build_invalid_field_cases();
    run_parse_each(*fx);
    expect_all_rejected(*fx);
}

TEST_CASE("06 RPC：events=0 的订阅请求被拒绝", "[06][rpc]") {
    struct Fx {
        std::string body;
        bool accepted = true;
    };

    auto build_zero_events_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->body = R"({"op":"asr_open","src":1,"seg":1,"events":0,)"
                   R"("fmt":{"sample_rate":16000,"channels":1,"bits_per_sample":16}})";
        return fx;
    };
    auto run_parse_zero_events = [](Fx& fx) {
        fx.accepted = ai::parse_rpc_call(fx.body).has_value();
    };
    auto expect_rejected = [](const Fx& fx) { REQUIRE_FALSE(fx.accepted); };

    auto fx = build_zero_events_request();
    run_parse_zero_events(*fx);
    expect_rejected(*fx);
}

TEST_CASE("06 RPC：task=0 的 cancel 请求被拒绝", "[06][rpc]") {
    struct Fx {
        std::string body;
        bool accepted = true;
    };

    auto build_zero_task_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->body = R"({"op":"cancel","task":0})";
        return fx;
    };
    auto run_parse_zero_task = [](Fx& fx) {
        fx.accepted = ai::parse_rpc_call(fx.body).has_value();
    };
    auto expect_rejected = [](const Fx& fx) { REQUIRE_FALSE(fx.accepted); };

    auto fx = build_zero_task_request();
    run_parse_zero_task(*fx);
    expect_rejected(*fx);
}

TEST_CASE("06 RPC：成功响应编码 ok=true 且回 task", "[06][rpc]") {
    struct Fx {
        TaskId task = 0;
        std::string body;
    };

    auto build_task = [] {
        auto fx = std::make_unique<Fx>();
        fx->task = 9;
        return fx;
    };
    auto run_encode_ok = [](Fx& fx) { fx.body = ai::encode_rpc_ok(fx.task); };
    auto expect_ok_body = [](const Fx& fx) {
        const json body = json::parse(fx.body);
        REQUIRE(body["ok"] == true);
        REQUIRE(body["task"] == 9u);
    };

    auto fx = build_task();
    run_encode_ok(*fx);
    expect_ok_body(*fx);
}

TEST_CASE("06 RPC：失败响应编码 ok=false 且 task=0", "[06][rpc]") {
    struct Fx {
        std::string body;
    };

    auto build_empty = [] { return std::make_unique<Fx>(); };
    auto run_encode_fail = [](Fx& fx) { fx.body = ai::encode_rpc_fail(); };
    auto expect_fail_body = [](const Fx& fx) {
        const json body = json::parse(fx.body);
        REQUIRE(body["ok"] == false);
        REQUIRE(body["task"] == 0u);
    };

    auto fx = build_empty();
    run_encode_fail(*fx);
    expect_fail_body(*fx);
}

TEST_CASE("06 信封：SpeechSeg 往返保留任务/句序/管道", "[06][wire]") {
    struct Fx {
        Event original{};
        std::expected<Event, int32_t> decoded;
    };

    auto build_seg_event = [] {
        auto fx = std::make_unique<Fx>();
        fx->original = Event{kTypeSpeechBegin, 0, 42, 1234,
                             SpeechSeg{9, 3, 1234}, &kTypeSpeechBegin};
        return fx;
    };
    auto run_encode_decode = [](Fx& fx) {
        fx.decoded = envelope_roundtrip(fx.original);
    };
    auto expect_seg_restored = [](const Fx& fx) {
        REQUIRE(fx.decoded.has_value());
        const Event& ev = *fx.decoded;
        REQUIRE(ev.type == EventType(kTypeSpeechBegin));
        REQUIRE(ev.pipe == 42u);
        REQUIRE(ev.ts_ns == 1234u);
        const auto& seg = std::any_cast<const SpeechSeg&>(ev.payload);
        REQUIRE(seg.task == 9u);
        REQUIRE(seg.seg_seq == 3u);
        REQUIRE(seg.t_ns == 1234u);
    };

    auto fx = build_seg_event();
    run_encode_decode(*fx);
    expect_seg_restored(*fx);
}

TEST_CASE("06 信封：AsrResult 往返保留 UTF-8 文字与置信度", "[06][wire]") {
    struct Fx {
        Event original{};
        std::expected<Event, int32_t> decoded;
    };

    auto build_asr_result = [] {
        auto fx = std::make_unique<Fx>();
        const std::string text = "你好 \"世界\"\n";
        fx->original = Event{kTypeAsrFinal, 0, 43, 2000,
                             AsrResult{10, 2, text, 0.75f, 2000}, &kTypeAsrFinal};
        return fx;
    };
    auto run_encode_decode = [](Fx& fx) {
        fx.decoded = envelope_roundtrip(fx.original);
    };
    auto expect_asr_result_restored = [](const Fx& fx) {
        REQUIRE(fx.decoded.has_value());
        const auto& result = std::any_cast<const AsrResult&>(fx.decoded->payload);
        REQUIRE(result.task == 10u);
        REQUIRE(result.seg_seq == 2u);
        REQUIRE(result.text == "你好 \"世界\"\n");
        REQUIRE(result.confidence == 0.75f);
    };

    auto fx = build_asr_result();
    run_encode_decode(*fx);
    expect_asr_result_restored(*fx);
}

TEST_CASE("06 信封：LlmDelta 往返保留增量文字", "[06][wire]") {
    struct Fx {
        Event original{};
        std::expected<Event, int32_t> decoded;
    };

    auto build_delta = [] {
        auto fx = std::make_unique<Fx>();
        fx->original = Event{kTypeLlmDelta, 0, 44, 3000,
                             LlmDelta{11, "增量", 3000}, &kTypeLlmDelta};
        return fx;
    };
    auto run_encode_decode = [](Fx& fx) {
        fx.decoded = envelope_roundtrip(fx.original);
    };
    auto expect_delta_restored = [](const Fx& fx) {
        REQUIRE(fx.decoded.has_value());
        const auto& delta = std::any_cast<const LlmDelta&>(fx.decoded->payload);
        REQUIRE(delta.task == 11u);
        REQUIRE(delta.text == "增量");
        REQUIRE(delta.t_ns == 3000u);
    };

    auto fx = build_delta();
    run_encode_decode(*fx);
    expect_delta_restored(*fx);
}

TEST_CASE("06 信封：LlmDone 往返保留状态与 usage", "[06][wire]") {
    struct Fx {
        Event original{};
        std::expected<Event, int32_t> decoded;
    };

    auto build_done = [] {
        auto fx = std::make_unique<Fx>();
        fx->original = Event{kTypeLlmDone, 0, 45, 4000,
                             LlmDone{12, -1, R"({"tokens":8})", 4000}, &kTypeLlmDone};
        return fx;
    };
    auto run_encode_decode = [](Fx& fx) {
        fx.decoded = envelope_roundtrip(fx.original);
    };
    auto expect_done_restored = [](const Fx& fx) {
        REQUIRE(fx.decoded.has_value());
        const auto& done = std::any_cast<const LlmDone&>(fx.decoded->payload);
        REQUIRE(done.task == 12u);
        REQUIRE(done.status == -1);
        REQUIRE(done.usage == R"({"tokens":8})");
    };

    auto fx = build_done();
    run_encode_decode(*fx);
    expect_done_restored(*fx);
}

TEST_CASE("06 信封：AiErrorInfo 往返保留错误码与摘要", "[06][wire]") {
    struct Fx {
        Event original{};
        std::expected<Event, int32_t> decoded;
    };

    auto build_error = [] {
        auto fx = std::make_unique<Fx>();
        fx->original = Event{kTypeAiError, 0, 46, 5000,
                             AiErrorInfo{13, int32_t(AiErr::kLost), "lost", 5000},
                             &kTypeAiError};
        return fx;
    };
    auto run_encode_decode = [](Fx& fx) {
        fx.decoded = envelope_roundtrip(fx.original);
    };
    auto expect_error_restored = [](const Fx& fx) {
        REQUIRE(fx.decoded.has_value());
        const auto& error = std::any_cast<const AiErrorInfo&>(fx.decoded->payload);
        REQUIRE(error.task == 13u);
        REQUIRE(error.err == int32_t(AiErr::kLost));
        REQUIRE(error.what == "lost");
    };

    auto fx = build_error();
    run_encode_decode(*fx);
    expect_error_restored(*fx);
}

TEST_CASE("06 信封：TaskId 事件往返保留任务号", "[06][wire]") {
    struct Fx {
        Event original{};
        std::expected<Event, int32_t> decoded;
    };

    auto build_cancel_done = [] {
        auto fx = std::make_unique<Fx>();
        fx->original = Event{kTypeAiCancelDone, 0, 47, 6000, TaskId(14),
                             &kTypeAiCancelDone};
        return fx;
    };
    auto run_encode_decode = [](Fx& fx) {
        fx.decoded = envelope_roundtrip(fx.original);
    };
    auto expect_task_restored = [](const Fx& fx) {
        REQUIRE(fx.decoded.has_value());
        REQUIRE(std::any_cast<TaskId>(fx.decoded->payload) == 14u);
    };

    auto fx = build_cancel_done();
    run_encode_decode(*fx);
    expect_task_restored(*fx);
}

TEST_CASE("06 信封：AiDeadInfo 往返保留死因与组件", "[06][wire]") {
    struct Fx {
        Event original{};
        std::expected<Event, int32_t> decoded;
    };

    auto build_dead = [] {
        auto fx = std::make_unique<Fx>();
        fx->original = Event{kTypeAiDead, 0, 48, 7000,
                             AiDeadInfo{int32_t(AiErr::kEngine), "tts", 7000}, &kTypeAiDead};
        return fx;
    };
    auto run_encode_decode = [](Fx& fx) {
        fx.decoded = envelope_roundtrip(fx.original);
    };
    auto expect_dead_restored = [](const Fx& fx) {
        REQUIRE(fx.decoded.has_value());
        const auto& dead = std::any_cast<const AiDeadInfo&>(fx.decoded->payload);
        REQUIRE(dead.why == int32_t(AiErr::kEngine));
        REQUIRE(dead.component == "tts");
    };

    auto fx = build_dead();
    run_encode_decode(*fx);
    expect_dead_restored(*fx);
}

TEST_CASE("06 信封：未知事件号被拒绝", "[06][wire]") {
    struct Fx {
        std::string body;
        bool accepted = true;
    };

    auto build_unknown_event = [] {
        auto fx = std::make_unique<Fx>();
        fx->body = R"({"ev":999,"pipe":1,"ts":0})";
        return fx;
    };
    auto run_decode = [](Fx& fx) {
        fx.accepted = ai::decode_event_envelope(fx.body).has_value();
    };
    auto expect_rejected = [](const Fx& fx) { REQUIRE_FALSE(fx.accepted); };

    auto fx = build_unknown_event();
    run_decode(*fx);
    expect_rejected(*fx);
}

TEST_CASE("06 信封：缺 pipe 或坏 JSON 被拒绝", "[06][wire]") {
    struct Fx {
        std::vector<std::string> bodies;
        std::vector<bool> accepted;
    };

    auto build_bad_envelopes = [] {
        auto fx = std::make_unique<Fx>();
        fx->bodies = {R"({"ev":512,"task":1,"text":"hi"})", "{}", "not-json"};
        return fx;
    };
    auto run_decode_each = [](Fx& fx) {
        for (const std::string& body : fx.bodies)
            fx.accepted.push_back(ai::decode_event_envelope(body).has_value());
    };
    auto expect_all_rejected = [](const Fx& fx) {
        for (size_t i = 0; i < fx.accepted.size(); ++i)
            REQUIRE_FALSE(fx.accepted[i]);
    };

    auto fx = build_bad_envelopes();
    run_decode_each(*fx);
    expect_all_rejected(*fx);
}

TEST_CASE("media：VoiceBlockHeader 线格式经字节往返不丢字段", "[06][contract]") {
    struct Fx {
        VoiceBlockHeader original{};
        std::vector<std::byte> bytes;
        VoiceBlockHeader restored{};
        size_t pcm_offset = 0;
    };

    auto build_header = [] {
        auto fx = std::make_unique<Fx>();
        fx->original.peer = 7;
        fx->original.meta = VoiceMeta{16000, 1, 16, 3, 1};
        fx->original.pcm_len = 320;
        fx->pcm_offset = offsetof(VoiceBlockHeader, pcm_len);
        return fx;
    };
    auto run_memcpy_roundtrip = [](Fx& fx) {
        fx.bytes.resize(sizeof(VoiceBlockHeader));
        std::memcpy(fx.bytes.data(), &fx.original, sizeof(VoiceBlockHeader));
        std::memcpy(&fx.restored, fx.bytes.data(), sizeof(VoiceBlockHeader));
    };
    auto expect_fields_preserved_and_layout_locked = [](const Fx& fx) {
        static_assert(std::is_trivially_copyable_v<VoiceBlockHeader>);
        REQUIRE(fx.restored.peer == fx.original.peer);
        REQUIRE(fx.restored.meta.sample_rate == fx.original.meta.sample_rate);
        REQUIRE(fx.restored.meta.channels == fx.original.meta.channels);
        REQUIRE(fx.restored.meta.bits_per_sample == fx.original.meta.bits_per_sample);
        REQUIRE(fx.restored.meta.sequence == fx.original.meta.sequence);
        REQUIRE(fx.restored.meta.is_final == fx.original.meta.is_final);
        REQUIRE(fx.restored.pcm_len == fx.original.pcm_len);
        REQUIRE(fx.pcm_offset == 20u);
        REQUIRE(sizeof(VoiceBlockHeader) == 24u);
    };

    auto fx = build_header();
    run_memcpy_roundtrip(*fx);
    expect_fields_preserved_and_layout_locked(*fx);
}

TEST_CASE("06 RPC：kws_open 请求解析出词表/阈值/冷却/管道", "[06][rpc][wake]") {
    struct Fx {
        std::string body =
            R"({"op":"kws_open","src":1001,"fmt":{"sample_rate":16000,"channels":1,)"
            R"("bits_per_sample":16},"keywords":"data/kws/keywords.txt",)"
            R"("threshold":0.3,"score":1.5,"cooldown_ms":800,"events":45})";
        std::expected<ai::RpcCall, int32_t> call;
    };

    auto build_kws_open_request = [] { return std::make_unique<Fx>(); };
    auto run_parse_kws_open = [](Fx& fx) { fx.call = ai::parse_rpc_call(fx.body); };
    auto expect_kws_fields_restored = [](const Fx& fx) {
        REQUIRE(fx.call.has_value());
        const ai::RpcCall& call = *fx.call;
        REQUIRE(call.op == ai::RpcOp::kKwsOpen);
        REQUIRE(call.kws.src == 1001u);
        REQUIRE(call.kws.fmt.sample_rate == 16000u);
        REQUIRE(call.kws.keywords == "data/kws/keywords.txt");
        REQUIRE(call.kws.threshold == 0.3f);
        REQUIRE(call.kws.score == 1.5f);
        REQUIRE(call.kws.cooldown_ms == 800u);
        REQUIRE(call.events == 45u);
    };

    auto fx = build_kws_open_request();
    run_parse_kws_open(*fx);
    expect_kws_fields_restored(*fx);
}

TEST_CASE("06 RPC：kws_open 既无文件也无内联词表被拒绝", "[06][rpc][wake]") {
    struct Fx {
        std::string body =
            R"({"op":"kws_open","src":1001,"fmt":{"sample_rate":16000,"channels":1,)"
            R"("bits_per_sample":16},"events":45})";
        std::expected<ai::RpcCall, int32_t> call;
    };

    auto build_empty_keywords = [] { return std::make_unique<Fx>(); };
    auto run_parse = [](Fx& fx) { fx.call = ai::parse_rpc_call(fx.body); };
    auto expect_rejected = [](const Fx& fx) {
        REQUIRE_FALSE(fx.call.has_value());
        REQUIRE(fx.call.error() == int32_t(AiErr::kRejected));
    };

    auto fx = build_empty_keywords();
    run_parse(*fx);
    expect_rejected(*fx);
}

TEST_CASE("06 信封：WakeHit 往返保留关键词与得分", "[06][wire][wake]") {
    struct Fx {
        uint64_t t_ns = clock_ns();
        Event original{};
        std::expected<Event, int32_t> decoded;
    };

    auto build_wake_envelope = [] {
        auto fx = std::make_unique<Fx>();
        fx->original.type = kTypeWakeHit;
        fx->original.pipe = 46;
        fx->original.ts_ns = fx->t_ns;
        fx->original.payload = WakeHit{"小希", 0.75f, fx->t_ns};
        fx->original.def = &kTypeWakeHit;
        return fx;
    };
    auto run_roundtrip = [](Fx& fx) { fx.decoded = envelope_roundtrip(fx.original); };
    auto expect_fields_restored = [](const Fx& fx) {
        REQUIRE(fx.decoded.has_value());
        REQUIRE(fx.decoded->type == kTypeWakeHit);
        REQUIRE(fx.decoded->pipe == 46u);
        const auto* hit = std::any_cast<WakeHit>(&fx.decoded->payload);
        REQUIRE(hit != nullptr);
        REQUIRE(hit->keyword == "小希");
        REQUIRE(hit->score == 0.75f);
        REQUIRE(hit->t_ns == fx.t_ns);
    };

    auto fx = build_wake_envelope();
    run_roundtrip(*fx);
    expect_fields_restored(*fx);
}
