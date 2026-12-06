// 06 真机引擎测：sherpa-onnx 适配层。
// 真机用例由环境变量指向模型目录；未配置时 SKIP，保证无模型机器全绿。
// 模型目录：DOLL_SHERPA_ASR_DIR / DOLL_SHERPA_TTS_DIR（见 vendor/sherpa/README.md）。
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "ai.h"
#include "ai_internal.h"
#include "common/fixture.h"
#include "disp.h"
#include "ipc.h"
#include "ipc_internal.h"
#include "sherpa_pick.h"
#include "tmr.h"

using namespace doll::test;

namespace {

struct Wav {
    uint32_t             sample_rate = 0;
    uint16_t             channels = 0;
    uint16_t             bits_per_sample = 0;
    std::vector<uint8_t> pcm;
};

uint16_t read_u16(const std::vector<uint8_t>& data, size_t at) {
    return uint16_t(data[at]) | (uint16_t(data[at + 1]) << 8);
}

uint32_t read_u32(const std::vector<uint8_t>& data, size_t at) {
    return uint32_t(data[at]) | (uint32_t(data[at + 1]) << 8) |
           (uint32_t(data[at + 2]) << 16) | (uint32_t(data[at + 3]) << 24);
}

std::optional<std::vector<uint8_t>> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return std::nullopt;
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)),
                                std::istreambuf_iterator<char>());
}

std::optional<Wav> parse_wav(const std::vector<uint8_t>& data) {
    if (data.size() < 44 || std::memcmp(data.data(), "RIFF", 4) != 0 ||
        std::memcmp(data.data() + 8, "WAVE", 4) != 0)
        return std::nullopt;

    Wav wav;
    bool has_fmt = false;
    size_t at = 12;
    while (at + 8 <= data.size()) {
        const uint32_t size = read_u32(data, at + 4);
        const size_t body = at + 8;
        if (body + size > data.size()) break;
        if (std::memcmp(data.data() + at, "fmt ", 4) == 0 && size >= 16) {
            const uint16_t audio_format = read_u16(data, body);
            if (audio_format != 1) return std::nullopt;   // 只支持 PCM
            wav.channels = read_u16(data, body + 2);
            wav.sample_rate = read_u32(data, body + 4);
            wav.bits_per_sample = read_u16(data, body + 14);
            has_fmt = true;
        } else if (std::memcmp(data.data() + at, "data", 4) == 0) {
            wav.pcm.assign(data.begin() + long(body), data.begin() + long(body + size));
        }
        at = body + size + (size & 1);
    }
    if (!has_fmt || wav.pcm.empty()) return std::nullopt;
    return wav;
}

std::optional<Wav> read_wav(const std::string& path) {
    auto data = read_file(path);
    if (!data) return std::nullopt;
    return parse_wav(*data);
}

std::vector<std::byte> as_bytes(const std::vector<uint8_t>& pcm) {
    return std::vector<std::byte>(reinterpret_cast<const std::byte*>(pcm.data()),
                                  reinterpret_cast<const std::byte*>(pcm.data()) + pcm.size());
}

std::optional<std::string> env_dir(const char* name) {
    const char* value = std::getenv(name);
    if (!value || *value == '\0') return std::nullopt;
    return std::string(value);
}

std::atomic<int> g_socket_seq{0};

constexpr uint32_t kAsrSrc = 7;
constexpr uint32_t kTtsRoute = 7;
constexpr uint32_t kTargetSampleRate = 16000;
constexpr uint32_t kTtsPeriodFrames = 8000;   // 0.5s/块：端到端测试不压满数据面环
constexpr size_t   kFeedBlockBytes = 8000;    // < kSegMaxPcmBytes，避免整句超限
constexpr auto     kRealTimeout = std::chrono::milliseconds(15000);
constexpr uint64_t kTakeSpinNs = 1'000'000;   // 拉取轮询：1 ms
constexpr double   kMinTtsSeconds = 1.0;      // P0 验收：回复 WAV 时长 > 1 s
constexpr auto     kLongTtsTimeout = std::chrono::milliseconds(30000);
constexpr double   kLongTtsSeconds = 5.0;     // 真实长句约 14s；只卡“没有截断”
constexpr double   kSilenceRms = 100.0;       // 16bit PCM 静音/量化噪声远低于此；fanchen 实测约 1400
constexpr size_t   kPcm16BytesPerSample = sizeof(int16_t);

