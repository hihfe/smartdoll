// 06 纯函数 / 账本 / 生命周期单测（白盒：ai_internal.h）：
// 前端归一化与 VAD、sequence 对账、LLM 组装与流解析、TTS 出块与事件构造、
// 任务账本发号/销账/并发、门面 live 准入。
// 全部用例为 Arrange-Act-Assert 三段式，每段一个具名函数（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <any>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "ai.h"
#include "ai_internal.h"

namespace {



constexpr uint32_t kStressSeed = 20261130;
constexpr int      kProducerCount = 64;
constexpr int      kTasksPerProducer = 1000;
constexpr int      kRaceTaskCount = 10'000;
constexpr int      kRaceThreadsPerSide = 64;

VoiceMeta meta16(uint32_t rate = 16000, uint16_t channels = 1) {
    VoiceMeta meta{};
    meta.sample_rate = rate;
    meta.channels = channels;
    meta.bits_per_sample = 16;
    meta.sequence = 0;
    meta.is_final = 0;
    return meta;
}

std::vector<uint8_t> pcm16(std::initializer_list<int16_t> samples) {
    std::vector<uint8_t> out;
    out.reserve(samples.size() * 2);
    for (int16_t sample : samples) {
        out.push_back(uint8_t(uint16_t(sample) & 0xff));
        out.push_back(uint8_t(uint16_t(sample) >> 8));
    }
    return out;
}

std::vector<uint8_t> pcm16_constant(size_t samples, int16_t value) {
    std::vector<uint8_t> out;
    out.reserve(samples * 2);
    for (size_t i = 0; i < samples; ++i) {
        out.push_back(uint8_t(uint16_t(value) & 0xff));
        out.push_back(uint8_t(uint16_t(value) >> 8));
    }
    return out;
}

std::span<const std::byte> as_bytes(const std::vector<uint8_t>& pcm) {
    return std::span<const std::byte>(reinterpret_cast<const std::byte*>(pcm.data()), pcm.size());
}

std::vector<std::byte> bytes_of(std::initializer_list<uint8_t> values) {
    std::vector<std::byte> out;
    out.reserve(values.size());
    for (uint8_t value : values) out.push_back(std::byte{value});
    return out;
}

int16_t sample_at(std::span<const uint8_t> pcm, size_t index) {
    int16_t value = 0;
    std::memcpy(&value, pcm.data() + index * 2, sizeof(value));
    return value;
}

ai::SpeechState make_state(uint8_t seg_mode, AudioFormat fmt = AudioFormat{16000, 1, 16, 160}) {
    ai::SpeechState state;
    state.spec.src = 7;
    state.spec.fmt = fmt;
    state.spec.seg_mode = seg_mode;
    state.events = 42;
    return state;
}

struct DummyAsr : AsrEngine {
    std::expected<AsrDecoded, int32_t> decode(std::span<const std::byte>,
                                                  const AudioFormat&) override {
        return AsrDecoded{"dummy", 0.5f};
    }
};

struct DummyTts : TtsEngine {
    AudioFormat format() const override { return AudioFormat{16000, 1, 16, 0}; }
    std::expected<void, int32_t> synthesize(std::string_view, const TtsSpec&,
                                            const TtsBlockSink&) override {
        return {};
    }
};

struct AiFacadeFixture {
    DispatcherPtr d = disp::create();
    TimerPtr      t = tmr::create(*d);
    IpcPtr        ip = ipc::create(*d, *t);
    std::shared_ptr<DummyAsr> asr = std::make_shared<DummyAsr>();
    std::shared_ptr<DummyTts> tts = std::make_shared<DummyTts>();
    ai::AiPtr     ai;

    AiFacadeFixture() {
        AiDeps deps;
        deps.asr = asr;
        deps.tts = tts;
        deps.llm_endpoint.addr = "test";   // 事件注入模式
        ai = ai::create(*d, *t, *ip, std::move(deps));
    }
    ~AiFacadeFixture() {
        ai::stop(*ai);
        ai.reset();
        ipc::stop(*ip);
        tmr::stop(*t);
        disp::stop(*d);
    }
};

AsrSpec make_asr_spec(uint32_t src = 7) {
    return AsrSpec{src, AudioFormat{16000, 1, 16, 160}, kSegUpstream, "zh"};
}

TtsSpec make_tts_spec(uint32_t route = 3) {
    return TtsSpec{route, AudioFormat{16000, 1, 16, 160}, "default"};
}

LlmRequest make_llm_request() {
    return LlmRequest{R"({"role":"user","content":"hi"})", R"({"temperature":0.2})"};
}

}  // namespace

TEST_CASE("06：normalize 目标格式同形时逐字节透传", "[06][pure]") {
    struct Fx {
        VoiceMeta meta = meta16();
        std::vector<uint8_t> input = pcm16({100, -200, 30000});
        std::expected<std::vector<uint8_t>, int32_t> output;
    };

    auto build_identity_input = [] {
        return std::make_unique<Fx>();
    };
    auto run_normalize_to_same_format = [](Fx& fx) {
        fx.output = ai::normalize(as_bytes(fx.input), fx.meta, ai::kModelAudioFormat);
    };
    auto expect_bytes_passthrough = [](const Fx& fx) {
        REQUIRE(fx.output.has_value());
        REQUIRE(*fx.output == fx.input);
    };

    auto fx = build_identity_input();
    run_normalize_to_same_format(*fx);
    expect_bytes_passthrough(*fx);
}

TEST_CASE("06：normalize 双声道下混为单声道（逐帧取均值）", "[06][pure]") {
    struct Fx {
        VoiceMeta meta = meta16(16000, 2);
        std::vector<uint8_t> input = pcm16({1000, 3000, -1000, -3000});
        std::expected<std::vector<uint8_t>, int32_t> output;
    };

    auto build_stereo_input = [] {
        return std::make_unique<Fx>();
    };
    auto run_normalize_stereo_to_mono = [](Fx& fx) {
        fx.output = ai::normalize(as_bytes(fx.input), fx.meta, ai::kModelAudioFormat);
    };
    auto expect_downmixed_samples = [](const Fx& fx) {
        REQUIRE(fx.output.has_value());
        REQUIRE(fx.output->size() == 4);
        REQUIRE(sample_at(*fx.output, 0) == 2000);
        REQUIRE(sample_at(*fx.output, 1) == -2000);
    };

    auto fx = build_stereo_input();
    run_normalize_stereo_to_mono(*fx);
    expect_downmixed_samples(*fx);
}

TEST_CASE("06：normalize 48k→16k 重采样后采样点数按比例收缩", "[06][pure]") {
    struct Fx {
        VoiceMeta meta = meta16(48000);
        std::vector<uint8_t> input = pcm16_constant(48, 8000);
        std::expected<std::vector<uint8_t>, int32_t> output;
    };

    auto build_48k_input = [] {
        return std::make_unique<Fx>();
    };
    auto run_resample_to_16k = [](Fx& fx) {
        fx.output = ai::normalize(as_bytes(fx.input), fx.meta, ai::kModelAudioFormat);
    };
    auto expect_one_third_samples = [](const Fx& fx) {
        REQUIRE(fx.output.has_value());
        REQUIRE(fx.output->size() == 32);
        for (size_t i = 0; i < 16; ++i) REQUIRE(sample_at(*fx.output, i) == 8000);
    };

    auto fx = build_48k_input();
    run_resample_to_16k(*fx);
    expect_one_third_samples(*fx);
}

