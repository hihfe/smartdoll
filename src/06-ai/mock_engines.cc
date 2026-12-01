// 06 AI 域：公开 mock 引擎（契约见 include/ai_mock.h）。
// 不碰真实模型；ASR/TTS 直接实现引擎接口，LLM 走 LlmTransport 注入缝并按 SSE 行回流。
#include "ai_mock.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <numbers>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "ai_internal.h"

namespace ai::mock {
namespace {

using json = nlohmann::json;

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

// 自动回包状态：任务捕获 shared_ptr，close/析构后不再投递。
struct ScriptState {
    Dispatcher* d = nullptr;
    PipeId      events = kNoPipe;
    std::atomic<uint64_t> generation{0};
};

struct ScriptedLlm final : LlmTransport {
    std::shared_ptr<ScriptState> state = std::make_shared<ScriptState>();
    std::vector<std::string> chunks;
    uint32_t    delay_ms = 0;
    std::string usage = R"({"total_tokens":0})";
    uint64_t    conn = 1;
    std::mutex  mu;

    uint64_t open(PipeId events) override {
        state->events = events;
        return conn;
    }

    bool send_text(uint64_t, std::string_view) override {
        const uint64_t generation =
            state->generation.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (delay_ms == 0) {
            post_all(generation);
            return true;
        }
        auto shared = state;
        auto lines = script_lines();
        disp::submit(*state->d,
                     Task{[shared, generation, lines = std::move(lines)]() mutable {
                         for (const Line& line : lines) {
                             if (shared->generation.load(std::memory_order_acquire) != generation)
                                 return;
                             std::this_thread::sleep_for(
                                 std::chrono::milliseconds(line.delay_ms));
                             if (shared->events == kNoPipe) return;
                             disp::post(*shared->d,
                                        Event{kTypeAiLlmText, 0, shared->events, clock_ns(),
                                              LlmText{0, line.text}, &kTypeAiLlmText});
                         }
                     }});
        return true;
    }

    void close(uint64_t) override { state->generation.fetch_add(1, std::memory_order_acq_rel); }

private:
    struct Line {
        uint32_t    delay_ms;
        std::string text;
    };

    static std::string sse_content(std::string_view text) {
        json body;
        body["choices"] = json::array({{{"delta", {{"content", std::string(text)}}}}});
        return "data: " + body.dump() + "\n\n";
    }

    std::vector<Line> script_lines() const {
        std::vector<Line> lines;
        lines.reserve(chunks.size() + 2);
        for (const std::string& chunk : chunks) lines.push_back({delay_ms, sse_content(chunk)});
        json tail;
        const json parsed_usage = json::parse(usage, nullptr, false);
        tail["choices"] = json::array({{{"delta", json::object()}}});
        tail["usage"] = parsed_usage.is_discarded() ? json::object() : parsed_usage;
        lines.push_back({delay_ms, "data: " + tail.dump() + "\n\n"});
        lines.push_back({0, "data: [DONE]\n\n"});
        return lines;
    }

    void post_all(uint64_t generation) {
        for (const Line& line : script_lines()) {
            if (state->generation.load(std::memory_order_acquire) != generation) return;
            if (state->events == kNoPipe) return;
            disp::post(*state->d, Event{kTypeAiLlmText, 0, state->events, clock_ns(),
                                        LlmText{conn, line.text}, &kTypeAiLlmText});
        }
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

std::shared_ptr<LlmTransport> make_scripted_llm(Dispatcher& dispatcher,
                                                std::vector<std::string> chunks,
                                                uint32_t chunk_delay_ms, std::string usage) {
    auto transport = std::make_shared<ScriptedLlm>();
    transport->state->d = &dispatcher;
    transport->chunks = std::move(chunks);
    transport->delay_ms = chunk_delay_ms;
    transport->usage = std::move(usage);
    return transport;
}

}  // namespace ai::mock