// 仅负责事件循环 + 02 端点；AI 本体在 Act 段创建，避免 Arrange 调被测实现。
struct RealHarness {
    LoopFixture f;
    TimerPtr    t = tmr::create(*f.d);
    IpcPtr      ip = ipc::create(*f.d, *t);
    EventBox    box{*f.d};
    std::string path;
    PeerId      peer = 0;

    RealHarness() {
        path = "/tmp/doll-ai-real-" + std::to_string(::getpid()) + "-" +
               std::to_string(g_socket_seq.fetch_add(1)) + ".sock";
        ipc::listen(*ip, path, box.pipe());
        peer = ipc::connect(*ip, path, box.pipe());
        wait_until([&] { return ipc::peer_ids(*ip).size() == 2; },
                   std::chrono::milliseconds(3000));
    }
    ~RealHarness() {
        ipc::stop(*ip);
        tmr::stop(*t);
        ::unlink(path.c_str());
    }
};

ai::AiPtr attach_ai(RealHarness& harness, std::shared_ptr<AsrEngine> asr,
                    std::shared_ptr<TtsEngine> tts) {
    AiDeps deps;
    deps.asr = std::move(asr);
    deps.tts = std::move(tts);
    deps.data_peer = harness.peer;
    return ai::create(*harness.f.d, *harness.t, *harness.ip, std::move(deps));
}

struct WavBlock {
    VoiceMeta            meta;
    std::vector<uint8_t> pcm;
};

std::vector<WavBlock> split_wav_blocks(const Wav& wav, size_t block_bytes) {
    std::vector<WavBlock> blocks;
    size_t offset = 0;
    uint32_t sequence = 0;
    while (offset < wav.pcm.size()) {
        const size_t len = std::min(block_bytes, wav.pcm.size() - offset);
        WavBlock block;
        block.meta.sample_rate = wav.sample_rate;
        block.meta.channels = wav.channels;
        block.meta.bits_per_sample = wav.bits_per_sample;
        block.meta.sequence = sequence++;
        block.meta.is_final = (offset + len >= wav.pcm.size()) ? 1 : 0;
        block.pcm.assign(wav.pcm.begin() + long(offset),
                         wav.pcm.begin() + long(offset + len));
        blocks.push_back(std::move(block));
        offset += len;
    }
    return blocks;
}

void post_wav_blocks(ai::Ai& ai, uint32_t src, const std::vector<WavBlock>& blocks) {
    for (const auto& block : blocks)
        ai::feed_audio(ai, src, block.meta, as_bytes(block.pcm));
}

std::string first_asr_text(const EventBox& box) {
    for (const auto& ev : box.all()) {
        if (ev.type != kTypeAsrFinal) continue;
        return std::any_cast<AsrResult>(ev.payload).text;
    }
    return {};
}

struct ConsumedTtsBlock {
    VoiceBlockHeader            header;
    std::vector<std::byte>      pcm;
    bool                        malformed = false;
};

struct TtsConsumed {
    bool                              done = false;
    std::vector<ConsumedTtsBlock>      blocks;
};

TtsConsumed consume_tts_blocks(RealHarness& harness, std::chrono::milliseconds timeout) {
    TtsConsumed consumed;
    bool final_seen = false;
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        if (auto view = ipc::take_data(*harness.ip, harness.peer, kTakeSpinNs)) {
            ConsumedTtsBlock block;
            if (view->len < sizeof(VoiceBlockHeader)) {
                block.malformed = true;
            } else {
                std::memcpy(&block.header, view->data, sizeof(block.header));
                const auto* bytes = static_cast<const std::byte*>(view->data);
                const size_t expected = sizeof(block.header) + block.header.pcm_len;
                if (view->len != expected) block.malformed = true;
                block.pcm.assign(bytes + sizeof(block.header),
                                 bytes + std::min(view->len, expected));
                if (block.header.meta.is_final) final_seen = true;
            }
            consumed.blocks.push_back(std::move(block));
            ipc::release(*harness.ip, *view);
            continue;
        }
        consumed.done = harness.box.count(kTypeTtsDone) >= 1;
        if (consumed.done && final_seen) break;
    }
    return consumed;
}