TEST_CASE("06：normalize 8bit 无符号归一为 16bit 有符号", "[06][pure]") {
    struct Fx {
        VoiceMeta meta = meta16(16000, 1);
        std::vector<uint8_t> input{128, 255};
        std::expected<std::vector<uint8_t>, int32_t> output;
    };

    auto build_8bit_input = [] {
        auto fx = std::make_unique<Fx>();
        fx->meta.bits_per_sample = 8;
        return fx;
    };
    auto run_normalize_8bit = [](Fx& fx) {
        fx.output = ai::normalize(as_bytes(fx.input), fx.meta, ai::kModelAudioFormat);
    };
    auto expect_signed_16bit = [](const Fx& fx) {
        REQUIRE(fx.output.has_value());
        REQUIRE(fx.output->size() == 4);
        REQUIRE(sample_at(*fx.output, 0) == 0);
        REQUIRE(sample_at(*fx.output, 1) == 32512);
    };

    auto fx = build_8bit_input();
    run_normalize_8bit(*fx);
    expect_signed_16bit(*fx);
}

TEST_CASE("06：normalize 不支持的位深返回 kEngine 不抛异常", "[06][pure]") {
    struct Fx {
        VoiceMeta meta = meta16();
        std::vector<uint8_t> input{1, 2, 3};
        std::expected<std::vector<uint8_t>, int32_t> output;
    };

    auto build_24bit_input = [] {
        auto fx = std::make_unique<Fx>();
        fx->meta.bits_per_sample = 24;
        return fx;
    };
    auto run_normalize_24bit = [](Fx& fx) {
        fx.output = ai::normalize(as_bytes(fx.input), fx.meta, ai::kModelAudioFormat);
    };
    auto expect_engine_error = [](const Fx& fx) {
        REQUIRE_FALSE(fx.output.has_value());
        REQUIRE(fx.output.error() == int32_t(AiErr::kEngine));
    };

    auto fx = build_24bit_input();
    run_normalize_24bit(*fx);
    expect_engine_error(*fx);
}

TEST_CASE("06：normalize 空输入返回空 PCM 而不报错", "[06][pure]") {
    struct Fx {
        VoiceMeta meta = meta16();
        std::vector<uint8_t> input;
        std::expected<std::vector<uint8_t>, int32_t> output;
    };

    auto build_empty_input = [] {
        return std::make_unique<Fx>();
    };
    auto run_normalize_empty = [](Fx& fx) {
        fx.output = ai::normalize(as_bytes(fx.input), fx.meta, ai::kModelAudioFormat);
    };
    auto expect_empty_output = [](const Fx& fx) {
        REQUIRE(fx.output.has_value());
        REQUIRE(fx.output->empty());
    };

    auto fx = build_empty_input();
    run_normalize_empty(*fx);
    expect_empty_output(*fx);
}

TEST_CASE("06：normalize 16k→48k 重采样后采样点数按比例扩张", "[06][pure]") {
    struct Fx {
        VoiceMeta meta = meta16(16000);
        std::vector<uint8_t> input = pcm16_constant(16, 8000);
        std::expected<std::vector<uint8_t>, int32_t> output;
    };

    auto build_16k_input = [] {
        return std::make_unique<Fx>();
    };
    auto run_resample_to_48k = [](Fx& fx) {
        fx.output = ai::normalize(as_bytes(fx.input), fx.meta, AudioFormat{48000, 1, 16, 0});
    };
    auto expect_triple_samples = [](const Fx& fx) {
        REQUIRE(fx.output.has_value());
        REQUIRE(fx.output->size() == 96);
        for (size_t i = 0; i < 48; ++i) REQUIRE(sample_at(*fx.output, i) == 8000);
    };

    auto fx = build_16k_input();
    run_resample_to_48k(*fx);
    expect_triple_samples(*fx);
}

TEST_CASE("06：normalize 采样率为 0 返回 kEngine", "[06][pure]") {
    struct Fx {
        VoiceMeta meta = meta16();
        std::vector<uint8_t> input = pcm16({1});
        std::expected<std::vector<uint8_t>, int32_t> output;
    };

    auto build_zero_rate_input = [] {
        auto fx = std::make_unique<Fx>();
        fx->meta.sample_rate = 0;
        return fx;
    };
    auto run_normalize_zero_rate = [](Fx& fx) {
        fx.output = ai::normalize(as_bytes(fx.input), fx.meta, ai::kModelAudioFormat);
    };
    auto expect_engine_error = [](const Fx& fx) {
        REQUIRE_FALSE(fx.output.has_value());
        REQUIRE(fx.output.error() == int32_t(AiErr::kEngine));
    };

    auto fx = build_zero_rate_input();
    run_normalize_zero_rate(*fx);
    expect_engine_error(*fx);
}

TEST_CASE("06：enhance 增强桩位恒等透传（AEC/AGC/降噪一期不实现）", "[06][pure]") {
    struct Fx {
        std::vector<uint8_t> input{0, 1, 2, 3, 250};
        std::vector<uint8_t> output;
    };

    auto build_enhance_input = [] {
        return std::make_unique<Fx>();
    };
    auto run_enhance = [](Fx& fx) {
        fx.output = ai::enhance(fx.input);
    };
    auto expect_identity = [](const Fx& fx) {
        REQUIRE(fx.output == fx.input);
    };

    auto fx = build_enhance_input();
    run_enhance(*fx);
    expect_identity(*fx);
}

TEST_CASE("06：TTS 文本清洗丢弃 emoji 并保留中文标点", "[06][pure]") {
    struct Fx {
        std::string input;
        std::string output;
    };

    auto build_mixed_text = [] {
        auto fx = std::make_unique<Fx>();
        fx->input = "你好，小希！😊";
        return fx;
    };
    auto run_sanitize = [](Fx& fx) {
        fx.output = ai::sanitize_tts_text(fx.input);
    };
    auto expect_emoji_dropped = [](const Fx& fx) {
        REQUIRE(fx.output == "你好，小希！");
    };

    auto fx = build_mixed_text();
    run_sanitize(*fx);
    expect_emoji_dropped(*fx);
}

TEST_CASE("06：TTS 文本清洗把换行与连续空白折叠为单空格", "[06][pure]") {
    struct Fx {
        std::string input;
        std::string output;
    };

    auto build_wrapped_text = [] {
        auto fx = std::make_unique<Fx>();
        fx->input = "你好\n\n 世界\t！";
        return fx;
    };
    auto run_sanitize = [](Fx& fx) {
        fx.output = ai::sanitize_tts_text(fx.input);
    };
    auto expect_single_space = [](const Fx& fx) {
        REQUIRE(fx.output == "你好 世界 ！");
    };

    auto fx = build_wrapped_text();
    run_sanitize(*fx);
    expect_single_space(*fx);
}

