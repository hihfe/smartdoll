// 06 客户端半边纯函数测：请求编码（asr_open/llm/tts/cancel）与响应解析。
// 线上格式见 doc/modules/06-ai.md「客户端 RPC 映射」。
#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "ai.h"
#include "ai_internal.h"

namespace {

using json = nlohmann::json;

AudioFormat format_16k(uint32_t period) { return AudioFormat{16000, 1, 16, period}; }

AsrSpec make_asr_spec(uint32_t src, uint8_t seg) {
    return AsrSpec{src, format_16k(160), seg, "zh"};
}

TtsSpec make_tts_spec(uint32_t route) { return TtsSpec{route, format_16k(1600), "1"}; }

}  // namespace

TEST_CASE("06：encode_asr_open_request 组出 op/src/fmt/seg/events", "[06][pure][client]") {
    struct Fx {
        AsrSpec spec = make_asr_spec(7, kSegVad);
        PipeId events = 42;
        TaskId hint = (1ull << 63) + 1;
        json parsed;
    };

    auto build_asr_spec = [] {
        auto fx = std::make_unique<Fx>();
        return fx;
    };
    auto run_encode = [](Fx& fx) {
        fx.parsed = json::parse(ai::encode_asr_open_request(fx.spec, fx.events, fx.hint),
                                 nullptr, false);
    };
    auto expect_fields = [](const Fx& fx) {
        REQUIRE_FALSE(fx.parsed.is_discarded());
        REQUIRE(fx.parsed["op"] == "asr_open");
        REQUIRE(fx.parsed["hint"] == (1ull << 63) + 1);
        REQUIRE(fx.parsed["src"] == 7);
        REQUIRE(fx.parsed["events"] == 42);
        REQUIRE(fx.parsed["seg"] == kSegVad);
        REQUIRE(fx.parsed["lang"] == "zh");
        REQUIRE(fx.parsed["fmt"]["sample_rate"] == 16000);
        REQUIRE(fx.parsed["fmt"]["channels"] == 1);
        REQUIRE(fx.parsed["fmt"]["bits_per_sample"] == 16);
        REQUIRE(fx.parsed["fmt"]["period_frames"] == 160);
    };

    auto fx = build_asr_spec();
    run_encode(*fx);
    expect_fields(*fx);
}

