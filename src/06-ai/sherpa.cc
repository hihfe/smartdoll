// 06 AI 域：sherpa-onnx 真机引擎壳（C API）。
// 仅做「库句柄 RAII + 契约类型转换」；VAD/切句/重切块/出块路由仍在 ai.cc。
// 未编译进 sherpa 时由 sherpa_stub.cc 提供同名工厂（返回 kEngine）。
#include "ai_internal.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "sherpa-onnx-c-api.h"

namespace ai {
namespace {

struct RecognizerDeleter {
    void operator()(const SherpaOnnxOfflineRecognizer* p) const {
        if (p) SherpaOnnxDestroyOfflineRecognizer(p);
    }
};

struct TtsDeleter {
    void operator()(const SherpaOnnxOfflineTts* p) const {
        if (p) SherpaOnnxDestroyOfflineTts(p);
    }
};

struct StreamDeleter {
    void operator()(const SherpaOnnxOfflineStream* p) const {
        if (p) SherpaOnnxDestroyOfflineStream(p);
    }
};

struct AudioDeleter {
    void operator()(const SherpaOnnxGeneratedAudio* p) const {
        if (p) SherpaOnnxDestroyOfflineTtsGeneratedAudio(p);
    }
};

using RecognizerPtr = std::unique_ptr<const SherpaOnnxOfflineRecognizer, RecognizerDeleter>;
using TtsPtr = std::unique_ptr<const SherpaOnnxOfflineTts, TtsDeleter>;
using StreamPtr = std::unique_ptr<const SherpaOnnxOfflineStream, StreamDeleter>;
using AudioPtr = std::unique_ptr<const SherpaOnnxGeneratedAudio, AudioDeleter>;

void fill_asr_model(const SherpaAsrConfig& cfg, SherpaOnnxOfflineRecognizerConfig& recognizer_config) {
    recognizer_config.feat_config.sample_rate = int32_t(kModelAudioFormat.sample_rate);
    recognizer_config.feat_config.feature_dim = 80;
    recognizer_config.model_config.num_threads = cfg.num_threads;
    recognizer_config.model_config.provider = cfg.provider.c_str();
    recognizer_config.model_config.debug = cfg.debug ? 1 : 0;
    recognizer_config.model_config.tokens = cfg.tokens.empty() ? nullptr : cfg.tokens.c_str();
    recognizer_config.model_config.model_type =
        cfg.model_type.empty() ? nullptr : cfg.model_type.c_str();
    recognizer_config.decoding_method = "greedy_search";

    if (cfg.model_type == "transducer") {
        recognizer_config.model_config.transducer.encoder = cfg.encoder.c_str();
        recognizer_config.model_config.transducer.decoder = cfg.decoder.c_str();
        recognizer_config.model_config.transducer.joiner = cfg.joiner.c_str();
    } else if (cfg.model_type == "whisper") {
        recognizer_config.model_config.whisper.encoder = cfg.encoder.c_str();
        recognizer_config.model_config.whisper.decoder = cfg.decoder.c_str();
        recognizer_config.model_config.whisper.language =
            cfg.language.empty() ? nullptr : cfg.language.c_str();
        recognizer_config.model_config.whisper.task = "transcribe";
    } else if (cfg.model_type == "sense_voice") {
        recognizer_config.model_config.sense_voice.model = cfg.model.c_str();
        recognizer_config.model_config.sense_voice.language =
            cfg.language.empty() ? "auto" : cfg.language.c_str();
        recognizer_config.model_config.sense_voice.use_itn = 1;
    } else if (cfg.model_type == "nemo_ctc") {
        recognizer_config.model_config.nemo_ctc.model = cfg.model.c_str();
    } else if (cfg.model_type == "zipformer_ctc") {
        recognizer_config.model_config.zipformer_ctc.model = cfg.model.c_str();
    } else {   // paraformer 缺省
        recognizer_config.model_config.paraformer.model = cfg.model.c_str();
    }
}

std::vector<float> pcm16_to_float(std::span<const std::byte> pcm) {
    const size_t samples = pcm.size() / 2;
    std::vector<float> floats(samples);
    for (size_t i = 0; i < samples; ++i) {
        int16_t value = 0;
        std::memcpy(&value, pcm.data() + i * 2, sizeof(value));
        floats[i] = float(value) / 32768.0f;
    }
    return floats;
}

std::vector<std::byte> float_to_pcm16(std::span<const float> samples) {
    std::vector<std::byte> pcm_bytes(samples.size() * 2);
    for (size_t i = 0; i < samples.size(); ++i) {
        const int32_t value =
            std::clamp(int32_t(std::lround(samples[i] * 32767.0f)), -32768, 32767);
        const int16_t pcm = int16_t(value);
        std::memcpy(pcm_bytes.data() + i * 2, &pcm, sizeof(pcm));
    }
    return pcm_bytes;
}

std::expected<std::vector<std::byte>, int32_t> prepare_model_pcm(
    std::span<const std::byte> pcm, const AudioFormat& fmt) {
    if (fmt.sample_rate == kModelAudioFormat.sample_rate && fmt.channels == 1 &&
        fmt.bits_per_sample == 16)
        return std::vector<std::byte>(pcm.begin(), pcm.end());
    return convert_pcm(pcm, fmt, kModelAudioFormat);
}

class SherpaAsrEngine final : public AsrEngine {
public:
    explicit SherpaAsrEngine(RecognizerPtr recognizer) : recognizer_(std::move(recognizer)) {}