TEST_CASE("06：TTS 文本清洗只剩不可发音字符时返回空串", "[06][pure]") {
    struct Fx {
        std::string input;
        std::string output;
    };

    auto build_emoji_only = [] {
        auto fx = std::make_unique<Fx>();
        fx->input = "😊🎉🚀";
        return fx;
    };
    auto run_sanitize = [](Fx& fx) {
        fx.output = ai::sanitize_tts_text(fx.input);
    };
    auto expect_empty = [](const Fx& fx) {
        REQUIRE(fx.output.empty());
    };

    auto fx = build_emoji_only();
    run_sanitize(*fx);
    expect_empty(*fx);
}

TEST_CASE("06：上游切句模式首块即语音开始，且不因静音自切", "[06][pure]") {
    struct Fx {
        ai::SpeechState state = make_state(kSegUpstream);
        std::vector<uint8_t> voiced = pcm16_constant(160, 1000);
        std::vector<uint8_t> silence = pcm16_constant(160, 0);
        uint32_t first = 0;
        uint32_t second = 0;
    };

    auto build_upstream_state = [] {
        return std::make_unique<Fx>();
    };
    auto run_feed_voiced_then_silence = [](Fx& fx) {
        fx.first = ai::vad_step(fx.state, fx.voiced, false);
        fx.second = ai::vad_step(fx.state, fx.silence, false);
    };
    auto expect_begin_then_no_change = [](const Fx& fx) {
        REQUIRE(fx.first == 1);
        REQUIRE(fx.second == 0);
        REQUIRE(fx.state.in_speech);
    };

    auto fx = build_upstream_state();
    run_feed_voiced_then_silence(*fx);
    expect_begin_then_no_change(*fx);
}

TEST_CASE("06：上游切句模式收到 is_final 才产整句边界", "[06][pure]") {
    struct Fx {
        ai::SpeechState state = make_state(kSegUpstream);
        std::vector<uint8_t> block = pcm16_constant(160, 1000);
        uint32_t boundary = 0;
    };

    auto build_active_upstream_state = [] {
        auto fx = std::make_unique<Fx>();
        fx->state.in_speech = true;
        return fx;
    };
    auto run_feed_final_block = [](Fx& fx) {
        fx.boundary = ai::vad_step(fx.state, fx.block, true);
    };
    auto expect_segment_end = [](const Fx& fx) {
        REQUIRE(fx.boundary == 2);
        REQUIRE_FALSE(fx.state.in_speech);
    };

    auto fx = build_active_upstream_state();
    run_feed_final_block(*fx);
    expect_segment_end(*fx);
}

TEST_CASE("06：VAD 模式句前静音不开始，首次有声才置为语音开始", "[06][pure]") {
    struct Fx {
        ai::SpeechState state = make_state(kSegVad);
        std::vector<uint8_t> silence = pcm16_constant(160, 0);
        std::vector<uint8_t> voiced = pcm16_constant(160, 2000);
        uint32_t before_speech = 1;   // 初值故意非 0：Act 没跑到就过不了断言
        uint32_t at_speech = 0;
    };

    auto build_vad_state = [] {
        return std::make_unique<Fx>();
    };
    auto run_silence_then_voice = [](Fx& fx) {
        fx.before_speech = ai::vad_step(fx.state, fx.silence, false);
        fx.at_speech = ai::vad_step(fx.state, fx.voiced, false);
    };
    auto expect_begin_only_on_voice = [](const Fx& fx) {
        REQUIRE(fx.before_speech == 0);
        REQUIRE(fx.at_speech == 1);
        REQUIRE(fx.state.in_speech);
    };

    auto fx = build_vad_state();
    run_silence_then_voice(*fx);
    expect_begin_only_on_voice(*fx);
}

TEST_CASE("06：VAD 尾静音满 300ms 才切句（N-1 拍不切，N 拍切）", "[06][pure]") {
    struct Fx {
        ai::SpeechState state = make_state(kSegVad);
        std::vector<uint8_t> voiced = pcm16_constant(160, 2000);
        std::vector<uint8_t> silence = pcm16_constant(160, 0);   // 160 帧 @16k = 10ms
        uint32_t before_threshold = 2;
        uint32_t at_threshold = 0;
    };

    constexpr uint32_t kSilenceBlocksBeforeCut = 29;   // 29 × 10ms = 290ms

    auto build_vad_mid_speech = [] {
        auto fx = std::make_unique<Fx>();
        ai::vad_step(fx->state, fx->voiced, false);
        return fx;
    };
    auto run_feed_silence_until_boundary = [](Fx& fx) {
        for (uint32_t i = 0; i < kSilenceBlocksBeforeCut; ++i)
            fx.before_threshold = ai::vad_step(fx.state, fx.silence, false);
        fx.at_threshold = ai::vad_step(fx.state, fx.silence, false);
    };
    auto expect_cut_at_threshold = [](const Fx& fx) {
        REQUIRE(fx.before_threshold == 0);
        REQUIRE(fx.at_threshold == 2);
        REQUIRE_FALSE(fx.state.in_speech);
    };

    auto fx = build_vad_mid_speech();
    run_feed_silence_until_boundary(*fx);
    expect_cut_at_threshold(*fx);
}

TEST_CASE("06：VAD 中途重新有声会清空尾静音累计，需重新满 300ms 才切句", "[06][pure]") {
    struct Fx {
        ai::SpeechState state = make_state(kSegVad);
        std::vector<uint8_t> voiced = pcm16_constant(160, 2000);
        std::vector<uint8_t> silence = pcm16_constant(160, 0);
        uint32_t resumed = 1;          // 初值故意非 0：Act 没跑到就过不了断言
        uint32_t before_cut = 2;
        uint32_t at_cut = 0;
        uint64_t silence_before_resume = 0;
        uint64_t silence_after_resume = 1;
    };

    constexpr uint32_t kSilenceBlocksBeforeResume = 10;   // 100ms
    constexpr uint32_t kSilenceBlocksAfterResume = 29;    // 290ms

    auto build_resumed_state = [] {
        auto fx = std::make_unique<Fx>();
        ai::vad_step(fx->state, fx->voiced, false);
        for (uint32_t i = 0; i < kSilenceBlocksBeforeResume; ++i)
            ai::vad_step(fx->state, fx->silence, false);
        return fx;
    };
    auto run_resume_then_full_silence = [](Fx& fx) {
        fx.silence_before_resume = fx.state.silence_ns;
        fx.resumed = ai::vad_step(fx.state, fx.voiced, false);
        fx.silence_after_resume = fx.state.silence_ns;
        for (uint32_t i = 0; i < kSilenceBlocksAfterResume; ++i)
            fx.before_cut = ai::vad_step(fx.state, fx.silence, false);
        fx.at_cut = ai::vad_step(fx.state, fx.silence, false);
    };
    auto expect_silence_restarted = [](const Fx& fx) {
        REQUIRE(fx.silence_before_resume == 100'000'000);
        REQUIRE(fx.resumed == 0);
        REQUIRE(fx.silence_after_resume == 0);
        REQUIRE(fx.before_cut == 0);
        REQUIRE(fx.at_cut == 2);
        REQUIRE_FALSE(fx.state.in_speech);
    };

    auto fx = build_resumed_state();
    run_resume_then_full_silence(*fx);
    expect_silence_restarted(*fx);
}

