// WAV 壳机制测：采集喂 PCM、EOF 补零；播放落 WAV 可被读回；采集 wait 节拍。
// 全部用例为 Arrange-Act-Assert 三段式（doc/testing.md）。

#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "audio/wav_io.h"
#include "audio/wav_pcm_shell.h"
#include "dev.h"

namespace {

using Clock = std::chrono::steady_clock;
using AudioFormat = ::AudioFormat;
using doll::audio::WavPcmShell;
using doll::audio::WavReader;
using doll::audio::WavWriter;
using doll::audio::read_all;

std::string temp_wav_path(const char* tag) {
    static std::atomic<int> counter{0};
    return "/tmp/doll-wav-shell-" + std::to_string(::getpid()) + "-" + tag + "-" +
           std::to_string(counter.fetch_add(1)) + ".wav";
}

AudioFormat wav_format(uint32_t period_frames) {
    return AudioFormat{16000, 1, 16, period_frames};
}

StreamSpec stream_spec(uint8_t dir, const std::string& path, uint32_t period_frames) {
    return StreamSpec{dir, path, wav_format(period_frames)};
}

bool write_wav(const std::string& path, const std::vector<std::byte>& bytes,
               const AudioFormat& fmt) {
    auto writer = WavWriter::open(path, fmt);
    if (!writer) return false;
    const size_t n = writer->write(bytes);
    writer->close();
    return n == bytes.size();
}

std::vector<std::byte> pattern_bytes(size_t count, uint8_t seed = 11) {
    std::vector<std::byte> out(count);
    for (size_t i = 0; i < count; ++i) out[i] = std::byte(uint8_t(seed + i * 5u));
    return out;
}

bool all_zero(const std::vector<std::byte>& bytes) {
    return std::all_of(bytes.begin(), bytes.end(),
                       [](std::byte b) { return b == std::byte{0}; });
}

}  // namespace

TEST_CASE("WAV 壳：采集先回放原 PCM，EOF 后持续补零", "[wav-shell]") {
    constexpr size_t kPeriodBytes = 16;   // 8 帧 × 1ch × 16bit
    struct Fx {
        std::string path;
        std::vector<std::byte> source;
        std::unique_ptr<WavPcmShell> shell;
        bool wrote = false;
        bool opened = false;
        std::vector<std::byte> first;
        std::vector<std::byte> second;
        bool eof_after_first = false;
        bool eof_after_zero = false;
        uint64_t captured = 0;

        ~Fx() {
            if (!path.empty()) ::unlink(path.c_str());
        }
    };

    auto build_capture_feed = [] {
        auto fx = std::make_unique<Fx>();
        fx->path = temp_wav_path("capture");
        fx->source = pattern_bytes(kPeriodBytes);
        fx->wrote = write_wav(fx->path, fx->source, wav_format(8));
        fx->shell = std::make_unique<WavPcmShell>(fx->path, stream_spec(kCapture, fx->path, 8));
        fx->opened = fx->shell->opened();
        return fx;
    };
    auto run_two_periods = [](Fx& fx) {
        fx.first.resize(kPeriodBytes);
        (void)fx.shell->readi(fx.first);
        fx.eof_after_first = fx.shell->capture_eof();
        fx.captured = fx.shell->captured();
        fx.second.resize(kPeriodBytes);
        (void)fx.shell->readi(fx.second);
        fx.eof_after_zero = fx.shell->capture_eof();
    };
    auto expect_pcm_then_silence = [](const Fx& fx) {
        REQUIRE(fx.wrote);
        REQUIRE(fx.opened);
        REQUIRE(fx.first == fx.source);
        REQUIRE(all_zero(fx.second));
        REQUIRE_FALSE(fx.eof_after_first);   // 首拍读满，尚未发生 EOF 读
        REQUIRE(fx.eof_after_zero);
        REQUIRE(fx.captured == fx.source.size());
    };

    auto fx = build_capture_feed();
    run_two_periods(*fx);
    expect_pcm_then_silence(*fx);
}

