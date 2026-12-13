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

struct SpotterDeleter {
    void operator()(const SherpaOnnxKeywordSpotter* p) const {
        if (p) SherpaOnnxDestroyKeywordSpotter(p);
    }
};

struct OnlineStreamDeleter {
    void operator()(const SherpaOnnxOnlineStream* p) const {
        if (p) SherpaOnnxDestroyOnlineStream(p);
    }
};

using RecognizerPtr = std::unique_ptr<const SherpaOnnxOfflineRecognizer, RecognizerDeleter>;
using TtsPtr = std::unique_ptr<const SherpaOnnxOfflineTts, TtsDeleter>;
using StreamPtr = std::unique_ptr<const SherpaOnnxOfflineStream, StreamDeleter>;
using AudioPtr = std::unique_ptr<const SherpaOnnxGeneratedAudio, AudioDeleter>;
using SpotterPtr = std::unique_ptr<const SherpaOnnxKeywordSpotter, SpotterDeleter>;
using OnlineStreamPtr = std::unique_ptr<const SherpaOnnxOnlineStream, OnlineStreamDeleter>;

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

void fill_kws_model(const SherpaKwsConfig& cfg, SherpaOnnxKeywordSpotterConfig& kws_config) {
    kws_config.feat_config.sample_rate = int32_t(kModelAudioFormat.sample_rate);
    kws_config.feat_config.feature_dim = 80;
    kws_config.model_config.transducer.encoder = cfg.encoder.c_str();
    kws_config.model_config.transducer.decoder = cfg.decoder.c_str();
    kws_config.model_config.transducer.joiner = cfg.joiner.c_str();
    kws_config.model_config.tokens = cfg.tokens.c_str();
    kws_config.model_config.num_threads = cfg.num_threads;
    kws_config.model_config.provider = cfg.provider.c_str();
    kws_config.model_config.model_type = cfg.model_type.c_str();
    kws_config.model_config.debug = cfg.debug ? 1 : 0;
    kws_config.max_active_paths = cfg.max_active_paths;
    kws_config.num_trailing_blanks = cfg.num_trailing_blanks;
    kws_config.keywords_score = cfg.keywords_score;
    kws_config.keywords_threshold = cfg.keywords_threshold;
    kws_config.keywords_file = cfg.keywords_file.empty() ? nullptr : cfg.keywords_file.c_str();
    kws_config.keywords_buf = cfg.keywords_buf.empty() ? nullptr : cfg.keywords_buf.c_str();
    kws_config.keywords_buf_size = int32_t(cfg.keywords_buf.size());
}

void fill_tts_model(const SherpaTtsConfig& cfg, SherpaOnnxOfflineTtsConfig& tts_config) {
    tts_config.model.num_threads = cfg.num_threads;
    tts_config.model.provider = cfg.provider.c_str();
    tts_config.model.debug = cfg.debug ? 1 : 0;
    tts_config.max_num_sentences = 1;

    if (cfg.model_type == "matcha") {
        tts_config.model.matcha.acoustic_model = cfg.acoustic_model.c_str();
        tts_config.model.matcha.vocoder = cfg.vocoder.c_str();
        tts_config.model.matcha.tokens = cfg.tokens.c_str();
        tts_config.model.matcha.data_dir = cfg.data_dir.empty() ? nullptr : cfg.data_dir.c_str();
        tts_config.model.matcha.lexicon = cfg.lexicon.empty() ? nullptr : cfg.lexicon.c_str();
        tts_config.model.matcha.dict_dir = cfg.dict_dir.empty() ? nullptr : cfg.dict_dir.c_str();
        tts_config.model.matcha.noise_scale = cfg.noise_scale;
        tts_config.model.matcha.length_scale = cfg.length_scale;
    } else {
        tts_config.model.vits.model = cfg.model.c_str();
        tts_config.model.vits.tokens = cfg.tokens.c_str();
        tts_config.model.vits.data_dir = cfg.data_dir.empty() ? nullptr : cfg.data_dir.c_str();
        tts_config.model.vits.lexicon = cfg.lexicon.empty() ? nullptr : cfg.lexicon.c_str();
        tts_config.model.vits.dict_dir = cfg.dict_dir.empty() ? nullptr : cfg.dict_dir.c_str();
        tts_config.model.vits.length_scale = 1.0f;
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

class SherpaKwsEngine final : public KwsEngine {
public:
    SherpaKwsEngine(SpotterPtr spotter, OnlineStreamPtr stream)
        : spotter_(std::move(spotter)), stream_(std::move(stream)) {}

    std::expected<std::optional<KwsHit>, int32_t> accept(std::span<const std::byte> pcm,
                                                         const AudioFormat& fmt) override {
        if (!spotter_ || !stream_) return std::unexpected(int32_t(AiErr::kEngine));
        auto prepared = prepare_model_pcm(pcm, fmt);
        if (!prepared) return std::unexpected(prepared.error());
        const std::vector<float> wave = pcm16_to_float(*prepared);
        if (wave.empty()) return std::optional<KwsHit>{};
        SherpaOnnxOnlineStreamAcceptWaveform(stream_.get(),
                                             int32_t(kModelAudioFormat.sample_rate),
                                             wave.data(), int32_t(wave.size()));

        std::optional<KwsHit> hit;
        while (SherpaOnnxIsKeywordStreamReady(spotter_.get(), stream_.get()) != 0) {
            SherpaOnnxDecodeKeywordStream(spotter_.get(), stream_.get());
            const SherpaOnnxKeywordResult* result =
                SherpaOnnxGetKeywordResult(spotter_.get(), stream_.get());
            if (!result) break;
            if (!hit && result->keyword != nullptr && result->keyword[0] != '\0')
                hit = KwsHit{result->keyword, 1.0f};
            SherpaOnnxDestroyKeywordResult(result);
            if (hit) {
                SherpaOnnxResetKeywordStream(spotter_.get(), stream_.get());
                break;
            }
        }
        return hit;
    }

    void reset() override {
        if (spotter_ && stream_) SherpaOnnxResetKeywordStream(spotter_.get(), stream_.get());
    }

private:
    SpotterPtr      spotter_;
    OnlineStreamPtr stream_;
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
    fill_tts_model(cfg, config);

    TtsPtr tts(SherpaOnnxCreateOfflineTts(&config));
    if (!tts) return std::unexpected(int32_t(AiErr::kEngine));
    return std::shared_ptr<TtsEngine>(new SherpaTtsEngine(std::move(tts), cfg));
}

std::expected<std::shared_ptr<KwsEngine>, int32_t> make_sherpa_kws(const SherpaKwsConfig& cfg) {
    if (cfg.encoder.empty() || cfg.decoder.empty() || cfg.joiner.empty() || cfg.tokens.empty())
        return std::unexpected(int32_t(AiErr::kEngine));
    if (cfg.keywords_file.empty() && cfg.keywords_buf.empty())
        return std::unexpected(int32_t(AiErr::kEngine));

    SherpaOnnxKeywordSpotterConfig config{};
    fill_kws_model(cfg, config);
    SpotterPtr spotter(SherpaOnnxCreateKeywordSpotter(&config));
    if (!spotter) return std::unexpected(int32_t(AiErr::kEngine));
    OnlineStreamPtr stream(SherpaOnnxCreateKeywordStream(spotter.get()));
    if (!stream) return std::unexpected(int32_t(AiErr::kEngine));
    return std::shared_ptr<KwsEngine>(
        new SherpaKwsEngine(std::move(spotter), std::move(stream)));
}

}  // namespace ai