TEST_CASE("06：整句缓冲到上限仍接收，超一拍即强制切句", "[06][pure]") {
    struct Fx {
        ai::SpeechState state = make_state(kSegUpstream);
        std::vector<uint8_t> at_limit = pcm16_constant(ai::kSegMaxPcmBytes / 2, 1000);
        std::vector<uint8_t> over_limit = pcm16({1, 2});
        uint32_t at_limit_result = 0;
        uint32_t over_limit_result = 0;
        size_t buffered_after = 0;
    };

    auto build_limit_segment = [] {
        return std::make_unique<Fx>();
    };
    auto run_feed_limit_then_extra = [](Fx& fx) {
        fx.at_limit_result = ai::vad_step(fx.state, fx.at_limit, false);
        fx.over_limit_result = ai::vad_step(fx.state, fx.over_limit, false);
        fx.buffered_after = fx.state.seg_buf.size();
    };
    auto expect_force_cut_without_append = [](const Fx& fx) {
        REQUIRE(fx.at_limit_result == 1);
        REQUIRE(fx.over_limit_result == 3);
        REQUIRE(fx.buffered_after == ai::kSegMaxPcmBytes);
    };

    auto fx = build_limit_segment();
    run_feed_limit_then_extra(*fx);
    expect_force_cut_without_append(*fx);
}

TEST_CASE("06：sequence 连续块正常接收并推进对账位", "[06][pure]") {
    struct Fx {
        ai::SpeechState state = make_state(kSegUpstream);
        bool first = false;
        bool second = false;
        uint64_t expect_after = 0;
    };

    auto build_sequence_state = [] {
        return std::make_unique<Fx>();
    };
    auto run_accept_two_contiguous_blocks = [](Fx& fx) {
        fx.first = ai::accept_sequence(fx.state, 0);
        fx.second = ai::accept_sequence(fx.state, 1);
        fx.expect_after = fx.state.expect_seq;
    };
    auto expect_contiguous_accepted = [](const Fx& fx) {
        REQUIRE(fx.first);
        REQUIRE(fx.second);
        REQUIRE(fx.expect_after == 2);
        REQUIRE(fx.state.lost == 0);
    };

    auto fx = build_sequence_state();
    run_accept_two_contiguous_blocks(*fx);
    expect_contiguous_accepted(*fx);
}

TEST_CASE("06：sequence 跳号作废在攒整句并计丢块", "[06][pure]") {
    struct Fx {
        ai::SpeechState state = make_state(kSegUpstream);
        std::vector<uint8_t> buffered = pcm16_constant(32, 1000);
        bool accepted = true;   // 初值 true：Act 没跑到就过不了断言
        size_t buffered_after = 1;
        uint64_t expect_after = 0;
        uint64_t lost_after = 0;
    };

    auto build_jump_state = [] {
        auto fx = std::make_unique<Fx>();
        fx->state.seg_buf = fx->buffered;
        return fx;
    };
    auto run_jump_from_zero_to_two = [](Fx& fx) {
        fx.accepted = ai::accept_sequence(fx.state, 2);
        fx.buffered_after = fx.state.seg_buf.size();
        fx.expect_after = fx.state.expect_seq;
        fx.lost_after = fx.state.lost;
    };
    auto expect_segment_voided = [](const Fx& fx) {
        REQUIRE_FALSE(fx.accepted);
        REQUIRE(fx.buffered_after == 0);
        REQUIRE(fx.expect_after == 3);
        REQUIRE(fx.lost_after == 1);
    };

    auto fx = build_jump_state();
    run_jump_from_zero_to_two(*fx);
    expect_segment_voided(*fx);
}

TEST_CASE("06：encode_llm_request 把 messages/options 组装成流式报文", "[06][pure]") {
    struct Fx {
        LlmRequest request = make_llm_request();
        std::expected<std::string, int32_t> body;
    };

    auto build_request_case = [] {
        return std::make_unique<Fx>();
    };
    auto run_encode = [](Fx& fx) {
        fx.body = ai::encode_llm_request(fx.request, 0, "");
    };
    auto expect_openai_shape = [](const Fx& fx) {
        REQUIRE(fx.body.has_value());
        REQUIRE(fx.body->find(R"("messages":{"content":"hi","role":"user"})") !=
                std::string::npos);
        REQUIRE(fx.body->find(R"("stream":true)") != std::string::npos);
        REQUIRE(fx.body->find(R"("options":{"temperature":0.2})") != std::string::npos);
        REQUIRE(fx.body->find(R"("model")") == std::string::npos);   // 空 model 不注入
    };

    auto fx = build_request_case();
    run_encode(*fx);
    expect_openai_shape(*fx);
}

TEST_CASE("06：encode_llm_request 注入 model 方言字段", "[06][pure]") {
    struct Fx {
        LlmRequest request = make_llm_request();
        std::expected<std::string, int32_t> body;
    };

    auto build_model_case = [] { return std::make_unique<Fx>(); };
    auto run_encode_model = [](Fx& fx) {
        fx.body = ai::encode_llm_request(fx.request, 0, "gpt-4o-mini");
    };
    auto expect_model_field = [](const Fx& fx) {
        REQUIRE(fx.body.has_value());
        REQUIRE(fx.body->find(R"("model":"gpt-4o-mini")") != std::string::npos);
    };

    auto fx = build_model_case();
    run_encode_model(*fx);
    expect_model_field(*fx);
}

TEST_CASE("06：feed_done_scan 跨段识别 [DONE] 并清空尾缓冲", "[06][pure]") {
    struct Fx {
        std::string tail;
        bool first = true;    // 初值与期望（false）相反
        bool second = false;  // 初值 false：Act 没跑到就过不了断言
        std::string leftover = "x";
    };

    auto build_done_scan = [] { return std::make_unique<Fx>(); };
    auto run_split_done = [](Fx& fx) {
        fx.first = ai::feed_done_scan(fx.tail, "data: {\"x\":1}\n\ndata: [DO");
        fx.second = ai::feed_done_scan(fx.tail, "NE]\n");
        fx.leftover = fx.tail;
    };
    auto expect_done_detected = [](const Fx& fx) {
        REQUIRE_FALSE(fx.first);
        REQUIRE(fx.second);
        REQUIRE(fx.leftover.empty());
    };

    auto fx = build_done_scan();
    run_split_done(*fx);
    expect_done_detected(*fx);
}

TEST_CASE("06：is_net_peer_down 识别 hub 的 net 断连控制消息", "[06][pure]") {
    struct Fx {
        bool net_down = false;
        bool other_role = true;
        bool bad = true;
    };

    auto build_peer_down_cases = [] { return std::make_unique<Fx>(); };
    auto run_parse_peer_down = [](Fx& fx) {
        fx.net_down = ai::is_net_peer_down(R"({"op":"peer_down","role":"net"})");
        fx.other_role = ai::is_net_peer_down(R"({"op":"peer_down","role":"ai"})");
        fx.bad = ai::is_net_peer_down("{");
    };
    auto expect_only_net_down = [](const Fx& fx) {
        REQUIRE(fx.net_down);
        REQUIRE_FALSE(fx.other_role);
        REQUIRE_FALSE(fx.bad);
    };

    auto fx = build_peer_down_cases();
    run_parse_peer_down(*fx);
    expect_only_net_down(*fx);
}