struct TtsSummary {
    bool                              final_seen = false;
    bool                              malformed_seen = false;
    size_t                            pcm_bytes = 0;
    std::vector<VoiceBlockHeader>     headers;
    std::vector<std::byte>            pcm;
};

TtsSummary summarize_tts_blocks(std::vector<ConsumedTtsBlock> blocks) {
    TtsSummary summary;
    std::sort(blocks.begin(), blocks.end(),
              [](const ConsumedTtsBlock& a, const ConsumedTtsBlock& b) {
                  return a.header.meta.sequence < b.header.meta.sequence;
              });
    for (const auto& block : blocks) {
        summary.malformed_seen = summary.malformed_seen || block.malformed;
        summary.headers.push_back(block.header);
        summary.pcm_bytes += block.header.pcm_len;
        summary.pcm.insert(summary.pcm.end(), block.pcm.begin(), block.pcm.end());
        if (block.header.meta.is_final) summary.final_seen = true;
    }
    return summary;
}

double pcm16_rms(std::span<const std::byte> pcm) {
    const size_t samples = pcm.size() / 2;
    if (samples == 0) return 0.0;
    double sum = 0.0;
    for (size_t i = 0; i < samples; ++i) {
        int16_t value = 0;
        std::memcpy(&value, pcm.data() + i * 2, sizeof(value));
        sum += double(value) * double(value);
    }
    return std::sqrt(sum / double(samples));
}

bool write_wav_pcm16(const std::string& path, uint32_t sample_rate,
                     std::span<const std::byte> pcm) {
    std::ofstream out(path, std::ios::binary);
    if (!out || pcm.size() % 2 != 0) return false;

    const uint32_t data_bytes = uint32_t(pcm.size());
    const uint32_t riff_size = 36 + data_bytes;
    const uint16_t channels = 1;
    const uint16_t bits_per_sample = 16;
    const uint16_t audio_format = 1;
    const uint16_t block_align = channels * bits_per_sample / 8;
    const uint32_t byte_rate = sample_rate * block_align;
    const uint32_t fmt_size = 16;

    out.write("RIFF", 4);
    out.write(reinterpret_cast<const char*>(&riff_size), 4);
    out.write("WAVEfmt ", 8);
    out.write(reinterpret_cast<const char*>(&fmt_size), 4);
    out.write(reinterpret_cast<const char*>(&audio_format), 2);
    out.write(reinterpret_cast<const char*>(&channels), 2);
    out.write(reinterpret_cast<const char*>(&sample_rate), 4);
    out.write(reinterpret_cast<const char*>(&byte_rate), 4);
    out.write(reinterpret_cast<const char*>(&block_align), 2);
    out.write(reinterpret_cast<const char*>(&bits_per_sample), 2);
    out.write("data", 4);
    out.write(reinterpret_cast<const char*>(&data_bytes), 4);
    out.write(reinterpret_cast<const char*>(pcm.data()), std::streamsize(pcm.size()));
    return out.good();
}

bool file_exists(const std::filesystem::path& path) {
    return std::filesystem::is_regular_file(path);
}

std::string find_tts_model(const std::string& dir) {
    const auto root = std::filesystem::path(dir);
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec)) return {};
    for (const char* name : {"vits-zh-hf-fanchen-C.onnx", "vits-aishell3.onnx",
                             "en_US-amy-low.onnx"}) {
        if (file_exists(root / name)) return (root / name).string();
    }
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
        const std::string path = entry.path().string();
        if (entry.path().extension() == ".onnx" &&
            path.find(".int8.") == std::string::npos)
            return path;
    }
    return {};
}

struct TtsModel {
    SherpaTtsConfig cfg;
    bool            chinese = false;
};

