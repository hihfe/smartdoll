// 06 装配缝：模型目录 → SherpaAsrConfig / SherpaTtsConfig（不加载模型，纯探测）。
#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>

#include <unistd.h>

#include "sherpa_pick.h"

namespace {

namespace fs = std::filesystem;

// 每个用例独立临时目录，析构清理；文件名固定，保证可复现。
class TempDir {
public:
    TempDir() {
        static int sequence = 0;
        path = fs::temp_directory_path() /
               ("doll-sherpa-pick-" + std::to_string(::getpid()) + "-" +
                std::to_string(sequence++));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    void put(const std::string& name) const {
        const fs::path target = path / name;
        if (target.has_parent_path()) fs::create_directories(target.parent_path());
        std::ofstream(target).put('x');
    }

    fs::path path;
};

std::string basename(const std::string& path) {
    return fs::path(path).filename().string();
}

TEST_CASE("06：sherpa KWS 目录识别 transducer + keywords.txt", "[06][pure][sherpa]") {
    struct Fx {
        TempDir dir;
        doll::app::KwsPick pick;
    };

    auto build_kws = [] {
        auto fx = std::make_unique<Fx>();
        fx->dir.put("encoder-epoch-12-avg-2.int8.onnx");
        fx->dir.put("decoder-epoch-12-avg-2.onnx");
        fx->dir.put("joiner-epoch-12-avg-2.int8.onnx");
        fx->dir.put("tokens.txt");
        fx->dir.put("keywords.txt");
        return fx;
    };
    auto run_pick = [](Fx& fx) { fx.pick = doll::app::pick_kws(fx.dir.path.string(), ""); };
    auto expect_kws = [](const Fx& fx) {
        REQUIRE(fx.pick.error.empty());
        CHECK(basename(fx.pick.cfg.encoder) == "encoder-epoch-12-avg-2.int8.onnx");
        CHECK(basename(fx.pick.cfg.joiner) == "joiner-epoch-12-avg-2.int8.onnx");
        CHECK(basename(fx.pick.cfg.keywords_file) == "keywords.txt");
        CHECK(fx.pick.cfg.keywords_score == 1.0f);
    };

    auto fx = build_kws();
    run_pick(*fx);
    expect_kws(*fx);
}

TEST_CASE("06：sherpa KWS 缺词表时报错", "[06][pure][sherpa]") {
    struct Fx {
        TempDir dir;
        doll::app::KwsPick pick;
    };

    auto build_without_keywords = [] {
        auto fx = std::make_unique<Fx>();
        fx->dir.put("encoder.int8.onnx");
        fx->dir.put("decoder.onnx");
        fx->dir.put("joiner.int8.onnx");
        fx->dir.put("tokens.txt");
        return fx;
    };
    auto run_pick = [](Fx& fx) { fx.pick = doll::app::pick_kws(fx.dir.path.string(), ""); };
    auto expect_error = [](const Fx& fx) {
        CHECK(!fx.pick.error.empty());
        CHECK(fx.pick.error.find("keywords.txt") != std::string::npos);
    };

    auto fx = build_without_keywords();
    run_pick(*fx);
    expect_error(*fx);
}

}  // namespace

TEST_CASE("06：sherpa ASR 自动识别 paraformer 目录", "[06][pure][sherpa]") {
    struct Fx {
        TempDir dir;
        doll::app::AsrPick pick;
    };

    auto build_paraformer = [] {
        auto fx = std::make_unique<Fx>();
        fx->dir.put("model.int8.onnx");
        fx->dir.put("tokens.txt");
        return fx;
    };
    auto run_pick = [](Fx& fx) { fx.pick = doll::app::pick_asr(fx.dir.path.string(), "auto"); };
    auto expect_paraformer = [](const Fx& fx) {
        REQUIRE(fx.pick.error.empty());
        CHECK(fx.pick.cfg.model_type == "paraformer");
        CHECK(basename(fx.pick.cfg.model) == "model.int8.onnx");
        CHECK(!fx.pick.cfg.tokens.empty());
    };

    auto fx = build_paraformer();
    run_pick(*fx);
    expect_paraformer(*fx);
}

TEST_CASE("06：sherpa ASR 自动识别 transducer 目录并优先 int8", "[06][pure][sherpa]") {
    struct Fx {
        TempDir dir;
        doll::app::AsrPick pick;
    };

    auto build_transducer = [] {
        auto fx = std::make_unique<Fx>();
        fx->dir.put("encoder-zzz.int8.onnx");
        fx->dir.put("encoder-aaa.onnx");
        fx->dir.put("decoder.onnx");
        fx->dir.put("joiner.int8.onnx");
        fx->dir.put("tokens.txt");
        return fx;
    };
    auto run_pick = [](Fx& fx) { fx.pick = doll::app::pick_asr(fx.dir.path.string(), "auto"); };
    auto expect_transducer = [](const Fx& fx) {
        REQUIRE(fx.pick.error.empty());
        CHECK(fx.pick.cfg.model_type == "transducer");
        // int8 优先于字典序更靠前的 fp32
        CHECK(basename(fx.pick.cfg.encoder) == "encoder-zzz.int8.onnx");
        CHECK(basename(fx.pick.cfg.decoder) == "decoder.onnx");
        CHECK(basename(fx.pick.cfg.joiner) == "joiner.int8.onnx");
        CHECK(fx.pick.cfg.model.empty());
    };

    auto fx = build_transducer();
    run_pick(*fx);
    expect_transducer(*fx);
}

TEST_CASE("06：sherpa ASR 空目录报错且不返回半成品配置", "[06][pure][sherpa]") {
    struct Fx {
        TempDir dir;
        doll::app::AsrPick pick;
    };

    auto build_empty = [] { return std::make_unique<Fx>(); };
    auto run_pick = [](Fx& fx) { fx.pick = doll::app::pick_asr(fx.dir.path.string(), "auto"); };
    auto expect_error = [](const Fx& fx) {
        CHECK(!fx.pick.error.empty());
        CHECK(fx.pick.cfg.model_type.empty());
        CHECK(fx.pick.cfg.model.empty());
    };

    auto fx = build_empty();
    run_pick(*fx);
    expect_error(*fx);
}

TEST_CASE("06：sherpa ASR 强制 transducer 缺件时点名缺失文件", "[06][pure][sherpa]") {
    struct Fx {
        TempDir dir;
        doll::app::AsrPick pick;
    };

    auto build_paraformer_only = [] {
        auto fx = std::make_unique<Fx>();
        fx->dir.put("model.int8.onnx");
        fx->dir.put("tokens.txt");
        return fx;
    };
    auto run_pick = [](Fx& fx) { fx.pick = doll::app::pick_asr(fx.dir.path.string(), "transducer"); };
    auto expect_missing_files = [](const Fx& fx) {
        REQUIRE(!fx.pick.error.empty());
        CHECK(fx.pick.error.find("encoder") != std::string::npos);
    };

    auto fx = build_paraformer_only();
    run_pick(*fx);
    expect_missing_files(*fx);
}

TEST_CASE("06：sherpa ASR 未知模型族直接报错", "[06][pure][sherpa]") {
    struct Fx {
        TempDir dir;
        doll::app::AsrPick pick;
    };

    auto build_any = [] {
        auto fx = std::make_unique<Fx>();
        fx->dir.put("model.int8.onnx");
        fx->dir.put("tokens.txt");
        return fx;
    };
    auto run_pick = [](Fx& fx) { fx.pick = doll::app::pick_asr(fx.dir.path.string(), "whisper"); };
    auto expect_unknown_type = [](const Fx& fx) {
        REQUIRE(!fx.pick.error.empty());
        CHECK(fx.pick.error.find("未知") != std::string::npos);
    };

    auto fx = build_any();
    run_pick(*fx);
    expect_unknown_type(*fx);
}

TEST_CASE("06：sherpa TTS 同一 aishell3 目录优先 int8", "[06][pure][sherpa]") {
    struct Fx {
        TempDir dir;
        doll::app::TtsPick pick;
    };

    auto build_aishell3 = [] {
        auto fx = std::make_unique<Fx>();
        fx->dir.put("vits-aishell3-zzz.int8.onnx");
        fx->dir.put("vits-aishell3-aaa.onnx");
        fx->dir.put("tokens.txt");
        fx->dir.put("lexicon.txt");
        return fx;
    };
    auto run_pick = [](Fx& fx) { fx.pick = doll::app::pick_tts(fx.dir.path.string()); };
    auto expect_int8 = [](const Fx& fx) {
        REQUIRE(fx.pick.error.empty());
        // int8 优先于字典序更靠前的 fp32
        CHECK(basename(fx.pick.cfg.model) == "vits-aishell3-zzz.int8.onnx");
        CHECK(!fx.pick.cfg.lexicon.empty());
        CHECK(fx.pick.cfg.dict_dir.empty());
    };

    auto fx = build_aishell3();
    run_pick(*fx);
    expect_int8(*fx);
}

TEST_CASE("06：sherpa TTS fanchen 目录带 jieba 词典", "[06][pure][sherpa]") {
    struct Fx {
        TempDir dir;
        doll::app::TtsPick pick;
    };

    auto build_fanchen = [] {
        auto fx = std::make_unique<Fx>();
        fx->dir.put("vits-zh-hf-fanchen-C.onnx");
        fx->dir.put("tokens.txt");
        fx->dir.put("lexicon.txt");
        fx->dir.put("dict/jieba.dict.utf8");
        return fx;
    };
    auto run_pick = [](Fx& fx) { fx.pick = doll::app::pick_tts(fx.dir.path.string()); };
    auto expect_fanchen = [](const Fx& fx) {
        REQUIRE(fx.pick.error.empty());
        CHECK(basename(fx.pick.cfg.model) == "vits-zh-hf-fanchen-C.onnx");
        CHECK(fx.pick.cfg.dict_dir.find("dict") != std::string::npos);
        CHECK(fx.pick.cfg.data_dir.empty());
    };

    auto fx = build_fanchen();
    run_pick(*fx);
    expect_fanchen(*fx);
}

TEST_CASE("06：sherpa TTS 识别 Piper 中文 int8 目录", "[06][pure][sherpa]") {
    struct Fx {
        TempDir dir;
        doll::app::TtsPick pick;
    };

    auto build_piper = [] {
        auto fx = std::make_unique<Fx>();
        fx->dir.put("zh_CN-xiao_ya-medium.onnx");
        fx->dir.put("tokens.txt");
        fx->dir.put("lexicon.txt");
        return fx;
    };
    auto run_pick = [](Fx& fx) { fx.pick = doll::app::pick_tts(fx.dir.path.string()); };
    auto expect_piper = [](const Fx& fx) {
        REQUIRE(fx.pick.error.empty());
        CHECK(fx.pick.cfg.model_type == "vits");
        CHECK(basename(fx.pick.cfg.model) == "zh_CN-xiao_ya-medium.onnx");
        CHECK(!fx.pick.cfg.lexicon.empty());
        CHECK(fx.pick.cfg.dict_dir.empty());
    };

    auto fx = build_piper();
    run_pick(*fx);
    expect_piper(*fx);
}

TEST_CASE("06：sherpa TTS 识别 Matcha 目录并优先 int8", "[06][pure][sherpa]") {
    struct Fx {
        TempDir dir;
        doll::app::TtsPick pick;
    };

    auto build_matcha = [] {
        auto fx = std::make_unique<Fx>();
        fx->dir.put("model.int8.onnx");
        fx->dir.put("vocoder.int8.onnx");
        fx->dir.put("tokens.txt");
        fx->dir.put("lexicon.txt");
        fx->dir.put("dict/jieba.dict.utf8");
        return fx;
    };
    auto run_pick = [](Fx& fx) { fx.pick = doll::app::pick_tts(fx.dir.path.string()); };
    auto expect_matcha = [](const Fx& fx) {
        REQUIRE(fx.pick.error.empty());
        CHECK(fx.pick.cfg.model_type == "matcha");
        CHECK(basename(fx.pick.cfg.acoustic_model) == "model.int8.onnx");
        CHECK(basename(fx.pick.cfg.vocoder) == "vocoder.int8.onnx");
        CHECK(fx.pick.cfg.model.empty());
        CHECK(!fx.pick.cfg.dict_dir.empty());
    };

    auto fx = build_matcha();
    run_pick(*fx);
    expect_matcha(*fx);
}

TEST_CASE("06：sherpa TTS 空目录报错", "[06][pure][sherpa]") {
    struct Fx {
        TempDir dir;
        doll::app::TtsPick pick;
    };

    auto build_empty = [] { return std::make_unique<Fx>(); };
    auto run_pick = [](Fx& fx) { fx.pick = doll::app::pick_tts(fx.dir.path.string()); };
    auto expect_error = [](const Fx& fx) {
        CHECK(!fx.pick.error.empty());
        CHECK(fx.pick.cfg.model.empty());
    };

    auto fx = build_empty();
    run_pick(*fx);
    expect_error(*fx);
}