TEST_CASE("06：encode_llm_request 非法 messages JSON 返回 kBadStream", "[06][pure]") {
    struct Fx {
        LlmRequest request{"{oops", R"({"temperature":0.2})"};
        std::expected<std::string, int32_t> body;
    };

    auto build_bad_request = [] {
        return std::make_unique<Fx>();
    };
    auto run_encode_bad = [](Fx& fx) {
        fx.body = ai::encode_llm_request(fx.request, 0, "");
    };
    auto expect_bad_stream = [](const Fx& fx) {
        REQUIRE_FALSE(fx.body.has_value());
        REQUIRE(fx.body.error() == int32_t(AiErr::kBadStream));
    };

    auto fx = build_bad_request();
    run_encode_bad(*fx);
    expect_bad_stream(*fx);
}

TEST_CASE("06：decode_llm_chunk 半行跨 chunk 缓冲，凑齐才产增量", "[06][pure]") {
    struct Fx {
        ai::LlmParseState state;
        std::expected<std::vector<LlmDelta>, int32_t> first_result;
        std::expected<std::vector<LlmDelta>, int32_t> second_result;
    };

    auto build_partial_line = [] {
        return std::make_unique<Fx>();
    };
    auto run_split_one_sse_line = [](Fx& fx) {
        fx.first_result = ai::decode_llm_chunk(
            fx.state, R"json(data: {"choices":[{"delta":{"content":"He)json");
        fx.second_result = ai::decode_llm_chunk(fx.state, "llo\"}}]}\n");
    };
    auto expect_one_delta_after_completion = [](const Fx& fx) {
        REQUIRE(fx.first_result.has_value());
        REQUIRE(fx.second_result.has_value());
        REQUIRE(fx.first_result->empty());
        REQUIRE(fx.second_result->size() == 1);
        REQUIRE(fx.second_result->at(0).text == "Hello");
    };

    auto fx = build_partial_line();
    run_split_one_sse_line(*fx);
    expect_one_delta_after_completion(*fx);
}

TEST_CASE("06：decode_llm_chunk 单块多行按到达顺序产多条增量", "[06][pure]") {
    struct Fx {
        ai::LlmParseState state;
        std::expected<std::vector<LlmDelta>, int32_t> result;
    };

    auto build_multi_line_chunk = [] {
        return std::make_unique<Fx>();
    };
    auto run_decode_two_lines = [](Fx& fx) {
        fx.result = ai::decode_llm_chunk(
            fx.state,
            "data: {\"choices\":[{\"delta\":{\"content\":\"A\"}}]}\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"B\"}}]}\n");
    };
    auto expect_ordered_deltas = [](const Fx& fx) {
        REQUIRE(fx.result.has_value());
        REQUIRE(fx.result->size() == 2);
        REQUIRE(fx.result->at(0).text == "A");
        REQUIRE(fx.result->at(1).text == "B");
    };

    auto fx = build_multi_line_chunk();
    run_decode_two_lines(*fx);
    expect_ordered_deltas(*fx);
}

TEST_CASE("06：decode_llm_chunk 跳过 content=null 的思考块并续接正文", "[06][pure]") {
    struct Fx {
        ai::LlmParseState state;
        std::expected<std::vector<LlmDelta>, int32_t> result;
    };

    auto build_thinking_stream = [] { return std::make_unique<Fx>(); };
    auto run_decode_thinking = [](Fx& fx) {
        fx.result = ai::decode_llm_chunk(
            fx.state,
            "data: {\"choices\":[{\"delta\":{\"content\":null,"
            "\"reasoning_content\":\"先想一下\"}}]}\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"你好\"}}]}\n");
    };
    auto expect_text_after_reasoning = [](const Fx& fx) {
        REQUIRE(fx.result.has_value());
        REQUIRE(fx.result->size() == 1);
        REQUIRE(fx.result->at(0).text == "你好");
    };

    auto fx = build_thinking_stream();
    run_decode_thinking(*fx);
    expect_text_after_reasoning(*fx);
}

TEST_CASE("06：decode_llm_chunk 收到 [DONE] 后不再产增量（幂等）", "[06][pure]") {
    struct Fx {
        ai::LlmParseState state;
        std::expected<std::vector<LlmDelta>, int32_t> at_done_result;
        std::expected<std::vector<LlmDelta>, int32_t> after_done_result;
        bool done = false;
    };

    auto build_done_stream = [] {
        return std::make_unique<Fx>();
    };
    auto run_done_then_late_delta = [](Fx& fx) {
        fx.at_done_result = ai::decode_llm_chunk(fx.state, "data: [DONE]\n");
        fx.done = fx.state.done;
        fx.after_done_result = ai::decode_llm_chunk(
            fx.state, "data: {\"choices\":[{\"delta\":{\"content\":\"late\"}}]}\n");
    };
    auto expect_late_delta_ignored = [](const Fx& fx) {
        REQUIRE(fx.at_done_result.has_value());
        REQUIRE(fx.after_done_result.has_value());
        REQUIRE(fx.at_done_result->empty());
        REQUIRE(fx.done);
        REQUIRE(fx.after_done_result->empty());
    };

    auto fx = build_done_stream();
    run_done_then_late_delta(*fx);
    expect_late_delta_ignored(*fx);
}

TEST_CASE("06：decode_llm_chunk 坏 JSON 返回 kBadStream", "[06][pure]") {
    struct Fx {
        ai::LlmParseState state;
        std::expected<std::vector<LlmDelta>, int32_t> output;
    };

    auto build_bad_stream = [] {
        return std::make_unique<Fx>();
    };
    auto run_decode_bad_json = [](Fx& fx) {
        fx.output = ai::decode_llm_chunk(fx.state, "data: {bad}\n");
    };
    auto expect_bad_stream = [](const Fx& fx) {
        REQUIRE_FALSE(fx.output.has_value());
        REQUIRE(fx.output.error() == int32_t(AiErr::kBadStream));
    };

    auto fx = build_bad_stream();
    run_decode_bad_json(*fx);
    expect_bad_stream(*fx);
}

TEST_CASE("06：pack_tts_block 回填块头 peer/sequence/is_final 与 PCM", "[06][pure]") {
    struct Fx {
        VoiceMeta meta = meta16();
        std::vector<std::byte> pcm{std::byte{0x11}, std::byte{0x22}};
        std::vector<std::byte> block;
        VoiceBlockHeader header{};
    };

    auto build_tts_block = [] {
        auto fx = std::make_unique<Fx>();
        fx->meta.sequence = 3;
        fx->meta.is_final = 1;
        return fx;
    };
    auto run_pack_block = [](Fx& fx) {
        fx.block = ai::pack_tts_block(7, fx.meta, fx.pcm);
        std::memcpy(&fx.header, fx.block.data(), sizeof(fx.header));
    };
    auto expect_header_and_payload = [](const Fx& fx) {
        REQUIRE(fx.header.peer == 7);
        REQUIRE(fx.header.meta.sequence == 3);
        REQUIRE(fx.header.meta.is_final == 1);
        REQUIRE(fx.header.pcm_len == 2);
        REQUIRE(fx.block.size() == sizeof(VoiceBlockHeader) + 2);
        REQUIRE(fx.block[sizeof(VoiceBlockHeader)] == std::byte{0x11});
    };

    auto fx = build_tts_block();
    run_pack_block(*fx);
    expect_header_and_payload(*fx);
}

