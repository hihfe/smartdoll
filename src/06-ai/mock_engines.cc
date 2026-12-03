// 06 AI 域：公开 mock 引擎（契约见 include/ai_mock.h）。
// 不碰真实模型；ASR/TTS 直接实现引擎接口。LLM 由 03 mock（net --mock）驱动。
#include "ai_mock.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numbers>
#include <thread>
#include <utility>
#include <vector>

namespace ai::mock {
namespace {

struct MockAsr final : AsrEngine {
    std::string text;
    uint32_t    delay_ms = 0;

    std::expected<AsrDecoded, int32_t> decode(std::span<const std::byte>,
                                              const AudioFormat&) override {
        if (delay_ms) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        return AsrDecoded{text, 1.0f};
    }
};

struct MockTts final : TtsEngine {
    AudioFormat native{16000, 1, 16, 0};
    double      freq_hz = 440.0;
    uint32_t    ms_per_char = 60;

    AudioFormat format() const override { return native; }

    std::expected<void, int32_t> synthesize(std::string_view text, const TtsSpec&,
                                            const TtsBlockSink& emit) override {
        const size_t chars = count_codepoints(text);
        const size_t samples = size_t(std::max<size_t>(chars, 1)) *
                               size_t(native.sample_rate) * ms_per_char / 1000u;
        constexpr size_t kChunkSamples = 1024;
        size_t offset = 0;
        while (offset < samples) {
            const size_t count = std::min(kChunkSamples, samples - offset);
            std::vector<std::byte> pcm(count * 2);
            for (size_t i = 0; i < count; ++i) {
                const double t = double(offset + i) / double(native.sample_rate);
                const auto sample = int16_t(8000.0 * std::sin(2.0 * std::numbers::pi * freq_hz * t));
                std::memcpy(pcm.data() + i * 2, &sample, sizeof sample);
            }
            offset += count;
            TtsBlock block;
            block.pcm = std::move(pcm);
            block.is_final = offset >= samples;
            if (!emit(std::move(block))) return {};
        }
        return {};
    }

private:
    static size_t count_codepoints(std::string_view text) {
        size_t count = 0;
        for (unsigned char c : text)
            if ((c & 0xC0) != 0x80) ++count;
        return count;
    }
};

}  // namespace

std::shared_ptr<AsrEngine> make_asr(std::string text, uint32_t delay_ms) {
    auto engine = std::make_shared<MockAsr>();
    engine->text = std::move(text);
    engine->delay_ms = delay_ms;
    return engine;
}

std::shared_ptr<TtsEngine> make_tts(AudioFormat native, double freq_hz, uint32_t ms_per_char) {
    auto engine = std::make_shared<MockTts>();
    engine->native = native;
    engine->freq_hz = freq_hz;
    engine->ms_per_char = ms_per_char;
    return engine;
}

}  // namespace ai::mock