std::optional<TtsModel> tts_model_config(const std::string& dir) {
    const auto root = std::filesystem::path(dir);
    const std::string model = find_tts_model(dir);
    if (model.empty()) return std::nullopt;

    TtsModel result;
    result.cfg.model = model;
    result.cfg.tokens = (root / "tokens.txt").string();
    const auto lexicon = root / "lexicon.txt";
    if (file_exists(lexicon)) result.cfg.lexicon = lexicon.string();
    const auto dict_dir = root / "dict";
    if (std::filesystem::is_directory(dict_dir)) result.cfg.dict_dir = dict_dir.string();
    const auto data_dir = root / "espeak-ng-data";
    if (std::filesystem::is_directory(data_dir)) result.cfg.data_dir = data_dir.string();
    result.chinese = model.find("zh") != std::string::npos ||
                     model.find("fanchen") != std::string::npos ||
                     model.find("aishell3") != std::string::npos;
    return result;
}

std::string tts_smoke_text(const TtsModel& model) {
    // 长句不再受环容量限制；P0 smoke 仍用短句，长句回归由专门的背压用例覆盖。
    return model.chinese ? "你好，玩偶。" : "Hello from the doll.";
}

std::string tts_long_text() {
    return "你好呀，小玩偶！我是小希，很高兴认识你~ 你是什么样的玩偶呀？"
           "是毛茸茸的小熊，还是软乎乎的兔子呢？";
}

std::string asr_wav_path(const std::string& dir) {
    if (auto override_path = env_dir("DOLL_SHERPA_ASR_WAV")) return *override_path;
#ifdef DOLL_TEST_DATA_DIR
    const auto fixture = std::filesystem::path(DOLL_TEST_DATA_DIR) / "hello.wav";
    if (file_exists(fixture)) return fixture.string();
#endif
    for (const char* name : {"test_wavs/0.wav", "test_wavs/1.wav"}) {
        const auto candidate = std::filesystem::path(dir) / name;
        if (file_exists(candidate)) return candidate.string();
    }
    return {};
}

// 真机 ASR 用例共用：按装配处同一路径（pick_asr）探目录，只测指定模型族。
// 族不匹配时 SKIP（换目录即换档，另一族用例会接手），目录不可装配也 SKIP。
void run_asr_family_case(const std::string& dir, const char* family) {
    const doll::app::AsrPick pick = doll::app::pick_asr(dir, "auto");
    if (!pick.error.empty()) SKIP("ASR 目录无法装配：" + pick.error);
    if (pick.cfg.model_type != family)
        SKIP("目录为 " + pick.cfg.model_type + " 族，由该模型族用例覆盖");

    struct Fx {
        SherpaAsrConfig cfg;
        std::string wav_path;
        std::optional<Wav> wav;
        std::expected<std::shared_ptr<AsrEngine>, int32_t> engine;
        std::expected<AsrDecoded, int32_t> decoded;
    };

    auto build_config_and_wav = [&dir, &pick] {
        auto fx = std::make_unique<Fx>();
        fx->cfg = pick.cfg;
        fx->wav_path = asr_wav_path(dir);
        if (!fx->wav_path.empty()) fx->wav = read_wav(fx->wav_path);
        return fx;
    };
    auto run_decode = [](Fx& fx) {
        fx.engine = ai::make_sherpa_asr(fx.cfg);
        if (!fx.wav || !fx.engine) return;
        const std::vector<std::byte> pcm = as_bytes(fx.wav->pcm);
        fx.decoded = (*fx.engine)->decode(
            pcm, AudioFormat{fx.wav->sample_rate, fx.wav->channels, fx.wav->bits_per_sample, 0});
    };
    auto expect_non_empty_text = [](const Fx& fx) {
        CAPTURE(fx.wav_path);
        REQUIRE(fx.wav.has_value());
        REQUIRE(fx.engine.has_value());
        REQUIRE(fx.decoded.has_value());
        REQUIRE_FALSE(fx.decoded->text.empty());
        CAPTURE(fx.decoded->text);
    };

    auto fx = build_config_and_wav();
    run_decode(*fx);
    expect_non_empty_text(*fx);
}

}  // namespace