TEST_CASE("06：convert_pcm 把引擎原生 8k 单声道归一化为目标 16k", "[06][pure]") {
    struct Fx {
        std::vector<std::byte> input = bytes_of({0x40, 0x1f, 0x40, 0x1f});
        std::expected<std::vector<std::byte>, int32_t> output;
    };

    auto build_native_pcm = [] {
        return std::make_unique<Fx>();
    };
    auto run_convert = [](Fx& fx) {
        fx.output = ai::convert_pcm(fx.input, AudioFormat{8000, 1, 16, 0},
                                    AudioFormat{16000, 1, 16, 0});
    };
    auto expect_doubled_samples = [](const Fx& fx) {
        REQUIRE(fx.output.has_value());
        REQUIRE(fx.output->size() == 8);
        for (size_t i = 0; i < 4; ++i) {
            int16_t sample = 0;
            std::memcpy(&sample, fx.output->data() + i * 2, sizeof(sample));
            REQUIRE(sample == 8000);
        }
    };

    auto fx = build_native_pcm();
    run_convert(*fx);
    expect_doubled_samples(*fx);
}

TEST_CASE("06：convert_pcm 原生规格非法时返回 kEngine 不抛异常", "[06][pure]") {
    struct Fx {
        std::vector<std::byte> input = bytes_of({1, 2, 3, 4});
        std::expected<std::vector<std::byte>, int32_t> output;
    };

    auto build_bad_native = [] {
        return std::make_unique<Fx>();
    };
    auto run_convert_bad = [](Fx& fx) {
        fx.output = ai::convert_pcm(fx.input, AudioFormat{0, 1, 16, 0},
                                    AudioFormat{16000, 1, 16, 0});
    };
    auto expect_engine_error = [](const Fx& fx) {
        REQUIRE_FALSE(fx.output.has_value());
        REQUIRE(fx.output.error() == int32_t(AiErr::kEngine));
    };

    auto fx = build_bad_native();
    run_convert_bad(*fx);
    expect_engine_error(*fx);
}

TEST_CASE("06：chunk_pcm 整除时按 period_frames 平均切块", "[06][pure]") {
    struct Fx {
        std::vector<std::byte> pcm = bytes_of({1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12});
        AudioFormat fmt{16000, 1, 16, 2};   // 2 帧 = 4 字节
        std::vector<std::vector<std::byte>> blocks;
        size_t total = 0;
    };

    auto build_twelve_bytes = [] {
        return std::make_unique<Fx>();
    };
    auto run_chunk = [](Fx& fx) {
        fx.blocks = ai::chunk_pcm(fx.pcm, fx.fmt);
        for (const auto& block : fx.blocks) fx.total += block.size();
    };
    auto expect_three_blocks = [](const Fx& fx) {
        REQUIRE(fx.blocks.size() == 3);
        REQUIRE(fx.blocks[0].size() == 4);
        REQUIRE(fx.blocks[1].size() == 4);
        REQUIRE(fx.blocks[2].size() == 4);
        REQUIRE(fx.total == fx.pcm.size());
        REQUIRE(fx.blocks[0][0] == std::byte{1});
        REQUIRE(fx.blocks[2][3] == std::byte{12});
    };

    auto fx = build_twelve_bytes();
    run_chunk(*fx);
    expect_three_blocks(*fx);
}

TEST_CASE("06：chunk_pcm 余量不足一拍时作为最后一块输出", "[06][pure]") {
    struct Fx {
        std::vector<std::byte> pcm = bytes_of({1, 2, 3, 4, 5, 6});
        AudioFormat fmt{16000, 1, 16, 2};   // 2 帧 = 4 字节
        std::vector<std::vector<std::byte>> blocks;
    };

    auto build_six_bytes = [] {
        return std::make_unique<Fx>();
    };
    auto run_chunk = [](Fx& fx) {
        fx.blocks = ai::chunk_pcm(fx.pcm, fx.fmt);
    };
    auto expect_full_then_remainder = [](const Fx& fx) {
        REQUIRE(fx.blocks.size() == 2);
        REQUIRE(fx.blocks[0].size() == 4);
        REQUIRE(fx.blocks[1].size() == 2);
        REQUIRE(fx.blocks[1][0] == std::byte{5});
        REQUIRE(fx.blocks[1][1] == std::byte{6});
    };

    auto fx = build_six_bytes();
    run_chunk(*fx);
    expect_full_then_remainder(*fx);
}

TEST_CASE("06：chunk_pcm period_frames 为 0 时整块直出", "[06][pure]") {
    struct Fx {
        std::vector<std::byte> pcm = bytes_of({1, 2, 3, 4, 5});
        AudioFormat fmt{16000, 1, 16, 0};
        std::vector<std::vector<std::byte>> blocks;
    };

    auto build_unbounded_period = [] {
        return std::make_unique<Fx>();
    };
    auto run_chunk = [](Fx& fx) {
        fx.blocks = ai::chunk_pcm(fx.pcm, fx.fmt);
    };
    auto expect_single_block = [](const Fx& fx) {
        REQUIRE(fx.blocks.size() == 1);
        REQUIRE(fx.blocks[0].size() == 5);
    };

    auto fx = build_unbounded_period();
    run_chunk(*fx);
    expect_single_block(*fx);
}

TEST_CASE("06：chunk_pcm 空输入返回空块集", "[06][pure]") {
    struct Fx {
        AudioFormat fmt{16000, 1, 16, 2};
        std::vector<std::vector<std::byte>> blocks;
    };

    auto build_empty_input = [] {
        return std::make_unique<Fx>();
    };
    auto run_chunk_empty = [](Fx& fx) {
        fx.blocks = ai::chunk_pcm({}, fx.fmt);
    };
    auto expect_no_blocks = [](const Fx& fx) {
        REQUIRE(fx.blocks.empty());
    };

    auto fx = build_empty_input();
    run_chunk_empty(*fx);
    expect_no_blocks(*fx);
}

TEST_CASE("06：chunk_pcm 非法帧格式返回空块集", "[06][pure]") {
    struct Fx {
        AudioFormat fmt{16000, 1, 16, 2};
        std::vector<std::byte> pcm = bytes_of({1, 2, 3, 4});
        std::vector<std::vector<std::byte>> blocks;
    };

    auto build_bad_format = [] {
        auto fx = std::make_unique<Fx>();
        fx->fmt.channels = 0;
        return fx;
    };
    auto run_chunk_bad_format = [](Fx& fx) {
        fx.blocks = ai::chunk_pcm(fx.pcm, fx.fmt);
    };
    auto expect_no_blocks = [](const Fx& fx) {
        REQUIRE(fx.blocks.empty());
    };

    auto fx = build_bad_format();
    run_chunk_bad_format(*fx);
    expect_no_blocks(*fx);
}

