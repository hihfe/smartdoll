#include "wav_pcm_shell.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>

#include "trace.h"
#include "wav_io.h"

namespace doll::audio {
namespace {

using Clock = std::chrono::steady_clock;

constexpr int kMinPeriodMs = 1;
constexpr int kMaxPeriodMs = 1000;

int period_ms_of(const AudioFormat& fmt) {
    if (fmt.sample_rate == 0 || fmt.period_frames == 0) return kMaxPeriodMs;
    int64_t ms = int64_t(fmt.period_frames) * 1000 / int64_t(fmt.sample_rate);
    ms = std::clamp<int64_t>(ms, kMinPeriodMs, kMaxPeriodMs);
    return int(ms);
}

bool same_core_format(const AudioFormat& a, const AudioFormat& b) {
    return a.sample_rate == b.sample_rate && a.channels == b.channels &&
           a.bits_per_sample == b.bits_per_sample;
}

}

struct WavPcmShell::Impl {
    StreamSpec spec{};
    std::string path;
    WavReader reader;
    WavWriter writer;
    bool opened = false;
    bool eof = false;
    uint64_t captured = 0;
    uint64_t written = 0;
    bool     loop = false;
    uint32_t loop_gap_ms = 1000;
    size_t   silence_left = 0;
    Clock::time_point last{};
    std::chrono::milliseconds period{20};
    uint64_t started_ns = 0;
};

WavPcmShell::WavPcmShell(std::string path, const StreamSpec& spec, bool loop,
                         uint32_t loop_gap_ms)
    : impl_(std::make_unique<Impl>()) {
    impl_->spec = spec;
    impl_->path = std::move(path);
    impl_->loop = loop;
    impl_->loop_gap_ms = loop_gap_ms;
    impl_->last = Clock::now();
    impl_->started_ns = doll::trace::now_ns();

    if (spec.dir == kCapture) {
        auto reader = WavReader::open(impl_->path);
        if (reader && spec.fmt.period_frames > 0 &&
            same_core_format(reader->format(), spec.fmt)) {
            impl_->reader = std::move(*reader);
            impl_->opened = true;
        }
        impl_->period = std::chrono::milliseconds(period_ms_of(spec.fmt));
    } else if (spec.dir == kPlayback) {
        auto writer = WavWriter::open(impl_->path, spec.fmt);
        if (writer) {
            impl_->writer = std::move(*writer);
            impl_->opened = true;
        }
    }
}

WavPcmShell::~WavPcmShell() {
    if (impl_ && impl_->writer.opened()) impl_->writer.close();
    if (!impl_ || !doll::trace::enabled()) return;
    const AudioFormat& fmt = impl_->spec.fmt;
    const double bytes_per_second =
        double(fmt.sample_rate) * double(fmt.channels) * double(fmt.bits_per_sample / 8u);
    const uint64_t bytes = impl_->spec.dir == kCapture ? impl_->captured : impl_->written;
    const double audio_ms =
        bytes_per_second > 0.0 ? double(bytes) / bytes_per_second * 1000.0 : 0.0;
    doll::trace::markf("stio", impl_->spec.dir == kCapture ? "capture" : "playback",
                       doll::trace::now_ns(), impl_->started_ns,
                       "bytes=%llu audio=%.1fms", (unsigned long long)bytes, audio_ms);
}

bool WavPcmShell::opened() const {
    return impl_ && impl_->opened;
}

bool WavPcmShell::wait(int timeout_ms) {
    if (!impl_ || impl_->spec.dir != kCapture) return true;
    if (timeout_ms <= 0) return true;

    const auto deadline = impl_->last + impl_->period;
    std::this_thread::sleep_until(deadline);
    const auto now = Clock::now();
    impl_->last = deadline > now ? deadline : now;
    return true;
}

int WavPcmShell::readi(std::span<std::byte> dst) {
    if (!impl_ || !impl_->opened || dst.empty()) return 0;

    if (impl_->silence_left > 0) {
        std::fill(dst.begin(), dst.end(), std::byte{0});
        impl_->silence_left =
            impl_->silence_left > dst.size() ? impl_->silence_left - dst.size() : 0;
        return int(dst.size());
    }

    const size_t n = impl_->reader.read(dst);
    impl_->captured += n;
    if (n == 0) {
        if (impl_->loop) {
            if (auto reopened = WavReader::open(impl_->path)) {
                impl_->reader = std::move(*reopened);
                const size_t frame_bytes =
                    size_t(impl_->spec.fmt.channels) * (impl_->spec.fmt.bits_per_sample / 8u);

                const size_t gap_bytes =
                    size_t(impl_->loop_gap_ms) * size_t(impl_->spec.fmt.sample_rate) *
                    frame_bytes / 1000u;
                impl_->silence_left =
                    gap_bytes > dst.size() ? gap_bytes - dst.size() : 0;
                std::fill(dst.begin(), dst.end(), std::byte{0});
                return int(dst.size());
            }
        }
        std::fill(dst.begin(), dst.end(), std::byte{0});
        impl_->eof = true;
        return int(dst.size());
    }
    return int(n);
}

int WavPcmShell::writei(std::span<const std::byte> src) {
    if (!impl_ || !impl_->writer.opened()) return 0;
    const size_t n = impl_->writer.write(src);
    impl_->written += n;
    return int(n);
}

void WavPcmShell::recover(int err) {
    (void)err;
}

bool WavPcmShell::capture_eof() const {
    return impl_ && impl_->eof;
}

uint64_t WavPcmShell::captured() const {
    return impl_ ? impl_->captured : 0;
}

uint64_t WavPcmShell::written() const {
    return impl_ ? impl_->written : 0;
}

PcmFactory make_wav_factory(std::string in_path, std::string out_path, uint32_t gap_ms) {
    return [in_path = std::move(in_path), out_path = std::move(out_path),
            gap_ms](const StreamSpec& spec) -> PcmShellPtr {
        std::string path;
        if (spec.dir == kCapture) path = in_path;
        else if (spec.dir == kPlayback) path = out_path;
        else return nullptr;

        auto shell = std::make_shared<WavPcmShell>(std::move(path), spec,
                                                   spec.dir == kCapture, gap_ms);
        if (!shell->opened()) return nullptr;
        return shell;
    };
}

}