TEST_CASE("P0：data/hello.wav 为 16k/单声道/16bit PCM 且时长超过 1 秒",
          "[06][wav]") {
    struct Fx {
        std::string path;
        std::optional<Wav> wav;
        double duration_s = 0.0;
    };

    auto build_fixture_path = [] {
        auto fx = std::make_unique<Fx>();
#ifdef DOLL_TEST_DATA_DIR
        fx->path = (std::filesystem::path(DOLL_TEST_DATA_DIR) / "hello.wav").string();
#else
        fx->path = "data/hello.wav";
#endif
        return fx;
    };
    auto run_load_wav = [](Fx& fx) {
        fx.wav = read_wav(fx.path);
        if (!fx.wav) return;
        const double bytes_per_second = double(fx.wav->sample_rate) * fx.wav->channels *
                                        (fx.wav->bits_per_sample / 8);
        fx.duration_s = double(fx.wav->pcm.size()) / bytes_per_second;
    };
    auto expect_wav_spec = [](const Fx& fx) {
        CAPTURE(fx.path);
        REQUIRE(fx.wav.has_value());
        REQUIRE(fx.wav->sample_rate == 16000);
        REQUIRE(fx.wav->channels == 1);
        REQUIRE(fx.wav->bits_per_sample == 16);
        CAPTURE(fx.duration_s);
        REQUIRE(fx.duration_s > kMinTtsSeconds);
    };

    auto fx = build_fixture_path();
    run_load_wav(*fx);
    expect_wav_spec(*fx);
}

TEST_CASE("06：sherpa ASR 工厂对非法模型路径返回 kEngine", "[06][sherpa]") {
    struct Fx {
        SherpaAsrConfig cfg;
        std::expected<std::shared_ptr<AsrEngine>, int32_t> engine;
    };

    auto build_bad_config = [] {
        auto fx = std::make_unique<Fx>();
        fx->cfg.model_type = "paraformer";
        fx->cfg.model = "/nonexistent/model.onnx";
        fx->cfg.tokens = "/nonexistent/tokens.txt";
        return fx;
    };
    auto run_create = [](Fx& fx) {
        fx.engine = ai::make_sherpa_asr(fx.cfg);
    };
    auto expect_engine_error = [](const Fx& fx) {
        REQUIRE_FALSE(fx.engine.has_value());
        REQUIRE(fx.engine.error() == int32_t(AiErr::kEngine));
    };

    auto fx = build_bad_config();
    run_create(*fx);
    expect_engine_error(*fx);
}

TEST_CASE("06：sherpa TTS 工厂对非法模型路径返回 kEngine", "[06][sherpa]") {
    struct Fx {
        SherpaTtsConfig cfg;
        std::expected<std::shared_ptr<TtsEngine>, int32_t> engine;
    };

    auto build_bad_config = [] {
        auto fx = std::make_unique<Fx>();
        fx->cfg.model = "/nonexistent/model.onnx";
        fx->cfg.tokens = "/nonexistent/tokens.txt";
        return fx;
    };
    auto run_create = [](Fx& fx) {
        fx.engine = ai::make_sherpa_tts(fx.cfg);
    };
    auto expect_engine_error = [](const Fx& fx) {
        REQUIRE_FALSE(fx.engine.has_value());
        REQUIRE(fx.engine.error() == int32_t(AiErr::kEngine));
    };

    auto fx = build_bad_config();
    run_create(*fx);
    expect_engine_error(*fx);
}

TEST_CASE("06：sherpa ASR 真机识别一段 WAV 得非空文字",
          "[06][sherpa][real][integration]") {
    const auto dir = env_dir("DOLL_SHERPA_ASR_DIR");
    if (!dir) SKIP("未设置 DOLL_SHERPA_ASR_DIR，跳过 sherpa ASR 真机用例");
    run_asr_family_case(*dir, "paraformer");
}