TEST_CASE("06：SpeechSeg 事件带 task/seg_seq/pipe 与号段", "[06][pure]") {
    struct Fx {
        Event ev{};
    };

    auto build_seg_event = [] {
        return std::make_unique<Fx>();
    };
    auto run_make_begin_event = [](Fx& fx) {
        fx.ev = ai::make_seg_event(9, 2, kTypeSpeechBegin, 42, 1234);
    };
    auto expect_seg_fields = [](const Fx& fx) {
        REQUIRE(fx.ev.type == kTypeSpeechBegin);
        REQUIRE(fx.ev.pipe == 42);
        REQUIRE(fx.ev.def == &kTypeSpeechBegin);
        const auto seg = std::any_cast<SpeechSeg>(fx.ev.payload);
        REQUIRE(seg.task == 9);
        REQUIRE(seg.seg_seq == 2);
        REQUIRE(seg.t_ns == 1234);
    };

    auto fx = build_seg_event();
    run_make_begin_event(*fx);
    expect_seg_fields(*fx);
}

TEST_CASE("06：AsrFinal 事件透传识别文字与置信度", "[06][pure]") {
    struct Fx {
        AsrResult result{9, 2, "你好", 0.75f, 0};
        Event ev{};
    };

    auto build_asr_result = [] {
        return std::make_unique<Fx>();
    };
    auto run_make_final_event = [](Fx& fx) {
        fx.ev = ai::to_event(fx.result, 42, 1234);
    };
    auto expect_final_payload = [](const Fx& fx) {
        REQUIRE(fx.ev.type == kTypeAsrFinal);
        REQUIRE(fx.ev.pipe == 42);
        const auto got = std::any_cast<AsrResult>(fx.ev.payload);
        REQUIRE(got.task == 9);
        REQUIRE(got.seg_seq == 2);
        REQUIRE(got.text == "你好");
        REQUIRE(got.confidence == 0.75f);
        REQUIRE(got.t_ns == 1234);
    };

    auto fx = build_asr_result();
    run_make_final_event(*fx);
    expect_final_payload(*fx);
}

TEST_CASE("06：取消回执 501 带被取消的 TaskId", "[06][pure]") {
    struct Fx {
        Event ev{};
    };

    auto build_cancel_reply = [] {
        return std::make_unique<Fx>();
    };
    auto run_make_cancel_event = [](Fx& fx) {
        fx.ev = ai::make_cancel_event(9, 42, 1234);
    };
    auto expect_cancel_payload = [](const Fx& fx) {
        REQUIRE(fx.ev.type == kTypeAiCancelDone);
        REQUIRE(fx.ev.pipe == 42);
        REQUIRE(std::any_cast<TaskId>(fx.ev.payload) == 9);
    };

    auto fx = build_cancel_reply();
    run_make_cancel_event(*fx);
    expect_cancel_payload(*fx);
}

TEST_CASE("06：TaskTable 发号非 0、单调递增且不重复", "[06][pure]") {
    struct Fx {
        ai::TaskTable table;
        std::vector<TaskId> ids;
    };

    auto build_empty_table = [] {
        return std::make_unique<Fx>();
    };
    auto run_add_three_tasks = [](Fx& fx) {
        for (int i = 0; i < 3; ++i) fx.ids.push_back(fx.table.add(kTaskAsr, 11, 7));
    };
    auto expect_monotonic_ids = [](const Fx& fx) {
        REQUIRE(fx.ids[0] != 0);
        REQUIRE(fx.ids[0] + 1 == fx.ids[1]);
        REQUIRE(fx.ids[1] + 1 == fx.ids[2]);
        REQUIRE(fx.table.size() == 3);
    };

    auto fx = build_empty_table();
    run_add_three_tasks(*fx);
    expect_monotonic_ids(*fx);
}

TEST_CASE("06：TaskTable 按 id 查得 kind/events/tag，查无为空", "[06][pure]") {
    struct Fx {
        ai::TaskTable table;
        TaskId id = 0;
        std::optional<ai::TaskEntry> found;
        std::optional<ai::TaskEntry> unknown;
    };

    auto build_one_task = [] {
        return std::make_unique<Fx>();
    };
    auto run_find_registered_and_unknown = [](Fx& fx) {
        fx.id = fx.table.add(kTaskTts, 44, 3);
        fx.found = fx.table.find(fx.id);
        fx.unknown = fx.table.find(424242);
    };
    auto expect_registration_fields = [](const Fx& fx) {
        REQUIRE(fx.found.has_value());
        REQUIRE(fx.found->kind == kTaskTts);
        REQUIRE(fx.found->events == 44);
        REQUIRE(fx.found->tag == 3);
        REQUIRE_FALSE(fx.unknown.has_value());
    };

    auto fx = build_one_task();
    run_find_registered_and_unknown(*fx);
    expect_registration_fields(*fx);
}

TEST_CASE("06：TaskTable 取消摘除在飞任务，重复取消落空", "[06][pure]") {
    struct Fx {
        ai::TaskTable table;
        TaskId id = 0;
        std::optional<ai::TaskEntry> cancelled;
        std::optional<ai::TaskEntry> again;
        bool has_after = true;
    };

    auto build_inflight_task = [] {
        return std::make_unique<Fx>();
    };
    auto run_cancel_twice = [](Fx& fx) {
        fx.id = fx.table.add(kTaskLlm, 45, 0);
        fx.cancelled = fx.table.take(fx.id);
        fx.has_after = fx.table.has(fx.id);
        fx.again = fx.table.take(fx.id);
    };
    auto expect_task_removed = [](const Fx& fx) {
        REQUIRE(fx.cancelled.has_value());
        REQUIRE(fx.cancelled->id == fx.id);
        REQUIRE_FALSE(fx.has_after);
        REQUIRE_FALSE(fx.again.has_value());
        REQUIRE(fx.table.size() == 0);
    };

    auto fx = build_inflight_task();
    run_cancel_twice(*fx);
    expect_task_removed(*fx);
}

TEST_CASE("06：TaskTable 迟到销账落空并计数", "[06][pure]") {
    struct Fx {
        ai::TaskTable table;
        uint64_t before = 1;   // 初值故意非 0：Act 没跑到就过不了断言
        uint64_t after = 0;
    };

    auto build_empty_table = [] {
        return std::make_unique<Fx>();
    };
    auto run_late_settle = [](Fx& fx) {
        fx.before = fx.table.late_drops();
        if (!fx.table.take(99)) fx.table.note_late();
        fx.after = fx.table.late_drops();
    };
    auto expect_late_counted = [](const Fx& fx) {
        REQUIRE(fx.before == 0);
        REQUIRE(fx.after == 1);
    };

    auto fx = build_empty_table();
    run_late_settle(*fx);
    expect_late_counted(*fx);
}

