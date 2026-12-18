#include <alsa/asoundlib.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "log.h"
#include "stio.h"
#include "stio_internal.h"
#include "trace.h"

namespace {

constexpr int      kWaitMs = 50;
constexpr uint64_t kTakeNs = 50'000'000;
constexpr float    kDefaultPlaybackGain = 1.0f;
constexpr float    kDefaultCaptureGain = 2.0f;

size_t period_bytes(const AudioFormat& format) {
    const size_t bytes = size_t(format.period_frames) * size_t(format.channels) *
                         (format.bits_per_sample / 8u);
    return bytes ? bytes : 1;
}

double audio_ms_of(size_t bytes, const AudioFormat& format) {
    const double bytes_per_second = double(format.sample_rate) * double(format.channels) *
                                    double(format.bits_per_sample / 8u);
    return bytes_per_second > 0.0 ? double(bytes) / bytes_per_second * 1000.0 : 0.0;
}

snd_pcm_format_t to_alsa_format(uint16_t bits) {
    switch (bits) {
    case 8:  return SND_PCM_FORMAT_U8;
    case 16: return SND_PCM_FORMAT_S16_LE;
    case 24: return SND_PCM_FORMAT_S24_LE;
    case 32: return SND_PCM_FORMAT_S32_LE;
    default: return SND_PCM_FORMAT_UNKNOWN;
    }
}

snd_pcm_t* open_pcm(const StreamSpec& spec) {
    const snd_pcm_format_t fmt = to_alsa_format(spec.fmt.bits_per_sample);
    if (fmt == SND_PCM_FORMAT_UNKNOWN) return nullptr;
    const snd_pcm_stream_t dir =
        spec.dir == kCapture ? SND_PCM_STREAM_CAPTURE : SND_PCM_STREAM_PLAYBACK;
    snd_pcm_t* handle = nullptr;
    const int open_rc = snd_pcm_open(&handle, spec.pcm.c_str(), dir, 0);
    if (open_rc < 0) {
        doll::log::markf("stio", "pcm_open_fail", "pcm=%s dir=%d rc=%d",
                         spec.pcm.c_str(), int(dir), open_rc);
        return nullptr;
    }
    const unsigned period_us =
        spec.fmt.sample_rate
            ? unsigned(1'000'000ull * spec.fmt.period_frames / spec.fmt.sample_rate)
            : 20'000u;

    const unsigned latency_us = dir == SND_PCM_STREAM_PLAYBACK
                                    ? std::max(period_us, 200'000u)
                                    : period_us;
    auto set_params = [&](unsigned latency) {
        return snd_pcm_set_params(handle, fmt, SND_PCM_ACCESS_RW_INTERLEAVED,
                                  spec.fmt.channels, spec.fmt.sample_rate, 1, latency);
    };
    int rc = set_params(latency_us);
    if (rc < 0 && latency_us != period_us) {

        doll::log::markf("stio", "pcm_latency_fallback", "pcm=%s dir=%d rc=%d latency_us=%u",
                         spec.pcm.c_str(), int(dir), rc, latency_us);
        rc = set_params(period_us);
    }
    if (rc < 0) {
        doll::log::markf("stio", "pcm_params_fail", "pcm=%s dir=%d rc=%d",
                         spec.pcm.c_str(), int(dir), rc);
        snd_pcm_close(handle);
        return nullptr;
    }
    if (dir == SND_PCM_STREAM_CAPTURE && snd_pcm_state(handle) == SND_PCM_STATE_PREPARED) {
        const int start_rc = snd_pcm_start(handle);
        if (start_rc < 0) {
            doll::log::markf("stio", "pcm_start_fail", "pcm=%s rc=%d",
                             spec.pcm.c_str(), start_rc);
            snd_pcm_close(handle);
            return nullptr;
        }
    }
    return handle;
}

class AlsaPcmShell final : public PcmShell {
public:
    explicit AlsaPcmShell(const StreamSpec& spec)
        : frame_bytes_(size_t(spec.fmt.channels) * (spec.fmt.bits_per_sample / 8u)),
          fmt_(spec.fmt), playback_(spec.dir == kPlayback),
          started_ns_(doll::trace::now_ns()) {
        if (frame_bytes_ == 0) return;
        if (spec.dir == kPlayback) {
            if (const char* env = std::getenv("DOLL_ALSA_GAIN")) {
                char* end = nullptr;
                const float value = std::strtof(env, &end);
                if (end != env && *end == '\0' && value > 0.0f) gain_ = value;
            }
        } else if (const char* env = std::getenv("DOLL_ALSA_CAPTURE_GAIN")) {
            char* end = nullptr;
            const float value = std::strtof(env, &end);
            if (end != env && *end == '\0' && value > 0.0f) capture_gain_ = value;
        }
        pcm_ = open_pcm(spec);
    }
    ~AlsaPcmShell() override {
        if (!pcm_) return;
        if (playback_) (void)snd_pcm_drain(pcm_);
        log_summary();
        snd_pcm_close(pcm_);
    }

    bool opened() const { return pcm_ != nullptr; }

    bool wait(int timeout_ms) override { return snd_pcm_wait(pcm_, timeout_ms) > 0; }

    int readi(std::span<std::byte> dst) override {
        const snd_pcm_sframes_t frames_read =
            snd_pcm_readi(pcm_, dst.data(), frames_of(dst.size()));
        if (frames_read < 0)
            return int(frames_read);
        const size_t bytes = size_t(frames_read) * frame_bytes_;
        captured_bytes_ += bytes;
        if (capture_gain_ != 1.0f && frame_bytes_ == 2) {
            for (size_t i = 0; i + 1 < bytes; i += 2) {
                std::int16_t sample = 0;
                std::memcpy(&sample, dst.data() + i, sizeof(sample));
                int value = int(float(sample) * capture_gain_);
                value = std::clamp(value, -32768, 32767);
                sample = std::int16_t(value);
                std::memcpy(dst.data() + i, &sample, sizeof(sample));
            }
        }
        return int(bytes);
    }
    int writei(std::span<const std::byte> buf) override {
        snd_pcm_sframes_t frames_written = 0;
        if (gain_ != 1.0f && frame_bytes_ == 2 && !buf.empty()) {
            const size_t samples = buf.size() / 2;
            std::vector<std::int16_t> scaled(samples);
            const auto* src = reinterpret_cast<const std::int16_t*>(buf.data());
            for (size_t i = 0; i < samples; ++i) {
                int value = int(float(src[i]) * gain_);
                value = std::clamp(value, -32768, 32767);
                scaled[i] = std::int16_t(value);
            }
            frames_written = snd_pcm_writei(pcm_, scaled.data(), frames_of(scaled.size() * 2));
        } else {
            frames_written = snd_pcm_writei(pcm_, buf.data(), frames_of(buf.size()));
        }
        if (frames_written < 0) return int(frames_written);
        const size_t bytes_written = size_t(frames_written) * frame_bytes_;
        written_bytes_ += bytes_written;
        return int(bytes_written);
    }
    void recover(int err) override { (void)snd_pcm_recover(pcm_, err, 1); }

private:
    size_t frames_of(size_t bytes) const { return bytes / (frame_bytes_ ? frame_bytes_ : 1); }

    void log_summary() const {
        if (!doll::trace::enabled()) return;
        const size_t bytes = playback_ ? written_bytes_ : captured_bytes_;
        doll::trace::markf("stio", playback_ ? "playback" : "capture",
                           doll::trace::now_ns(), started_ns_,
                           "bytes=%llu audio=%.1fms", (unsigned long long)bytes,
                           audio_ms_of(bytes, fmt_));
    }

    snd_pcm_t* pcm_ = nullptr;
    size_t     frame_bytes_ = 1;
    AudioFormat fmt_{};
    bool       playback_ = false;
    uint64_t   started_ns_ = 0;
    size_t     written_bytes_ = 0;
    size_t     captured_bytes_ = 0;
    float      gain_ = kDefaultPlaybackGain;
    float      capture_gain_ = kDefaultCaptureGain;
};

struct StreamRec {
    DeviceId     id = 0;
    StreamSpec   spec{};
    PipeId       events = 0;
    PeerId       target = 0;
    PcmShellPtr  pcm;
    std::vector<std::byte> capture_buf;
    std::atomic<bool>      running{false};
    std::atomic<bool>      dead{false};
    std::atomic<uint64_t>  xruns{0};
    std::atomic<uint64_t>  dropped{0};
    std::atomic<uint64_t>  received_bytes{0};
    std::atomic<uint64_t>  written_bytes{0};
    std::thread            worker;

    ~StreamRec() {
        running.store(false, std::memory_order_release);
        if (worker.joinable()) worker.join();
    }
};

}

class StreamIo {
public:
    StreamIo(Dispatcher& dispatcher, Ipc& ipc_endpoint)
        : d(dispatcher), ip(ipc_endpoint) {}
    ~StreamIo() { shutdown(); }

