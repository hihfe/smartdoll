// 06 契约单测：事件号段/唯一性/Qos 行、AiErr 码值、任务与切句常量。
// 全部用例为 Arrange-Act-Assert 三段式（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <memory>
#include <set>
#include <type_traits>

#include "ai.h"
#include "policy.h"

namespace {

constexpr std::array<EventDef, 14> kAiEventRows{
    kTypeAiError,     kTypeAiCancelDone, kTypeAiDead,     kTypeSpeechBegin,
    kTypeSpeechEnd,   kTypeAsrFinal,     kTypeAsrPartial, kTypeAsrRunDone,
    kTypeLlmDelta,    kTypeLlmDone,      kTypeLlmFstTimer,
    kTypeTtsBegin,    kTypeTtsDone,      kTypeTtsRunDone,
};

}  // namespace

TEST_CASE("06：事件定义全部落在 500–599 且 id 唯一", "[06][contract]") {
    struct Fx {
        bool unique = false;          // 初值 false：Act 没跑到就过不了断言
        bool in_segment = false;      // 初值 false：同上
    };

    auto build_ai_event_table = [] {
        return std::make_unique<Fx>();
    };
    auto run_row_audit = [](Fx& fx) {
        fx.unique = rows_unique(kAiEventRows);
        fx.in_segment = rows_in_segments(kAiEventRows);
    };
    auto expect_rows_valid = [](const Fx& fx) {
        static_assert(rows_unique(kAiEventRows));
        static_assert(rows_in_segments(kAiEventRows));
        REQUIRE(fx.unique);
        REQUIRE(fx.in_segment);
    };

    auto fx = build_ai_event_table();
    run_row_audit(*fx);
    expect_rows_valid(*fx);
}

TEST_CASE("06：事件 Qos 行与文档一致（中间结果可丢，其余关键阻塞）", "[06][contract]") {
    struct Fx {
        Qos asr_partial = Qos::kBlock;   // 初值故意与期望相反：Act 没跑到就过不了断言
        Qos asr_final = Qos::kDropCount;
        Qos llm_delta = Qos::kDropCount;
        Qos tts_done = Qos::kDropCount;
        Qos ai_error = Qos::kDropCount;
    };

    auto build_qos_rows = [] {
        return std::make_unique<Fx>();
    };
    auto run_read_qos_rows = [](Fx& fx) {
        fx.asr_partial = kTypeAsrPartial.qos;
        fx.asr_final = kTypeAsrFinal.qos;
        fx.llm_delta = kTypeLlmDelta.qos;
        fx.tts_done = kTypeTtsDone.qos;
        fx.ai_error = kTypeAiError.qos;
    };
    auto expect_documented_qos = [](const Fx& fx) {
        static_assert(kTypeAsrPartial.qos == Qos::kDropCount);
        static_assert(kTypeAsrFinal.qos == Qos::kBlock);
        static_assert(kTypeLlmDelta.qos == Qos::kBlock);
        REQUIRE(fx.asr_partial == Qos::kDropCount);
        REQUIRE(fx.asr_final == Qos::kBlock);
        REQUIRE(fx.llm_delta == Qos::kBlock);
        REQUIRE(fx.tts_done == Qos::kBlock);
        REQUIRE(fx.ai_error == Qos::kBlock);
    };

    auto fx = build_qos_rows();
    run_read_qos_rows(*fx);
    expect_documented_qos(*fx);
}

TEST_CASE("06：AiErr 码值与文档一致且互不相同", "[06][contract]") {
    struct Fx {
        std::array<int32_t, 9> codes{};
        size_t unique = 0;
    };

    auto build_error_codes = [] {
        return std::make_unique<Fx>();
    };
    auto run_collect_error_codes = [](Fx& fx) {
        fx.codes = {
            int32_t(AiErr::kOk),        int32_t(AiErr::kTimeout), int32_t(AiErr::kBroken),
            int32_t(AiErr::kRejected),  int32_t(AiErr::kBadStream), int32_t(AiErr::kEngine),
            int32_t(AiErr::kCancelled), int32_t(AiErr::kTooLong),  int32_t(AiErr::kLost),
        };
        fx.unique = std::set<int32_t>(fx.codes.begin(), fx.codes.end()).size();
    };
    auto expect_documented_codes = [](const Fx& fx) {
        REQUIRE(fx.codes[0] == 0);
        REQUIRE(fx.codes[1] == -1);
        REQUIRE(fx.codes[2] == -2);
        REQUIRE(fx.codes[3] == -3);
        REQUIRE(fx.codes[4] == -4);
        REQUIRE(fx.codes[5] == -5);
        REQUIRE(fx.codes[6] == -6);
        REQUIRE(fx.codes[7] == -7);
        REQUIRE(fx.codes[8] == -8);
        REQUIRE(fx.unique == fx.codes.size());
    };

    auto fx = build_error_codes();
    run_collect_error_codes(*fx);
    expect_documented_codes(*fx);
}

TEST_CASE("06：AiDeps net/llm_endpoint 字段默认值（03 切换后）", "[06][contract]") {
    struct Fx {
        Net*      net = reinterpret_cast<Net*>(1);   // 初值非空哨兵：Act 没采样就过不了断言
        uint32_t  timeout_ms = 0;                    // 初值 0 与期望 20000 相反
        size_t    model_size = 1;                    // 初值非 0 与期望 0 相反
    };

    auto build_aiddeps_default_case = [] {
        return std::make_unique<Fx>();
    };
    auto run_read_new_field_defaults = [](Fx& fx) {
        AiDeps deps{};
        fx.net = deps.net;
        fx.timeout_ms = deps.llm_endpoint.timeout_ms;
        fx.model_size = deps.llm_endpoint.model.size();
    };
    auto expect_documented_defaults = [](const Fx& fx) {
        REQUIRE(fx.net == nullptr);
        REQUIRE(fx.timeout_ms == 20000);
        REQUIRE(fx.model_size == 0u);
    };

    auto fx = build_aiddeps_default_case();
    run_read_new_field_defaults(*fx);
    expect_documented_defaults(*fx);
}

TEST_CASE("06：TaskId/任务类别/切句模式常量值固定", "[06][contract]") {
    struct Fx {
        uint8_t asr_kind = 0;
        uint8_t llm_kind = 0;
        uint8_t tts_kind = 0;
        uint8_t upstream = 0;
        uint8_t vad = 0;
    };

    auto build_constant_case = [] {
        return std::make_unique<Fx>();
    };
    auto run_read_constants = [](Fx& fx) {
        fx.asr_kind = kTaskAsr;
        fx.llm_kind = kTaskLlm;
        fx.tts_kind = kTaskTts;
        fx.upstream = kSegUpstream;
        fx.vad = kSegVad;
    };
    auto expect_documented_values = [](const Fx& fx) {
        REQUIRE(fx.asr_kind == 1);
        REQUIRE(fx.llm_kind == 2);
        REQUIRE(fx.tts_kind == 3);
        REQUIRE(fx.upstream == 1);
        REQUIRE(fx.vad == 2);
        REQUIRE(std::is_same_v<TaskId, uint64_t>);
    };

    auto fx = build_constant_case();
    run_read_constants(*fx);
    expect_documented_values(*fx);
}