    std::expected<AsrDecoded, int32_t> decode(std::span<const std::byte> pcm,
                                              const AudioFormat& fmt) override {
        if (!recognizer_) return std::unexpected(int32_t(AiErr::kEngine));

        auto prepared = prepare_model_pcm(pcm, fmt);
        if (!prepared) return std::unexpected(prepared.error());
        const std::vector<float> wave = pcm16_to_float(*prepared);
        StreamPtr stream(SherpaOnnxCreateOfflineStream(recognizer_.get()));
        if (!stream) return std::unexpected(int32_t(AiErr::kEngine));
        SherpaOnnxAcceptWaveformOffline(stream.get(), int32_t(kModelAudioFormat.sample_rate),
                                        wave.data(), int32_t(wave.size()));
        SherpaOnnxDecodeOfflineStream(recognizer_.get(), stream.get());
        const SherpaOnnxOfflineRecognizerResult* result =
            SherpaOnnxGetOfflineStreamResult(stream.get());
        if (!result) return std::unexpected(int32_t(AiErr::kEngine));
        const char* text = result->text ? result->text : "";
        AsrDecoded decoded{text, 0.0f};
        SherpaOnnxDestroyOfflineRecognizerResult(result);
        return decoded;
    }

private:
    RecognizerPtr recognizer_;
};

class SherpaTtsEngine final : public TtsEngine {
public:
    SherpaTtsEngine(TtsPtr tts, const SherpaTtsConfig& cfg)
        : tts_(std::move(tts)), speaker_id_(cfg.speaker_id), speed_(cfg.speed),
          sample_rate_(uint32_t(SherpaOnnxOfflineTtsSampleRate(tts_.get()))) {}

    AudioFormat format() const override {
        return AudioFormat{sample_rate_ ? sample_rate_ : 16000, 1, 16, 0};
    }

    std::expected<void, int32_t> synthesize(std::string_view text, const TtsSpec& spec,
                                            const TtsBlockSink& emit) override {
        if (!tts_) return std::unexpected(int32_t(AiErr::kEngine));
        if (text.empty()) return {};

        const std::string input(text);
        AudioPtr audio(SherpaOnnxOfflineTtsGenerate(tts_.get(), input.c_str(),
                                                    resolve_speaker(spec.voice), speed_));
        if (!audio) return std::unexpected(int32_t(AiErr::kEngine));
        if (audio->n <= 0) return {};

        TtsBlock block;
        block.pcm = float_to_pcm16(
            std::span<const float>(audio->samples, size_t(audio->n)));
        block.is_final = true;
        if (!emit(std::move(block))) return {};   // 调用方已取消：正常收尾
        return {};
    }

private:
    int32_t resolve_speaker(std::string_view voice) const {
        int32_t value = 0;
        if (!voice.empty()) {
            const auto* begin = voice.data();
            const auto* end = begin + voice.size();
            const auto parsed = std::from_chars(begin, end, value);
            if (parsed.ec == std::errc{} && parsed.ptr == end && value >= 0) return value;
        }
        return speaker_id_;
    }

    TtsPtr tts_;
    int32_t speaker_id_ = 0;
    float   speed_ = 1.0f;
    uint32_t sample_rate_ = 16000;
};

}  // namespace

std::expected<std::shared_ptr<AsrEngine>, int32_t> make_sherpa_asr(const SherpaAsrConfig& cfg) {
    SherpaOnnxOfflineRecognizerConfig config{};
    fill_asr_model(cfg, config);
    RecognizerPtr recognizer(SherpaOnnxCreateOfflineRecognizer(&config));
    if (!recognizer) return std::unexpected(int32_t(AiErr::kEngine));
    return std::shared_ptr<AsrEngine>(new SherpaAsrEngine(std::move(recognizer)));
}

std::expected<std::shared_ptr<TtsEngine>, int32_t> make_sherpa_tts(const SherpaTtsConfig& cfg) {
    SherpaOnnxOfflineTtsConfig config{};
    config.model.vits.model = cfg.model.c_str();
    config.model.vits.tokens = cfg.tokens.c_str();
    config.model.vits.data_dir = cfg.data_dir.empty() ? nullptr : cfg.data_dir.c_str();
    config.model.vits.lexicon = cfg.lexicon.empty() ? nullptr : cfg.lexicon.c_str();
    config.model.vits.dict_dir = cfg.dict_dir.empty() ? nullptr : cfg.dict_dir.c_str();
    config.model.vits.length_scale = 1.0f;
    config.model.num_threads = cfg.num_threads;
    config.model.provider = cfg.provider.c_str();
    config.model.debug = cfg.debug ? 1 : 0;
    config.max_num_sentences = 1;

    TtsPtr tts(SherpaOnnxCreateOfflineTts(&config));
    if (!tts) return std::unexpected(int32_t(AiErr::kEngine));
    return std::shared_ptr<TtsEngine>(new SherpaTtsEngine(std::move(tts), cfg));
}

}  // namespace ai
