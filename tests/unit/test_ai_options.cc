// doll-ai 启动参数：--asr-type 与 env 的优先级、缺值/未知参数/缺 --sock 的错误路径。
#include <catch2/catch_test_macros.hpp>

#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

#include "ai_options.h"

namespace {

std::vector<std::string_view> make_args(std::initializer_list<const char*> items) {
    std::vector<std::string_view> args;
    args.reserve(items.size());
    for (const char* item : items) args.emplace_back(item);
    return args;
}

}  // namespace

TEST_CASE("06：--asr-type 覆盖 DOLL_SHERPA_ASR_TYPE", "[06][pure][options]") {
    struct Fx {
        std::vector<std::string_view> args = make_args({"--sock", "s", "--asr-type", "paraformer"});
        doll::app::AiOptions opt;
        doll::app::AiParseResult result;
    };

    auto build_cli = [] { return std::make_unique<Fx>(); };
    auto run_parse = [](Fx& fx) {
        fx.result = doll::app::parse_ai_options(fx.args, "whisper", nullptr, fx.opt);
    };
    auto expect_cli_wins = [](const Fx& fx) {
        REQUIRE(fx.result.ok);
        CHECK(fx.opt.asr_type == "paraformer");
    };

    auto fx = build_cli();
    run_parse(*fx);
    expect_cli_wins(*fx);
}

TEST_CASE("06：未给 --asr-type 时 env 生效", "[06][pure][options]") {
    struct Fx {
        std::vector<std::string_view> args = make_args({"--sock", "s"});
        doll::app::AiOptions opt;
        doll::app::AiParseResult result;
    };

    auto build_env_only = [] { return std::make_unique<Fx>(); };
    auto run_parse = [](Fx& fx) {
        fx.result = doll::app::parse_ai_options(fx.args, "transducer", nullptr, fx.opt);
    };
    auto expect_env = [](const Fx& fx) {
        REQUIRE(fx.result.ok);
        CHECK(fx.opt.asr_type == "transducer");
    };

    auto fx = build_env_only();
    run_parse(*fx);
    expect_env(*fx);
}

TEST_CASE("06：CLI 与 env 都缺省时 asr_type 为 auto", "[06][pure][options]") {
    struct Fx {
        std::vector<std::string_view> args = make_args({"--sock", "s"});
        doll::app::AiOptions opt;
        doll::app::AiParseResult result;
    };

    auto build_default = [] { return std::make_unique<Fx>(); };
    auto run_parse = [](Fx& fx) {
        fx.result = doll::app::parse_ai_options(fx.args, nullptr, nullptr, fx.opt);
    };
    auto expect_auto = [](const Fx& fx) {
        REQUIRE(fx.result.ok);
        CHECK(fx.opt.asr_type == "auto");
    };

    auto fx = build_default();
    run_parse(*fx);
    expect_auto(*fx);
}

TEST_CASE("06：未知参数报错且不返回成功", "[06][pure][options]") {
    struct Fx {
        std::vector<std::string_view> args = make_args({"--sock", "s", "--nope"});
        doll::app::AiOptions opt;
        doll::app::AiParseResult result;
    };

    auto build_unknown = [] { return std::make_unique<Fx>(); };
    auto run_parse = [](Fx& fx) {
        fx.result = doll::app::parse_ai_options(fx.args, nullptr, nullptr, fx.opt);
    };
    auto expect_error = [](const Fx& fx) {
        CHECK(!fx.result.ok);
        CHECK(fx.result.error.find("unknown") != std::string::npos);
    };

    auto fx = build_unknown();
    run_parse(*fx);
    expect_error(*fx);
}

TEST_CASE("06：参数缺值时点名该参数", "[06][pure][options]") {
    struct Fx {
        std::vector<std::string_view> args = make_args({"--sock", "s", "--asr-type"});
        doll::app::AiOptions opt;
        doll::app::AiParseResult result;
    };

    auto build_missing_value = [] { return std::make_unique<Fx>(); };
    auto run_parse = [](Fx& fx) {
        fx.result = doll::app::parse_ai_options(fx.args, nullptr, nullptr, fx.opt);
    };
    auto expect_error = [](const Fx& fx) {
        CHECK(!fx.result.ok);
        CHECK(fx.result.error.find("--asr-type") != std::string::npos);
    };

    auto fx = build_missing_value();
    run_parse(*fx);
    expect_error(*fx);
}