TEST_CASE("WAV 壳：播放写块生成合法 WAV，可被 WavReader 读回", "[wav-shell]") {
    struct Fx {
        std::string path;
        std::vector<std::byte> block_a;
        std::vector<std::byte> block_b;
        std::unique_ptr<WavPcmShell> shell;
        bool opened = false;
        uint64_t written = 0;
        bool read_ok = false;
        std::vector<std::byte> read_back;
        AudioFormat read_fmt{};

        ~Fx() {
            if (!path.empty()) ::unlink(path.c_str());
        }
    };

    auto build_playback_shell = [] {
        auto fx = std::make_unique<Fx>();
        fx->path = temp_wav_path("playback");
        fx->block_a = pattern_bytes(32, 3);
        fx->block_b = pattern_bytes(48, 9);
        fx->shell = std::make_unique<WavPcmShell>(
            fx->path, stream_spec(kPlayback, fx->path, 16));
        fx->opened = fx->shell->opened();
        return fx;
    };
    auto run_write_and_close = [](Fx& fx) {
        (void)fx.shell->writei(fx.block_a);
        (void)fx.shell->writei(fx.block_b);
        fx.written = fx.shell->written();
        fx.shell.reset();   // 析构回填 RIFF/data 长度
        auto bytes = read_all(fx.path, &fx.read_fmt);
        fx.read_ok = bytes.has_value();
        if (bytes) fx.read_back = std::move(*bytes);
    };
    auto expect_valid_wav = [](const Fx& fx) {
        REQUIRE(fx.opened);
        std::vector<std::byte> expected = fx.block_a;
        expected.insert(expected.end(), fx.block_b.begin(), fx.block_b.end());
        REQUIRE(fx.written == expected.size());
        REQUIRE(fx.read_ok);
        REQUIRE(fx.read_back == expected);
        REQUIRE(fx.read_fmt.sample_rate == 16000);
        REQUIRE(fx.read_fmt.channels == 1);
        REQUIRE(fx.read_fmt.bits_per_sample == 16);
    };

    auto fx = build_playback_shell();
    run_write_and_close(*fx);
    expect_valid_wav(*fx);
}

TEST_CASE("WAV 壳：采集 wait 按 period 节拍等待", "[wav-shell]") {
    constexpr uint32_t kPeriodFrames = 1600;   // 100 ms
    struct Fx {
        std::string path;
        std::unique_ptr<WavPcmShell> shell;
        bool opened = false;
        std::chrono::milliseconds elapsed{0};

        ~Fx() {
            if (!path.empty()) ::unlink(path.c_str());
        }
    };

    auto build_paced_capture = [] {
        auto fx = std::make_unique<Fx>();
        fx->path = temp_wav_path("paced");
        (void)write_wav(fx->path, pattern_bytes(6400), wav_format(kPeriodFrames));
        fx->shell = std::make_unique<WavPcmShell>(
            fx->path, stream_spec(kCapture, fx->path, kPeriodFrames));
        fx->opened = fx->shell->opened();
        return fx;
    };
    auto run_two_waits = [](Fx& fx) {
        const auto start = Clock::now();
        (void)fx.shell->wait(1000);
        (void)fx.shell->wait(1000);
        fx.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
    };
    auto expect_at_least_one_period = [](const Fx& fx) {
        REQUIRE(fx.opened);
        REQUIRE(fx.elapsed.count() >= 100);   // 两拍各 100 ms，至少覆盖一个 period
        REQUIRE(fx.elapsed.count() < 5000);
    };

    auto fx = build_paced_capture();
    run_two_waits(*fx);
    expect_at_least_one_period(*fx);
}


TEST_CASE("WAV 壳：loop 模式按 gap 补静音后回卷重放", "[wav-shell]") {
    constexpr size_t kPeriodBytes = 16;
    struct Fx {
        std::string path;
        std::vector<std::byte> source;
        std::unique_ptr<WavPcmShell> shell;
        bool opened = false;
        std::vector<std::byte> first;
        size_t zero_blocks = 0;
        std::vector<std::byte> wrapped;
        bool eof = true;

        ~Fx() {
            if (!path.empty()) ::unlink(path.c_str());
        }
    };

    auto build_looped_capture = [] {
        auto fx = std::make_unique<Fx>();
        fx->path = temp_wav_path("loop");
        fx->source = pattern_bytes(kPeriodBytes);
        (void)write_wav(fx->path, fx->source, wav_format(8));
        fx->shell = std::make_unique<WavPcmShell>(fx->path, stream_spec(kCapture, fx->path, 8),
                                                  true, 40);
        fx->opened = fx->shell->opened();
        return fx;
    };
    auto run_until_wrapped = [](Fx& fx) {
        fx.first.resize(kPeriodBytes);
        (void)fx.shell->readi(fx.first);
        fx.wrapped.resize(kPeriodBytes);
        for (int i = 0; i < 400; ++i) {
            (void)fx.shell->readi(fx.wrapped);
            if (fx.wrapped == fx.source) break;
            ++fx.zero_blocks;
        }
        fx.eof = fx.shell->capture_eof();
    };
    auto expect_silence_then_source = [](const Fx& fx) {
        // gap 字节 = 40ms × 16000Hz × 2B = 1280B；每拍 16B → 80 拍静音。
        REQUIRE(fx.opened);
        REQUIRE(fx.first == fx.source);
        REQUIRE(fx.zero_blocks == 80u);
        REQUIRE(fx.wrapped == fx.source);
        REQUIRE_FALSE(fx.eof);
    };

    auto fx = build_looped_capture();
    run_until_wrapped(*fx);
    expect_silence_then_source(*fx);
}