TEST_CASE("06：TaskTable 64 线程 × 1000 次登记，id 无重无漏（seed=20261130）", "[06][pure][concurrency]") {
    struct Fx {
        ai::TaskTable table;
        std::vector<std::vector<TaskId>> ids = std::vector<std::vector<TaskId>>(kProducerCount);
        size_t unique = 0;
        size_t findable = 0;
    };

    auto build_empty_table = [] {
        return std::make_unique<Fx>();
    };
    auto run_concurrent_add = [](Fx& fx) {
        std::vector<std::thread> producers;
        producers.reserve(kProducerCount);
        for (int t = 0; t < kProducerCount; ++t) {
            producers.emplace_back([&fx, t] {
                std::mt19937 rng(kStressSeed + uint32_t(t));
                std::uniform_int_distribution<int> jitter(0, 3);
                for (int i = 0; i < kTasksPerProducer; ++i) {
                    for (int n = jitter(rng); n > 0; --n) std::this_thread::yield();
                    fx.ids[t].push_back(fx.table.add(kTaskAsr, 11, uint32_t(t)));
                }
            });
        }
        for (auto& th : producers) th.join();

        std::vector<TaskId> flat;
        for (const auto& row : fx.ids) flat.insert(flat.end(), row.begin(), row.end());
        std::sort(flat.begin(), flat.end());
        fx.unique = std::unique(flat.begin(), flat.end()) - flat.begin();
        for (TaskId id : flat)
            if (fx.table.find(id)) ++fx.findable;
    };
    auto expect_no_loss_no_duplicate = [](const Fx& fx) {
        const size_t expected = size_t(kProducerCount) * kTasksPerProducer;
        REQUIRE(fx.unique == expected);
        REQUIRE(fx.findable == expected);
        REQUIRE(fx.table.size() == expected);
    };

    auto fx = build_empty_table();
    run_concurrent_add(*fx);
    expect_no_loss_no_duplicate(*fx);
}

TEST_CASE("06：取消与销账 128 线程竞争，每个任务终态恰好一次（seed=20261130）", "[06][pure][concurrency]") {
    struct Fx {
        ai::TaskTable table;
        std::vector<TaskId> ids;
        std::vector<std::atomic<int>> won = std::vector<std::atomic<int>>(kRaceTaskCount);
        size_t remaining = 0;
    };

    auto build_tasks = [] {
        auto fx = std::make_unique<Fx>();
        for (int i = 0; i < kRaceTaskCount; ++i)
            fx->ids.push_back(fx->table.add(kTaskLlm, 45, 0));
        for (auto& flag : fx->won) flag.store(0);
        return fx;
    };
    auto run_cancel_vs_settle_race = [](Fx& fx) {
        std::vector<std::thread> threads;
        threads.reserve(kRaceThreadsPerSide * 2);
        for (int side = 0; side < 2; ++side) {
            for (int stripe = 0; stripe < kRaceThreadsPerSide; ++stripe) {
                threads.emplace_back([&fx, side, stripe] {
                    std::mt19937 rng(kStressSeed + uint32_t(side * 1000 + stripe));
                    std::uniform_int_distribution<int> jitter(0, 5);
                    for (int i = stripe; i < kRaceTaskCount; i += kRaceThreadsPerSide) {
                        for (int n = jitter(rng); n > 0; --n) std::this_thread::yield();
                        if (fx.table.take(fx.ids[i])) fx.won[i].fetch_add(1);
                    }
                });
            }
        }
        for (auto& th : threads) th.join();
        fx.remaining = fx.table.size();
    };
    auto expect_single_terminal_state = [](const Fx& fx) {
        size_t duplicated = 0;
        for (int i = 0; i < kRaceTaskCount; ++i)
            if (fx.won[i].load() != 1) ++duplicated;
        REQUIRE(duplicated == 0);
        REQUIRE(fx.remaining == 0);
    };

    auto fx = build_tasks();
    run_cancel_vs_settle_race(*fx);
    expect_single_terminal_state(*fx);
}

TEST_CASE("06：asr_open 登记流，llm_request/synthesize 各自发号", "[06][pure]") {
    struct Fx {
        std::unique_ptr<AiFacadeFixture> f;
        TaskId asr = 0;
        TaskId llm = 0;
        TaskId tts = 0;
        size_t streams = 0;
        std::optional<ai::SpeechInfo> info;
    };

    auto build_facade = [] {
        auto fx = std::make_unique<Fx>();
        fx->f = std::make_unique<AiFacadeFixture>();
        return fx;
    };
    auto run_open_three_tasks = [](Fx& fx) {
        fx.asr = ai::asr_open(*fx.f->ai, make_asr_spec(7), 41);
        fx.llm = ai::llm_request(*fx.f->ai, make_llm_request(), 43, 0);
        fx.tts = ai::synthesize(*fx.f->ai, make_tts_spec(3), "hello", 44);
        fx.streams = ai::stream_count(*fx.f->ai);
        fx.info = ai::speech_info(*fx.f->ai, 7);
    };
    auto expect_distinct_task_ids = [](const Fx& fx) {
        REQUIRE(fx.asr != 0);
        REQUIRE(fx.llm != 0);
        REQUIRE(fx.tts != 0);
        REQUIRE(fx.streams == 1);
        REQUIRE(fx.info.has_value());
        REQUIRE(fx.info->task == fx.asr);
    };

    auto fx = build_facade();
    run_open_three_tasks(*fx);
    expect_distinct_task_ids(*fx);
}

TEST_CASE("06：stop 后 asr_open/llm_request/synthesize/cancel 一律拒绝", "[06][pure]") {
    struct Fx {
        std::unique_ptr<AiFacadeFixture> f;
        TaskId live_task = 0;
        TaskId asr_after = 1;
        TaskId llm_after = 1;
        TaskId tts_after = 1;
        bool cancel_after = true;
        size_t streams = 1;
    };

    auto build_facade_with_one_task = [] {
        auto fx = std::make_unique<Fx>();
        fx->f = std::make_unique<AiFacadeFixture>();
        return fx;
    };
    auto run_stop_then_facade_calls = [](Fx& fx) {
        fx.live_task = ai::asr_open(*fx.f->ai, make_asr_spec(7), 41);
        ai::stop(*fx.f->ai);
        fx.asr_after = ai::asr_open(*fx.f->ai, make_asr_spec(8), 41);
        fx.llm_after = ai::llm_request(*fx.f->ai, make_llm_request(), 43, 0);
        fx.tts_after = ai::synthesize(*fx.f->ai, make_tts_spec(3), "hello", 44);
        fx.cancel_after = ai::cancel(*fx.f->ai, fx.live_task);
        fx.streams = ai::stream_count(*fx.f->ai);
    };
    auto expect_live_gate_closed = [](const Fx& fx) {
        REQUIRE(fx.live_task != 0);
        REQUIRE(fx.asr_after == 0);
        REQUIRE(fx.llm_after == 0);
        REQUIRE(fx.tts_after == 0);
        REQUIRE_FALSE(fx.cancel_after);
        REQUIRE(fx.streams == 0);
    };

    auto fx = build_facade_with_one_task();
    run_stop_then_facade_calls(*fx);
    expect_live_gate_closed(*fx);
}

TEST_CASE("06：stop 幂等，重复 stop 不改变已关闭的 live 准入", "[06][pure]") {
    struct Fx {
        std::unique_ptr<AiFacadeFixture> f;
        TaskId after = 1;
    };

    auto build_facade = [] {
        auto fx = std::make_unique<Fx>();
        fx->f = std::make_unique<AiFacadeFixture>();
        return fx;
    };
    auto run_stop_twice = [](Fx& fx) {
        ai::stop(*fx.f->ai);
        ai::stop(*fx.f->ai);
        fx.after = ai::asr_open(*fx.f->ai, make_asr_spec(7), 41);
    };
    auto expect_still_rejected = [](const Fx& fx) {
        REQUIRE(fx.after == 0);
    };

    auto fx = build_facade();
    run_stop_twice(*fx);
    expect_still_rejected(*fx);
}