TEST_CASE("06：sherpa ASR transducer（zipformer）目录真机识别一段 WAV 得非空文字",
          "[06][sherpa][real][integration]") {
    const auto dir = env_dir("DOLL_SHERPA_ASR_DIR");
    if (!dir) SKIP("未设置 DOLL_SHERPA_ASR_DIR，跳过 sherpa ASR transducer 真机用例");
    run_asr_family_case(*dir, "transducer");
}

TEST_CASE("06：sherpa TTS 真机按模型目录合成一段文字得非空 PCM",
          "[06][sherpa][real][integration]") {
    const auto dir = env_dir("DOLL_SHERPA_TTS_DIR");
    if (!dir) SKIP("未设置 DOLL_SHERPA_TTS_DIR，跳过 sherpa TTS 真机用例");

    struct Fx {
        std::optional<TtsModel> model;
        std::string text;
        std::expected<std::shared_ptr<TtsEngine>, int32_t> engine;
        AudioFormat format{};
        std::expected<void, int32_t> result;
        std::vector<TtsBlock> blocks;
    };

    auto build_config = [&dir] {
        auto fx = std::make_unique<Fx>();
        fx->model = tts_model_config(*dir);
        if (fx->model) fx->text = tts_smoke_text(*fx->model);
        return fx;
    };
    auto run_synthesize = [](Fx& fx) {
        if (!fx.model) return;
        fx.engine = ai::make_sherpa_tts(fx.model->cfg);
        if (!fx.engine) return;
        fx.format = (*fx.engine)->format();
        const TtsSpec spec{kTtsRoute, AudioFormat{kTargetSampleRate, 1, 16, kTtsPeriodFrames}, ""};
        fx.result = (*fx.engine)->synthesize(
            fx.text, spec, [&fx](TtsBlock&& block) {
                fx.blocks.push_back(std::move(block));
                return true;
            });
    };
    auto expect_pcm_blocks = [](const Fx& fx) {
        CAPTURE(fx.text);
        REQUIRE(fx.model.has_value());
        REQUIRE(fx.engine.has_value());
        REQUIRE(fx.format.sample_rate > 0);
        REQUIRE(fx.result.has_value());
        REQUIRE_FALSE(fx.blocks.empty());
        REQUIRE(fx.blocks.back().is_final);
        REQUIRE_FALSE(fx.blocks.back().pcm.empty());
    };

    auto fx = build_config();
    run_synthesize(*fx);
    expect_pcm_blocks(*fx);
}

TEST_CASE("06：真机端到端——WAV 进 06 ASR 出文字",
          "[06][sherpa][real][integration]") {
    const auto dir = env_dir("DOLL_SHERPA_ASR_DIR");
    if (!dir) SKIP("未设置 DOLL_SHERPA_ASR_DIR，跳过真机 ASR 端到端用例");

    struct Fx {
        std::unique_ptr<RealHarness> harness;
        std::string wav_path;
        std::unique_ptr<Wav> wav;
        SherpaAsrConfig cfg;
        ai::AiPtr ai;
        TaskId task = 0;
        bool done = false;
        std::string text;
    };

    auto build_harness_and_wav = [&dir] {
        auto fx = std::make_unique<Fx>();
        fx->harness = std::make_unique<RealHarness>();
        fx->cfg = doll::app::pick_asr(*dir, "auto").cfg;   // 与装配处同路径：目录即档位
        fx->wav_path = asr_wav_path(*dir);
        if (!fx->wav_path.empty()) {
            if (auto loaded = read_wav(fx->wav_path))
                fx->wav = std::make_unique<Wav>(std::move(*loaded));
        }
        return fx;
    };
    auto run_feed_and_wait = [](Fx& fx) {
        auto engine = ai::make_sherpa_asr(fx.cfg);
        if (!engine || !fx.wav || fx.wav->pcm.empty()) return;
        fx.ai = attach_ai(*fx.harness, *engine, nullptr);
        fx.task = ai::asr_open(*fx.ai,
                               AsrSpec{kAsrSrc,
                                       AudioFormat{fx.wav->sample_rate, fx.wav->channels,
                                                   fx.wav->bits_per_sample, 0},
                                       kSegUpstream, "zh"},
                               fx.harness->box.pipe());
        const auto blocks = split_wav_blocks(*fx.wav, kFeedBlockBytes);
        post_wav_blocks(*fx.ai, kAsrSrc, blocks);
        fx.done = wait_until([&] { return fx.harness->box.count(kTypeAsrFinal) == 1; }, kRealTimeout);
        fx.text = first_asr_text(fx.harness->box);
    };
    auto expect_transcribed = [](const Fx& fx) {
        CAPTURE(fx.wav_path);
        REQUIRE(fx.harness);
        REQUIRE(fx.wav);
        REQUIRE(fx.ai);
        REQUIRE(fx.task != 0);
        REQUIRE(fx.done);
        REQUIRE_FALSE(fx.text.empty());
        CAPTURE(fx.text);
    };

    auto fx = build_harness_and_wav();
    run_feed_and_wait(*fx);
    expect_transcribed(*fx);
}