    bool stopped() const { return !live.load(std::memory_order_acquire); }

    void shutdown() {
        if (!live.exchange(false)) return;
        std::unordered_map<DeviceId, std::shared_ptr<StreamRec>> recs;
        {
            std::lock_guard lk(mu);
            recs.swap(streams);
        }
        for (auto& [_, rec] : recs) {
            rec->running.store(false, std::memory_order_release);
            if (rec->worker.joinable()) rec->worker.join();
            if (rec->spec.dir == kPlayback) {
                doll::log::markf("stio", "playback_summary",
                                 "dev=%u recv=%llu written=%llu dropped=%llu xruns=%llu",
                                 unsigned(rec->id),
                                 (unsigned long long)rec->received_bytes.load(),
                                 (unsigned long long)rec->written_bytes.load(),
                                 (unsigned long long)rec->dropped.load(),
                                 (unsigned long long)rec->xruns.load());
            }
        }
    }

    Dispatcher& d;
    Ipc&        ip;
    std::atomic<bool> live{true};

    std::mutex mu;
    std::unordered_map<DeviceId, std::shared_ptr<StreamRec>> streams;
    DeviceId next_id = 1;
};

void StreamIoDeleter::operator()(StreamIo* p) const { delete p; }

namespace stio {
namespace {

void report_fatal(StreamIo& io, const std::shared_ptr<StreamRec>& rec, int rc) {
    rec->dead.store(true, std::memory_order_release);
    rec->running.store(false, std::memory_order_release);
    disp::post(io.d, devio::make_device_dead(rec->id, rc, 0, clock_ns(), rec->events));
}

bool handle_pcm_error(StreamIo& io, const std::shared_ptr<StreamRec>& rec, int rc,
                      const char* what) {
    const PcmErrorAction action = pcm_error_action(rc);
    if (action == PcmErrorAction::kFatal) {
        report_fatal(io, rec, rc);
        return false;
    }
    if (action == PcmErrorAction::kXrun) {
        const uint64_t xrun_total = rec->xruns.fetch_add(1) + 1;
        doll::log::markf("stio", what, "dev=%u total=%llu rc=%d", unsigned(rec->id),
                         (unsigned long long)xrun_total, rc);
        rec->pcm->recover(rc);
        disp::post(io.d, make_stream_health(rec->id, xrun_total, clock_ns(),
                                            rec->events));
    }
    return true;
}

void capture_loop(StreamIo& io, std::shared_ptr<StreamRec> rec) {
    while (rec->running.load(std::memory_order_acquire)) {
        if (!rec->pcm->wait(kWaitMs)) continue;
        const int bytes_read = rec->pcm->readi(rec->capture_buf);
        if (bytes_read < 0) {
            if (!handle_pcm_error(io, rec, bytes_read, "capture_xrun")) return;
            continue;
        }
        if (bytes_read == 0) continue;
        if (!ipc::write_data(io.ip, rec->target,
                             std::span<const std::byte>(rec->capture_buf.data(),
                                                        size_t(bytes_read)))) {
            rec->dropped.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

bool write_playback_block(StreamIo& io, const std::shared_ptr<StreamRec>& rec,
                          std::span<const std::byte> block, uint64_t seq) {
    size_t written = 0;
    while (written < block.size()) {
        const int rc = rec->pcm->writei(block.subspan(written));
        if (rc < 0) return handle_pcm_error(io, rec, rc, "playback_xrun");
        if (rc == 0) {
            rec->dropped.fetch_add(1, std::memory_order_relaxed);
            doll::log::markf("stio", "playback_zero_write", "dev=%u at=%zu/%zu",
                             unsigned(rec->id), written, block.size());
            return true;
        }
        written += size_t(rc);
        rec->written_bytes.fetch_add(uint64_t(rc), std::memory_order_relaxed);
    }
    disp::post(io.d, make_audio_played(rec->id, seq, clock_ns(), rec->events));
    return true;
}

void playback_loop(StreamIo& io, std::shared_ptr<StreamRec> rec) {
    while (rec->running.load(std::memory_order_acquire)) {
        auto block_view = ipc::take_data(io.ip, rec->target, kTakeNs);
        if (!block_view) continue;
        const std::span<const std::byte> block(static_cast<const std::byte*>(block_view->data),
                                               block_view->len);
        rec->received_bytes.fetch_add(block.size(), std::memory_order_relaxed);
        const bool keep_running =
            write_playback_block(io, rec, block, block_view->seq);
        ipc::release(io.ip, *block_view);
        if (!keep_running) return;
    }
}

void pre_drain(StreamIo& io, const StreamRec& rec) {
    while (auto block_view = ipc::take_data(io.ip, rec.target, 0)) {
        ipc::release(io.ip, *block_view);
    }
}

}

PcmErrorAction pcm_error_action(int rc) {
    const int err = rc < 0 ? -rc : rc;
    switch (err) {
    case EAGAIN:
    case EINTR:
        return PcmErrorAction::kRetry;
    case ENODEV:
    case ENXIO:
    case EBADFD:
    case ENOTTY:
        return PcmErrorAction::kFatal;
    default:
        return PcmErrorAction::kXrun;
    }
}

StreamIoPtr create(Dispatcher& d, Ipc& ip) {
    return StreamIoPtr(new StreamIo(d, ip));
}

PcmFactory default_pcm_factory() {
    return [](const StreamSpec& spec) -> PcmShellPtr {
        auto shell = std::make_shared<AlsaPcmShell>(spec);
        if (!shell->opened()) return nullptr;
        return shell;
    };
}

DeviceId attach(StreamIo& io, const StreamSpec& spec, PipeId events, PeerId target,
                PcmFactory factory) {
    return with(live(io), [&]() -> DeviceId {
        if (!factory) return 0;
        PcmShellPtr pcm = factory(spec);
        if (!pcm) return 0;
        auto rec = std::make_shared<StreamRec>();
        {
            std::lock_guard lk(io.mu);
            rec->id = io.next_id++;
            rec->spec = spec;
            rec->events = events;
            rec->target = target;
            rec->pcm = std::move(pcm);
            rec->capture_buf.resize(period_bytes(spec.fmt));
            io.streams.emplace(rec->id, rec);
        }
        return rec->id;
    });
}

bool start(StreamIo& io, DeviceId id) {
    return with(live(io), [&]() -> bool {
        std::shared_ptr<StreamRec> rec;
        {
            std::lock_guard lk(io.mu);
            auto it = io.streams.find(id);
            if (it == io.streams.end()) return false;
            rec = it->second;
        }
        bool expected = false;
        if (rec->dead.load(std::memory_order_acquire)) return false;
        if (!rec->running.compare_exchange_strong(expected, true)) return true;
        if (rec->spec.dir == kPlayback) pre_drain(io, *rec);
        rec->worker = std::thread([&io, rec] {
            if (rec->spec.dir == kCapture) capture_loop(io, rec);
            else playback_loop(io, rec);
        });
        return true;
    });
}

void detach(StreamIo& io, DeviceId id) {
    with(live(io), [&] {
        std::shared_ptr<StreamRec> rec;
        {
            std::lock_guard lk(io.mu);
            auto it = io.streams.find(id);
            if (it == io.streams.end()) return;
            rec = std::move(it->second);
            io.streams.erase(it);
        }
        rec->running.store(false, std::memory_order_release);
        if (rec->worker.joinable()) rec->worker.join();
    });
}

void stop(StreamIo& io) { io.shutdown(); }

Event make_audio_played(DeviceId dev, uint64_t seq, uint64_t now_ns, PipeId pipe) {
    Event ev{};
    ev.type = kTypeAudioPlayed;
    ev.source = dev;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = StreamBlockAck{dev, seq, now_ns};
    ev.def = &kTypeAudioPlayed;
    return ev;
}

Event make_stream_health(DeviceId dev, uint64_t xruns, uint64_t now_ns, PipeId pipe) {
    Event ev{};
    ev.type = kTypeStreamXrun;
    ev.source = dev;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = StreamHealth{dev, xruns, now_ns};
    ev.def = &kTypeStreamXrun;
    return ev;
}

std::optional<StreamInfo> stream_info(StreamIo& io, DeviceId id) {
    std::lock_guard lk(io.mu);
    auto it = io.streams.find(id);
    if (it == io.streams.end()) return std::nullopt;
    const StreamRec& r = *it->second;
    return StreamInfo{r.spec.dir, r.target, r.events, r.xruns.load(), r.dropped.load(),
                      r.dead.load()};
}

size_t stream_count(StreamIo& io) {
    std::lock_guard lk(io.mu);
    return io.streams.size();
}

}