TEST_CASE("06：--help 直接成功且不要求 --sock", "[06][pure][options]") {
    struct Fx {
        std::vector<std::string_view> args = make_args({"--help"});
        doll::app::AiOptions opt;
        doll::app::AiParseResult result;
    };

    auto build_help = [] { return std::make_unique<Fx>(); };
    auto run_parse = [](Fx& fx) {
        fx.result = doll::app::parse_ai_options(fx.args, nullptr, nullptr, fx.opt);
    };
    auto expect_help = [](const Fx& fx) {
        CHECK(fx.result.ok);
        CHECK(fx.result.help);
        CHECK(fx.result.error.empty());
    };

    auto fx = build_help();
    run_parse(*fx);
    expect_help(*fx);
}

TEST_CASE("06：缺 --sock 时报错", "[06][pure][options]") {
    struct Fx {
        std::vector<std::string_view> args = make_args({"--engine", "real"});
        doll::app::AiOptions opt;
        doll::app::AiParseResult result;
    };

    auto build_no_sock = [] { return std::make_unique<Fx>(); };
    auto run_parse = [](Fx& fx) {
        fx.result = doll::app::parse_ai_options(fx.args, nullptr, nullptr, fx.opt);
    };
    auto expect_error = [](const Fx& fx) {
        CHECK(!fx.result.ok);
        CHECK(fx.result.error.find("--sock") != std::string::npos);
    };

    auto fx = build_no_sock();
    run_parse(*fx);
    expect_error(*fx);
}

TEST_CASE("06：--wake 解析 KWS 配置，env 兜底且 CLI 优先", "[06][pure][options]") {
    struct Fx {
        std::vector<std::string_view> args = make_args(
            {"--sock", "s", "--wake", "--kws-dir", "cli-kws", "--kws-keywords", "cli.txt",
             "--kws-threshold", "0.4", "--kws-score", "2.5", "--kws-cooldown-ms", "900"});
        doll::app::AiOptions opt;
        doll::app::AiParseResult result;
    };

    auto build_wake = [] { return std::make_unique<Fx>(); };
    auto run_parse = [](Fx& fx) {
        fx.result = doll::app::parse_ai_options(fx.args, nullptr, nullptr, fx.opt, "1",
                                                "env-kws", "env.txt");
    };
    auto expect_cli_wins = [](const Fx& fx) {
        REQUIRE(fx.result.ok);
        CHECK(fx.opt.wake == doll::app::WakeMode::kReal);
        CHECK(fx.opt.kws_dir == "cli-kws");
        CHECK(fx.opt.kws_keywords == "cli.txt");
        CHECK(fx.opt.kws_threshold == 0.4f);
        CHECK(fx.opt.kws_score == 2.5f);
        CHECK(fx.opt.kws_cooldown_ms == 900u);
    };

    auto fx = build_wake();
    run_parse(*fx);
    expect_cli_wins(*fx);
}

TEST_CASE("06：DOLL_WAKE 为 0/空时不启用唤醒", "[06][pure][options]") {
    struct Fx {
        std::vector<std::string_view> args = make_args({"--sock", "s"});
        doll::app::AiOptions opt;
        doll::app::AiParseResult result;
    };

    auto build_env_zero = [] { return std::make_unique<Fx>(); };
    auto run_parse = [](Fx& fx) {
        fx.result = doll::app::parse_ai_options(fx.args, nullptr, nullptr, fx.opt, "0", nullptr,
                                                nullptr);
    };
    auto expect_disabled = [](const Fx& fx) {
        REQUIRE(fx.result.ok);
        CHECK(fx.opt.wake == doll::app::WakeMode::kOff);
    };

    auto fx = build_env_zero();
    run_parse(*fx);
    expect_disabled(*fx);
}