TEST_CASE("06：真机端到端——文本进 06 TTS 出 PCM 块",
          "[06][sherpa][real][integration]") {
    const auto dir = env_dir("DOLL_SHERPA_TTS_DIR");
    if (!dir) SKIP("未设置 DOLL_SHERPA_TTS_DIR，跳过真机 TTS 端到端用例");

    struct Fx {
        std::unique_ptr<RealHarness> harness;
        std::optional<TtsModel> model;
        std::string text;
        ai::AiPtr ai;
        TaskId task = 0;
        bool done = false;
        TtsConsumed consumed;
        TtsSummary summary;
        size_t begins = 0;
        size_t dones = 0;
        size_t errors = 0;
        uint64_t drops = 0;
        bool output_requested = false;
        bool output_written = false;
    };

    auto build_harness_and_config = [&dir] {
        auto fx = std::make_unique<Fx>();
        fx->harness = std::make_unique<RealHarness>();
        fx->model = tts_model_config(*dir);
        if (fx->model) fx->text = tts_smoke_text(*fx->model);
        return fx;
    };
    auto run_synthesize_and_drain = [](Fx& fx) {
        if (!fx.model) return;
        auto engine = ai::make_sherpa_tts(fx.model->cfg);
        if (!engine) return;
        fx.ai = attach_ai(*fx.harness, nullptr, *engine);
        // 先置拉取态：P0 用 take_data 消费，避免 02 多块 eventfd 唤醒缺口（P1 修）
        (void)ipc::take_data(*fx.harness->ip, fx.harness->peer, 0);
        const TtsSpec spec{kTtsRoute,
                           AudioFormat{kTargetSampleRate, 1, 16, kTtsPeriodFrames}, ""};
        fx.task = ai::synthesize(*fx.ai, spec, fx.text, fx.harness->box.pipe());
        if (fx.task != 0) fx.done = fx.harness->box.wait_type(kTypeTtsDone, kRealTimeout);
        if (fx.done) fx.consumed = consume_tts_blocks(*fx.harness, kRealTimeout);
        fx.summary = summarize_tts_blocks(std::move(fx.consumed.blocks));
        fx.begins = fx.harness->box.count(kTypeTtsBegin);
        fx.dones = fx.harness->box.count(kTypeTtsDone);
        fx.errors = fx.harness->box.count(kTypeAiError);
        fx.drops = ai::tts_write_drops(*fx.ai);
        if (auto out = env_dir("DOLL_SHERPA_TTS_OUT")) {
            fx.output_requested = true;
            fx.output_written = write_wav_pcm16(*out, kTargetSampleRate, fx.summary.pcm);
        }
    };
    auto expect_pcm_blocks = [](const Fx& fx) {
        CAPTURE(fx.text);
        REQUIRE(fx.model.has_value());
        REQUIRE(fx.harness);
        REQUIRE(fx.ai);
        REQUIRE(fx.task != 0);
        REQUIRE(fx.consumed.done);
        REQUIRE_FALSE(fx.summary.malformed_seen);
        REQUIRE(fx.summary.final_seen);
        REQUIRE(fx.begins == 1);
        REQUIRE(fx.dones == 1);
        REQUIRE(fx.errors == 0);
        REQUIRE(fx.drops == 0);
        REQUIRE_FALSE(fx.summary.headers.empty());
        REQUIRE(fx.summary.pcm_bytes > 0);
        REQUIRE(fx.summary.pcm_bytes == fx.summary.pcm.size());

        const double seconds = double(fx.summary.pcm_bytes) /
                               (double(kTargetSampleRate) * double(kPcm16BytesPerSample));
        CAPTURE(seconds);
        REQUIRE(seconds > kMinTtsSeconds);
        const double rms = pcm16_rms(fx.summary.pcm);
        CAPTURE(rms);
        REQUIRE(rms > kSilenceRms);

        for (size_t i = 0; i < fx.summary.headers.size(); ++i) {
            CAPTURE(i);
            REQUIRE(fx.summary.headers[i].peer == kTtsRoute);
            REQUIRE(fx.summary.headers[i].meta.sample_rate == kTargetSampleRate);
            REQUIRE(fx.summary.headers[i].meta.sequence == i);
            REQUIRE(fx.summary.headers[i].meta.is_final ==
                    (i + 1 == fx.summary.headers.size() ? 1 : 0));
        }
        if (fx.output_requested) REQUIRE(fx.output_written);
    };

    auto fx = build_harness_and_config();
    run_synthesize_and_drain(*fx);
    expect_pcm_blocks(*fx);
}

