// biz-dialog 纯函数测：拼句切分、流末余量、messages 拼装、UTF-8 码点计数。
#include <catch2/catch_test_macros.hpp>

#include <deque>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "dlg.h"
#include "dlg_internal.h"

namespace {

using json = nlohmann::json;

DialogSpec make_spec(std::string persona, std::string system, uint32_t max_history) {
    DialogSpec spec;
    spec.persona = std::move(persona);
    spec.system = std::move(system);
    spec.max_history = max_history;
    return spec;
}

Turn make_turn(std::string heard, std::string reply) {
    Turn turn;
    turn.heard = std::move(heard);
    turn.reply = std::move(reply);
    return turn;
}

}  // namespace

TEST_CASE("dlg：next_sentence 在中文句号处切句并保留缓冲余量", "[dlg][pure]") {
    struct Fx {
        dlg::SentenceState state;
        std::optional<std::string> sentence;
        std::string rest;
    };

    auto build_state = [] {
        auto fx = std::make_unique<Fx>();
        fx->state.acc = "先说半句";
        return fx;
    };
    auto run_feed = [](Fx& fx) {
        fx.sentence = dlg::next_sentence(fx.state, "我是小希。再说一句", 60);
        fx.rest = fx.state.acc;
    };
    auto expect_sentence = [](const Fx& fx) {
        REQUIRE(fx.sentence.has_value());
        REQUIRE(*fx.sentence == "先说半句我是小希。");
        REQUIRE(fx.rest == "再说一句");
    };

    auto fx = build_state();
    run_feed(*fx);
    expect_sentence(*fx);
}

TEST_CASE("dlg：next_sentence 无标点时超 sentence_max 强切", "[dlg][pure]") {
    struct Fx {
        dlg::SentenceState state;
        std::optional<std::string> sentence;
        std::string rest;
    };

    auto build_state = [] {
        auto fx = std::make_unique<Fx>();
        fx->state.acc = "一二三";
        return fx;
    };
    auto run_feed = [](Fx& fx) {
        fx.sentence = dlg::next_sentence(fx.state, "四五六", 5);
        fx.rest = fx.state.acc;
    };
    auto expect_split_at_five = [](const Fx& fx) {
        REQUIRE(fx.sentence.has_value());
        REQUIRE(*fx.sentence == "一二三四五");
        REQUIRE(fx.rest == "六");
    };

    auto fx = build_state();
    run_feed(*fx);
    expect_split_at_five(*fx);
}

TEST_CASE("dlg：next_sentence 支持英文句点与流末 flush", "[dlg][pure]") {
    struct Fx {
        dlg::SentenceState state;
        std::optional<std::string> first;
        std::optional<std::string> tail;
        std::optional<std::string> empty;
    };

    auto build_state = [] { return std::make_unique<Fx>(); };
    auto run_feed = [](Fx& fx) {
        fx.first = dlg::next_sentence(fx.state, "hello. world", 60);
        fx.tail = dlg::flush_sentence(fx.state);
        fx.empty = dlg::flush_sentence(fx.state);
    };
    auto expect_two_units = [](const Fx& fx) {
        REQUIRE(fx.first.has_value());
        REQUIRE(*fx.first == "hello.");
        REQUIRE(fx.tail.has_value());
        REQUIRE(*fx.tail == " world");
        REQUIRE_FALSE(fx.empty.has_value());
    };

    auto fx = build_state();
    run_feed(*fx);
    expect_two_units(*fx);
}

TEST_CASE("dlg：build_messages 按 system + 历史 + 本轮拼装", "[dlg][pure]") {
    struct Fx {
        DialogSpec spec = make_spec("小希", "", 8);
        std::deque<Turn> history{make_turn("你好", "你好呀。"), make_turn("再见", "再见。")};
        json messages;
    };

    auto build_history = [] { return std::make_unique<Fx>(); };
    auto run_build = [](Fx& fx) {
        const auto text = dlg::build_messages(fx.spec, fx.history, "介绍一下自己");
        fx.messages = json::parse(text, nullptr, false);
    };
    auto expect_order = [](const Fx& fx) {
        REQUIRE_FALSE(fx.messages.is_discarded());
        REQUIRE(fx.messages.size() == 6u);
        REQUIRE(fx.messages[0]["role"] == "system");
        REQUIRE(fx.messages[0]["content"] == "你是小希。");
        REQUIRE(fx.messages[1]["role"] == "user");
        REQUIRE(fx.messages[1]["content"] == "你好");
        REQUIRE(fx.messages[2]["role"] == "assistant");
        REQUIRE(fx.messages[2]["content"] == "你好呀。");
        REQUIRE(fx.messages[3]["content"] == "再见");
        REQUIRE(fx.messages[4]["role"] == "assistant");
        REQUIRE(fx.messages[4]["content"] == "再见。");
        REQUIRE(fx.messages[5]["role"] == "user");
        REQUIRE(fx.messages[5]["content"] == "介绍一下自己");
    };

    auto fx = build_history();
    run_build(*fx);
    expect_order(*fx);
}

TEST_CASE("dlg：build_messages 优先用 system 模板而非人设", "[dlg][pure]") {
    struct Fx {
        DialogSpec spec = make_spec("小希", "固定系统提示", 8);
        json messages;
    };

    auto build_spec = [] { return std::make_unique<Fx>(); };
    auto run_build = [](Fx& fx) {
        fx.messages = json::parse(dlg::build_messages(fx.spec, {}, "你好"), nullptr, false);
    };
    auto expect_system_template = [](const Fx& fx) {
        REQUIRE(fx.messages.size() == 2u);
        REQUIRE(fx.messages[0]["content"] == "固定系统提示");
        REQUIRE(fx.messages[1]["content"] == "你好");
    };

    auto fx = build_spec();
    run_build(*fx);
    expect_system_template(*fx);
}

TEST_CASE("dlg：codepoints 按 UTF-8 码点计数", "[dlg][pure]") {
    struct Fx {
        size_t cjk = 0;
        size_t ascii = 0;
        size_t mixed = 0;
    };

    auto build_texts = [] { return std::make_unique<Fx>(); };
    auto run_count = [](Fx& fx) {
        fx.cjk = dlg::codepoints("你好呀");
        fx.ascii = dlg::codepoints("hello");
        fx.mixed = dlg::codepoints("你a好");
    };
    auto expect_counts = [](const Fx& fx) {
        REQUIRE(fx.cjk == 3u);
        REQUIRE(fx.ascii == 5u);
        REQUIRE(fx.mixed == 3u);
    };

    auto fx = build_texts();
    run_count(*fx);
    expect_counts(*fx);
}