TEST_CASE("06：DOLL_WAKE=mock 进入脚本 KWS 模式", "[06][pure][options]") {
    struct Fx {
        std::vector<std::string_view> args = make_args({"--sock", "s"});
        doll::app::AiOptions opt;
        doll::app::AiParseResult result;
    };

    auto build_env_mock = [] { return std::make_unique<Fx>(); };
    auto run_parse = [](Fx& fx) {
        fx.result = doll::app::parse_ai_options(fx.args, nullptr, nullptr, fx.opt, "mock", nullptr,
                                                nullptr);
    };
    auto expect_mock = [](const Fx& fx) {
        REQUIRE(fx.result.ok);
        CHECK(fx.opt.wake == doll::app::WakeMode::kMock);
    };

    auto fx = build_env_mock();
    run_parse(*fx);
    expect_mock(*fx);
}

TEST_CASE("06：DOLL_WAKE 非法值报错", "[06][pure][options]") {
    struct Fx {
        std::vector<std::string_view> args = make_args({"--sock", "s"});
        doll::app::AiOptions opt;
        doll::app::AiParseResult result;
    };

    auto build_bad_env = [] { return std::make_unique<Fx>(); };
    auto run_parse = [](Fx& fx) {
        fx.result = doll::app::parse_ai_options(fx.args, nullptr, nullptr, fx.opt, "yes", nullptr,
                                                nullptr);
    };
    auto expect_error = [](const Fx& fx) {
        CHECK(!fx.result.ok);
        CHECK(fx.result.error.find("DOLL_WAKE") != std::string::npos);
    };

    auto fx = build_bad_env();
    run_parse(*fx);
    expect_error(*fx);
}

TEST_CASE("06：--kws-threshold 非法浮点报错", "[06][pure][options]") {
    struct Fx {
        std::vector<std::string_view> args =
            make_args({"--sock", "s", "--kws-threshold", "abc"});
        doll::app::AiOptions opt;
        doll::app::AiParseResult result;
    };

    auto build_bad_float = [] { return std::make_unique<Fx>(); };
    auto run_parse = [](Fx& fx) {
        fx.result = doll::app::parse_ai_options(fx.args, nullptr, nullptr, fx.opt);
    };
    auto expect_error = [](const Fx& fx) {
        CHECK(!fx.result.ok);
        CHECK(fx.result.error.find("--kws-threshold") != std::string::npos);
    };

    auto fx = build_bad_float();
    run_parse(*fx);
    expect_error(*fx);
}

TEST_CASE("06：全量参数与 DOLL_LLM_API_KEY 一同解析", "[06][pure][options]") {
    struct Fx {
        std::vector<std::string_view> args = make_args(
            {"--sock", "s", "--engine", "real", "--asr-dir", "asr", "--asr-type", "transducer",
             "--tts-dir", "tts", "--llm-url", "http://127.0.0.1:8080", "--llm-model", "m",
             "--llm-mock"});
        doll::app::AiOptions opt;
        doll::app::AiParseResult result;
    };

    auto build_full = [] { return std::make_unique<Fx>(); };
    auto run_parse = [](Fx& fx) {
        fx.result = doll::app::parse_ai_options(fx.args, nullptr, "sk-test", fx.opt);
    };
    auto expect_full = [](const Fx& fx) {
        REQUIRE(fx.result.ok);
        CHECK(fx.opt.sock == "s");
        CHECK(fx.opt.engine == "real");
        CHECK(fx.opt.asr_dir == "asr");
        CHECK(fx.opt.asr_type == "transducer");
        CHECK(fx.opt.tts_dir == "tts");
        CHECK(fx.opt.llm_url == "http://127.0.0.1:8080");
        CHECK(fx.opt.llm_model == "m");
        CHECK(fx.opt.llm_api_key == "sk-test");
        CHECK(fx.opt.llm_mock);
    };

    auto fx = build_full();
    run_parse(*fx);
    expect_full(*fx);
}