TEST_CASE("06：真机 TTS 长句完整出块，1 MiB 环内无丢块",
          "[06][sherpa][real][integration]") {
    const auto dir = env_dir("DOLL_SHERPA_TTS_DIR");
    if (!dir) SKIP("未设置 DOLL_SHERPA_TTS_DIR，跳过 sherpa TTS 长句用例");

    struct Fx {
        std::unique_ptr<RealHarness> harness;
        std::optional<TtsModel> model;
        std::string text;
        ai::AiPtr ai;
        TaskId task = 0;
        bool done = false;
        TtsConsumed consumed;
        TtsSummary summary;
        uint64_t drops = 0;
    };

    auto build_long_text = [&dir] {
        auto fx = std::make_unique<Fx>();
        fx->harness = std::make_unique<RealHarness>();
        fx->model = tts_model_config(*dir);
        fx->text = tts_long_text();
        return fx;
    };
    auto run_synthesize = [](Fx& fx) {
        if (!fx.model) return;
        auto engine = ai::make_sherpa_tts(fx.model->cfg);
        if (!engine) return;
        fx.ai = attach_ai(*fx.harness, nullptr, *engine);
        (void)ipc::take_data(*fx.harness->ip, fx.harness->peer, 0);
        const TtsSpec spec{kTtsRoute,
                           AudioFormat{kTargetSampleRate, 1, 16, kTtsPeriodFrames}, ""};
        fx.task = ai::synthesize(*fx.ai, spec, fx.text, fx.harness->box.pipe());
        if (fx.task != 0) fx.done = fx.harness->box.wait_type(kTypeTtsDone, kLongTtsTimeout);
        if (fx.done) fx.consumed = consume_tts_blocks(*fx.harness, kLongTtsTimeout);
        fx.summary = summarize_tts_blocks(std::move(fx.consumed.blocks));
        fx.drops = ai::tts_write_drops(*fx.ai);
    };
    auto expect_long_audio_complete = [](const Fx& fx) {
        REQUIRE(fx.model.has_value());
        REQUIRE(fx.ai);
        REQUIRE(fx.task != 0);
        REQUIRE(fx.done);
        REQUIRE(fx.drops == 0);
        REQUIRE_FALSE(fx.summary.malformed_seen);
        REQUIRE(fx.summary.final_seen);

        const double seconds = double(fx.summary.pcm_bytes) /
                               (double(kTargetSampleRate) * double(kPcm16BytesPerSample));
        CAPTURE(seconds);
        REQUIRE(seconds > kLongTtsSeconds);
    };

    auto fx = build_long_text();
    run_synthesize(*fx);
    expect_long_audio_complete(*fx);
}
