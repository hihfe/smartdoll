// WAV 读写单测：写读回环、非 16k/mono/16bit 拒绝、奇数 data 块对齐。
// 全部用例为 Arrange-Act-Assert 三段式（doc/testing.md）。

#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "audio/wav_io.h"

namespace {

using AudioFormat = ::AudioFormat;
using doll::audio::WavError;
using doll::audio::WavReader;
using doll::audio::WavWriter;
using doll::audio::read_all;

std::string temp_wav_path(const char* tag) {
    static std::atomic<int> counter{0};
    return "/tmp/doll-wav-io-" + std::to_string(::getpid()) + "-" + tag + "-" +
           std::to_string(counter.fetch_add(1)) + ".wav";
}

AudioFormat wav_format(uint32_t rate = 16000, uint16_t channels = 1, uint16_t bits = 16) {
    return AudioFormat{rate, channels, bits, 0};
}

bool write_wav(const std::string& path, const std::vector<std::byte>& bytes,
               const AudioFormat& fmt) {
    auto writer = WavWriter::open(path, fmt);
    if (!writer) return false;
    const size_t n = writer->write(bytes);
    writer->close();
    return n == bytes.size();
}

std::vector<std::byte> pattern_bytes(size_t count, uint8_t seed = 7) {
    std::vector<std::byte> out(count);
    for (size_t i = 0; i < count; ++i) out[i] = std::byte(uint8_t(seed + i * 3u));
    return out;
}

}  // namespace

TEST_CASE("WAV：PCM16 写读回环，内容与格式保真", "[wav]") {
    struct Fx {
        std::string path;
        std::vector<std::byte> written;
        AudioFormat fmt{};
        bool wrote = false;
        bool read_ok = false;
        WavError err{};
        std::vector<std::byte> read_back;
        AudioFormat read_fmt{};

        ~Fx() {
            if (!path.empty()) ::unlink(path.c_str());
        }
    };

    auto build_written_pcm = [] {
        auto fx = std::make_unique<Fx>();
        fx->path = temp_wav_path("roundtrip");
        fx->written = pattern_bytes(3200);
        fx->fmt = wav_format();
        fx->wrote = write_wav(fx->path, fx->written, fx->fmt);
        return fx;
    };
    auto run_read_back = [](Fx& fx) {
        auto bytes = read_all(fx.path, &fx.read_fmt);
        fx.read_ok = bytes.has_value();
        if (bytes) fx.read_back = std::move(*bytes);
        else fx.err = bytes.error();
    };
    auto expect_roundtrip = [](const Fx& fx) {
        REQUIRE(fx.wrote);
        REQUIRE(fx.read_ok);
        REQUIRE(fx.read_back == fx.written);
        REQUIRE(fx.read_fmt.sample_rate == 16000);
        REQUIRE(fx.read_fmt.channels == 1);
        REQUIRE(fx.read_fmt.bits_per_sample == 16);
    };

    auto fx = build_written_pcm();
    run_read_back(*fx);
    expect_roundtrip(*fx);
}

TEST_CASE("WAV：采样率/声道/位宽不合规均拒绝为 kFormat", "[wav]") {
    struct Case {
        std::string path;
        AudioFormat fmt{};
        bool wrote = false;
        bool read_ok = false;
        WavError err{};
    };
    struct Fx {
        std::vector<Case> cases;
        ~Fx() {
            for (const auto& c : cases)
                if (!c.path.empty()) ::unlink(c.path.c_str());
        }
    };

    auto build_bad_specs = [] {
        auto fx = std::make_unique<Fx>();
        const std::vector<std::pair<const char*, AudioFormat>> specs{
            {"rate8k", wav_format(8000, 1, 16)},
            {"stereo", wav_format(16000, 2, 16)},
            {"bits8", wav_format(16000, 1, 8)},
        };
        for (const auto& [tag, fmt] : specs) {
            Case c;
            c.path = temp_wav_path(tag);
            c.fmt = fmt;
            c.wrote = write_wav(c.path, pattern_bytes(64), fmt);
            fx->cases.push_back(std::move(c));
        }
        return fx;
    };
    auto run_open_each = [](Fx& fx) {
        for (auto& c : fx.cases) {
            auto bytes = read_all(c.path);
            c.read_ok = bytes.has_value();
            if (!bytes) c.err = bytes.error();
        }
    };
    auto expect_all_rejected = [](const Fx& fx) {
        REQUIRE(fx.cases.size() == 3);
        for (const auto& c : fx.cases) {
            REQUIRE(c.wrote);
            REQUIRE_FALSE(c.read_ok);
            REQUIRE(c.err == WavError::kFormat);
        }
    };

    auto fx = build_bad_specs();
    run_open_each(*fx);
    expect_all_rejected(*fx);
}

TEST_CASE("WAV：奇数 data 长度补对齐字节，读回仍为原始字节", "[wav]") {
    struct Fx {
        std::string path;
        std::vector<std::byte> written;
        bool wrote = false;
        uint64_t declared = 0;
        bool read_ok = false;
        WavError err{};
        std::vector<std::byte> read_back;

        ~Fx() {
            if (!path.empty()) ::unlink(path.c_str());
        }
    };

    auto build_odd_payload = [] {
        auto fx = std::make_unique<Fx>();
        fx->path = temp_wav_path("odd");
        fx->written = pattern_bytes(5);
        fx->wrote = write_wav(fx->path, fx->written, wav_format());
        return fx;
    };
    auto run_read_odd = [](Fx& fx) {
        if (auto reader = WavReader::open(fx.path)) fx.declared = reader->data_bytes();
        auto bytes = read_all(fx.path);
        fx.read_ok = bytes.has_value();
        if (bytes) fx.read_back = std::move(*bytes);
        else fx.err = bytes.error();
    };
    auto expect_exact_five = [](const Fx& fx) {
        REQUIRE(fx.wrote);
        REQUIRE(fx.declared == 5);       // data 长度字段不含对齐字节
        REQUIRE(fx.read_ok);
        REQUIRE(fx.read_back == fx.written);
    };

    auto fx = build_odd_payload();
    run_read_odd(*fx);
    expect_exact_five(*fx);
}