TEST_CASE("06：encode_llm_request_call 保留 messages/options 与首增量超时", "[06][pure][client]") {
    struct Fx {
        LlmRequest request{R"([{"role":"user","content":"你好"}])", R"({"temperature":0.2})"};
        PipeId events = 43;
        uint64_t timeout_ns = 2'000'000'000ull;
        TaskId hint = (1ull << 63) + 2;
        json parsed;
    };

    auto build_llm_request = [] {
        auto fx = std::make_unique<Fx>();
        return fx;
    };
    auto run_encode = [](Fx& fx) {
        const auto body = ai::encode_llm_request_call(fx.request, fx.events, fx.timeout_ns,
                                                      fx.hint);
        fx.parsed = json::parse(body, nullptr, false);
    };
    auto expect_fields = [](const Fx& fx) {
        REQUIRE_FALSE(fx.parsed.is_discarded());
        REQUIRE(fx.parsed["op"] == "llm");
        REQUIRE(fx.parsed["hint"] == (1ull << 63) + 2);
        REQUIRE(fx.parsed["events"] == 43);
        REQUIRE(fx.parsed["timeout_ns"] == 2'000'000'000ull);
        REQUIRE(fx.parsed["messages"][0]["content"] == "你好");
        REQUIRE(fx.parsed["options"]["temperature"] == 0.2);
    };

    auto fx = build_llm_request();
    run_encode(*fx);
    expect_fields(*fx);
}

TEST_CASE("06：encode_tts_request 组出 route/fmt/text/events", "[06][pure][client]") {
    struct Fx {
        TtsSpec spec = make_tts_spec(3);
        std::string text = "我是小希。";
        PipeId events = 44;
        TaskId hint = (1ull << 63) + 3;
        json parsed;
    };

    auto build_tts_request = [] {
        auto fx = std::make_unique<Fx>();
        return fx;
    };
    auto run_encode = [](Fx& fx) {
        const auto body = ai::encode_tts_request(fx.spec, fx.text, fx.events, fx.hint);
        fx.parsed = json::parse(body, nullptr, false);
    };
    auto expect_fields = [](const Fx& fx) {
        REQUIRE_FALSE(fx.parsed.is_discarded());
        REQUIRE(fx.parsed["op"] == "tts");
        REQUIRE(fx.parsed["hint"] == (1ull << 63) + 3);
        REQUIRE(fx.parsed["route"] == 3);
        REQUIRE(fx.parsed["events"] == 44);
        REQUIRE(fx.parsed["text"] == "我是小希。");
        REQUIRE(fx.parsed["fmt"]["period_frames"] == 1600);
    };

    auto fx = build_tts_request();
    run_encode(*fx);
    expect_fields(*fx);
}

TEST_CASE("06：encode_cancel_request 只带 op 与 task", "[06][pure][client]") {
    struct Fx {
        TaskId task = 9;
        json parsed;
    };

    auto build_cancel_request = [] {
        auto fx = std::make_unique<Fx>();
        return fx;
    };
    auto run_encode = [](Fx& fx) {
        fx.parsed = json::parse(ai::encode_cancel_request(fx.task), nullptr, false);
    };
    auto expect_fields = [](const Fx& fx) {
        REQUIRE(fx.parsed["op"] == "cancel");
        REQUIRE(fx.parsed["task"] == 9);
        REQUIRE(fx.parsed.size() == 2u);
    };

    auto fx = build_cancel_request();
    run_encode(*fx);
    expect_fields(*fx);
}

TEST_CASE("06：parse_rpc_response 解析成功与拒绝两种响应", "[06][pure][client]") {
    struct Fx {
        std::expected<ai::RpcResult, int32_t> ok;
        std::expected<ai::RpcResult, int32_t> refused;
        std::expected<ai::RpcResult, int32_t> broken;
    };

    auto build_response_bodies = [] {
        auto fx = std::make_unique<Fx>();
        return fx;
    };
    auto run_parse = [](Fx& fx) {
        fx.ok = ai::parse_rpc_response(R"({"ok":true,"task":17})");
        fx.refused = ai::parse_rpc_response(R"({"ok":false,"task":0})");
        fx.broken = ai::parse_rpc_response("not json");
    };
    auto expect_results = [](const Fx& fx) {
        REQUIRE(fx.ok.has_value());
        REQUIRE(fx.ok->ok);
        REQUIRE(fx.ok->task == 17);
        REQUIRE(fx.refused.has_value());
        REQUIRE_FALSE(fx.refused->ok);
        REQUIRE(fx.refused->task == 0);
        REQUIRE_FALSE(fx.broken.has_value());
        REQUIRE(fx.broken.error() == int32_t(AiErr::kBadStream));
    };

    auto fx = build_response_bodies();
    run_parse(*fx);
    expect_results(*fx);
}

TEST_CASE("06：RPC hint 必须落在客户端号段", "[06][pure][client]") {
    struct Fx {
        std::string low;
        std::string high;
        std::expected<ai::RpcCall, int32_t> low_result;
        std::expected<ai::RpcCall, int32_t> high_result;
    };

    auto build_bodies = [] {
        auto fx = std::make_unique<Fx>();
        nlohmann::json low{{"op", "asr_open"}, {"hint", 1}, {"src", 7},
                           {"seg", kSegVad},   {"events", 9},
                           {"fmt", {{"sample_rate", 16000}, {"channels", 1},
                                    {"bits_per_sample", 16}, {"period_frames", 320}}}};
        nlohmann::json high = low;
        high["hint"] = (1ull << 63) + 5;
        fx->low = low.dump();
        fx->high = high.dump();
        return fx;
    };
    auto run_parse = [](Fx& fx) {
        fx.low_result = ai::parse_rpc_call(fx.low);
        fx.high_result = ai::parse_rpc_call(fx.high);
    };
    auto expect_hint_range = [](const Fx& fx) {
        REQUIRE_FALSE(fx.low_result.has_value());
        REQUIRE(fx.low_result.error() == int32_t(AiErr::kRejected));
        REQUIRE(fx.high_result.has_value());
        REQUIRE(fx.high_result->hint == (1ull << 63) + 5);
    };

    auto fx = build_bodies();
    run_parse(*fx);
    expect_hint_range(*fx);
}
