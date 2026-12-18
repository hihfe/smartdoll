#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "common/fake_pcm.h"
#include "common/fixture.h"
#include "ipc_internal.h"
#include "stio_internal.h"

using namespace doll::test;

namespace {

std::atomic<int> g_stio_sock{0};

constexpr auto     kDeliveryWait    = std::chrono::milliseconds(2000);
constexpr auto     kStopWatchWindow = std::chrono::milliseconds(200);
constexpr uint32_t kCapturePeriodFrames = 16;
constexpr size_t   kCaptureBlockBytes   = 32;
constexpr size_t   kPlayBlockBytes      = 8;

constexpr uint32_t kBackpressurePeriodFrames = 2048;
constexpr size_t   kBackpressureBlockBytes   = 4096;
constexpr int      kBackpressureFeedCount    = 400;

constexpr size_t   kPartialWriteChunkBytes = 3;
constexpr auto     kEarlyAckWindow = std::chrono::milliseconds(50);
// 16kHz/mono/16bit：160 帧 = 10ms = 320B，640B 为 2 个周期的整块 PCM。
constexpr uint32_t kAlsaPlaybackFrames = 160;
constexpr size_t   kAlsaPlaybackBytes = 640;
constexpr int      kStressBlocks       = 2000;
constexpr uint32_t kStressSeed         = 20261129;
constexpr uint32_t kStressPeriodFrames = 4;
constexpr size_t   kStressBlockBytes   = 8;

std::optional<size_t> first_diff(std::span<const std::byte> actual,
                                 std::span<const std::byte> expected) {
    const size_t common_bytes = std::min(actual.size(), expected.size());
    for (size_t i = 0; i < common_bytes; ++i)
        if (actual[i] != expected[i]) return i;
    if (actual.size() != expected.size()) return common_bytes;
    return std::nullopt;
}

std::string diff_context(const std::optional<size_t>& diff, size_t actual_bytes,
                         size_t expected_bytes) {
    return "首个差异下标=" + (diff ? std::to_string(*diff) : std::string("无")) +
           "，got=" + std::to_string(actual_bytes) + "B，fed=" +
           std::to_string(expected_bytes) + "B";
}

struct StioHarness {
    LoopFixture f;
    TimerPtr    t;
    IpcPtr      ip;
    EventBox    box;
    StreamIoPtr io;
    std::string path;
    PeerId      peer = 0;
    bool        peers_up = false;

    StioHarness() : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)), box(*f.d),
                    io(stio::create(*f.d, *ip)) {
        path = "/tmp/doll-stio-" + std::to_string(::getpid()) + "-" +
               std::to_string(g_stio_sock.fetch_add(1)) + ".sock";
        ipc::listen(*ip, path, box.pipe());
        peer = ipc::connect(*ip, path, box.pipe());
        peers_up = wait_until([&] { return ipc::peer_ids(*ip).size() == 2; }, kDeliveryWait);
    }
    ~StioHarness() {
        stio::stop(*io);
        ipc::stop(*ip);
        ::unlink(path.c_str());
    }

    std::optional<Event> find(EventType type, size_t skip = 0) const {
        size_t matched = 0;
        for (auto& e : box.all())
            if (e.type == type && matched++ == skip) return e;
        return std::nullopt;
    }
};

StreamSpec make_spec(uint8_t dir, uint32_t period_frames) {
    return StreamSpec{dir, "default", AudioFormat{16000, 1, 16, period_frames}};
}

std::vector<std::byte> pattern_block(size_t bytes, uint8_t seed) {
    std::vector<std::byte> block(bytes);
    for (size_t i = 0; i < bytes; ++i) block[i] = std::byte(uint8_t(seed + i));
    return block;
}

std::optional<StreamBlockAck> ack_of(const Event& ev) {
    if (ev.type != kTypeAudioPlayed) return std::nullopt;
    return std::any_cast<StreamBlockAck>(ev.payload);
}

std::vector<std::byte> read_file_bytes(const std::string& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return {};
    std::vector<char> raw((std::istreambuf_iterator<char>(stream)),
                          std::istreambuf_iterator<char>());
    std::vector<std::byte> bytes(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) bytes[i] = std::byte(uint8_t(raw[i]));
    return bytes;
}

class PartialWritePcmShell final : public PcmShell {
public:
    explicit PartialWritePcmShell(size_t max_bytes_per_write)
        : max_bytes_per_write_(max_bytes_per_write) {}

    void hold_after_first_chunk() {
        std::lock_guard lk(mu_);
        hold_after_first_ = true;
    }
    bool wait_for_second_write(std::chrono::milliseconds timeout) {
        std::unique_lock lk(mu_);
        return cv_.wait_for(lk, timeout, [&] { return waiting_second_; });
    }
    void release_writes() {
        {
            std::lock_guard lk(mu_);
            released_ = true;
        }
        cv_.notify_all();
    }

    bool wait(int) override { return true; }
    int readi(std::span<std::byte>) override { return 0; }
    int writei(std::span<const std::byte> input) override {
        std::unique_lock lk(mu_);
        if (hold_after_first_ && !chunks_.empty() && !released_) {
            waiting_second_ = true;
            cv_.notify_all();
            cv_.wait(lk, [&] { return released_; });
        }
        const size_t take = std::min(input.size(), max_bytes_per_write_);
        chunks_.emplace_back(input.begin(), input.begin() + take);
        return int(take);
    }
    void recover(int) override {}

    size_t write_calls() const {
        std::lock_guard lk(mu_);
        return chunks_.size();
    }
    std::vector<std::byte> joined() const {
        std::lock_guard lk(mu_);
        std::vector<std::byte> out;
        for (const auto& chunk : chunks_) out.insert(out.end(), chunk.begin(), chunk.end());
        return out;
    }

private:
    size_t max_bytes_per_write_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool hold_after_first_ = false;
    bool waiting_second_ = false;
    bool released_ = false;
    std::vector<std::vector<std::byte>> chunks_;
};

class ZeroOncePcmShell final : public PcmShell {
public:
    bool wait(int) override { return true; }
    int readi(std::span<std::byte>) override { return 0; }
    int writei(std::span<const std::byte> input) override {
        std::lock_guard lk(mu_);
        ++calls_;
        if (calls_ == 1) return 0;
        landed_.assign(input.begin(), input.end());
        return int(input.size());
    }
    void recover(int) override {}

    size_t write_calls() const {
        std::lock_guard lk(mu_);
        return calls_;
    }
    std::vector<std::byte> landed() const {
        std::lock_guard lk(mu_);
        return landed_;
    }

private:
    mutable std::mutex mu_;
    size_t calls_ = 0;
    std::vector<std::byte> landed_;
};

}

TEST_CASE("05：采集一拍经环投 DataReady，内容/seq/来源保真", "[05]") {
    struct Fx {
        std::unique_ptr<StioHarness> h;
        std::shared_ptr<FakePcmShell> shell;
        DeviceId id = 0;
        std::vector<std::byte> fed;
        std::vector<std::byte> got;
        uint64_t seq = ~0ull;
        PeerId from = 0;
        bool delivered = false;
    };

    auto build_capture_with_one_period = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<StioHarness>();
        const StreamSpec spec = make_spec(kCapture, kCapturePeriodFrames);
        fx->shell = std::make_shared<FakePcmShell>(spec);
        auto shell = fx->shell;
        fx->id = stio::attach(*fx->h->io, spec, fx->h->box.pipe(), fx->h->peer,
                              [shell](const StreamSpec&) -> PcmShellPtr { return shell; });
        fx->fed = pattern_block(kCaptureBlockBytes, 0x20);
        fx->shell->feed(fx->fed);
        return fx;
    };
    auto run_start_and_take_one_block = [](Fx& fx) {
        stio::start(*fx.h->io, fx.id);
        fx.delivered = fx.h->box.wait_type(kTypeIpcDataReady, kDeliveryWait);
        if (auto ev = fx.h->find(kTypeIpcDataReady)) {
            auto view = std::any_cast<DataBlockView>(ev->payload);
            fx.from = view.from;
            fx.seq = view.seq;
            fx.got.assign(static_cast<const std::byte*>(view.data),
                          static_cast<const std::byte*>(view.data) + view.len);
            ipc::release(*fx.h->ip, view);
        }
    };
    auto expect_block_intact = [](const Fx& fx) {
        INFO("等待 DataReady 上限 " << kDeliveryWait.count() << "ms");
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.id != 0);
        REQUIRE(fx.delivered);
        const auto diff = first_diff(fx.got, fx.fed);
        INFO(diff_context(diff, fx.got.size(), fx.fed.size()));
        REQUIRE_FALSE(diff.has_value());
        REQUIRE(fx.seq == 0);
        REQUIRE(fx.from == fx.h->peer);
    };

    auto fx = build_capture_with_one_period();
    run_start_and_take_one_block(*fx);
    expect_block_intact(*fx);
}

TEST_CASE("05：满环背压 dropped>0，release 后恢复投递", "[05]") {
    struct Fx {
        std::unique_ptr<StioHarness> h;
        std::shared_ptr<FakePcmShell> shell;
        DeviceId id = 0;
        std::vector<std::byte> marker;
        uint64_t dropped = 0;
        size_t drained = 0;
        std::vector<std::byte> resumed;
        uint64_t resumed_seq = ~0ull;
    };

    auto build_full_ring_backpressure = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<StioHarness>();
        const StreamSpec spec = make_spec(kCapture, kBackpressurePeriodFrames);
        fx->shell = std::make_shared<FakePcmShell>(spec);
        auto shell = fx->shell;
        fx->id = stio::attach(*fx->h->io, spec, fx->h->box.pipe(), fx->h->peer,
                              [shell](const StreamSpec&) -> PcmShellPtr { return shell; });

        (void)ipc::take_data(*fx->h->ip, fx->h->peer, 0);
        for (int i = 0; i < kBackpressureFeedCount; ++i)
            fx->shell->feed(pattern_block(kBackpressureBlockBytes, uint8_t(i)));
        fx->marker = pattern_block(kBackpressureBlockBytes, 0x5a);
        return fx;
    };
    auto run_fill_then_release = [](Fx& fx) {
        stio::start(*fx.h->io, fx.id);
        wait_until([&] {
            auto info = stio::stream_info(*fx.h->io, fx.id);
            return info && info->dropped > 0;
        }, kDeliveryWait);
        if (auto info = stio::stream_info(*fx.h->io, fx.id)) fx.dropped = info->dropped;
        for (int i = 0; i < kBackpressureFeedCount; ++i) {
            auto v = ipc::take_data(*fx.h->ip, fx.h->peer, 10'000'000);
            if (!v) break;
            ++fx.drained;
            ipc::release(*fx.h->ip, *v);
        }
        fx.shell->feed(fx.marker);
        auto v = ipc::take_data(*fx.h->ip, fx.h->peer, 1'000'000'000);
        if (v) {
            fx.resumed.assign(static_cast<const std::byte*>(v->data),
                              static_cast<const std::byte*>(v->data) + v->len);
            fx.resumed_seq = v->seq;
            ipc::release(*fx.h->ip, *v);
        }
    };
    auto expect_drop_then_resume = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        INFO("背压观测：喂 " << kBackpressureFeedCount << " 拍，环约容 250 拍，dropped 应 >0");
        REQUIRE(fx.dropped > 0);
        REQUIRE(fx.drained > 0);
        const auto diff = first_diff(fx.resumed, fx.marker);
        INFO(diff_context(diff, fx.resumed.size(), fx.marker.size()));
        REQUIRE_FALSE(diff.has_value());
        REQUIRE(fx.resumed_seq == fx.drained);
    };

    auto fx = build_full_ring_backpressure();
    run_fill_then_release(*fx);
    expect_drop_then_resume(*fx);
}

TEST_CASE("05：播放 writei 落壳并以 411 回执对账 seq", "[05]") {
    struct Fx {
        std::unique_ptr<StioHarness> h;
        std::shared_ptr<FakePcmShell> shell;
        DeviceId id = 0;
        std::vector<std::byte> first;
        std::vector<std::byte> second;
        bool started = false;
        bool wrote = false;
        bool played = false;
        std::vector<StreamBlockAck> acks;
        std::vector<std::vector<std::byte>> landed;
    };

    auto build_playback_stream = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<StioHarness>();
        const StreamSpec spec = make_spec(kPlayback, kCapturePeriodFrames);
        fx->shell = std::make_shared<FakePcmShell>(spec);
        auto shell = fx->shell;
        fx->id = stio::attach(*fx->h->io, spec, fx->h->box.pipe(), fx->h->peer,
                              [shell](const StreamSpec&) -> PcmShellPtr { return shell; });
        fx->first = pattern_block(kPlayBlockBytes, 0x01);
        fx->second = pattern_block(kPlayBlockBytes, 0x11);
        return fx;
    };
    auto run_play_two_blocks = [](Fx& fx) {
        fx.started = stio::start(*fx.h->io, fx.id);
        const bool w1 = ipc::write_data(*fx.h->ip, fx.h->peer, fx.first);
        const bool w2 = ipc::write_data(*fx.h->ip, fx.h->peer, fx.second);
        fx.wrote = w1 && w2;
        fx.played = wait_until([&] { return fx.h->box.count(kTypeAudioPlayed) >= 2; }, kDeliveryWait);
        for (auto& e : fx.h->box.all())
            if (auto ack = ack_of(e)) fx.acks.push_back(*ack);
        fx.landed = fx.shell->played();
    };
    auto expect_landed_and_acked_in_order = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.id != 0);
        REQUIRE(fx.started);
        REQUIRE(fx.wrote);
        REQUIRE(fx.played);
        REQUIRE(fx.landed.size() == 2);
        REQUIRE(fx.landed[0] == fx.first);
        REQUIRE(fx.landed[1] == fx.second);
        REQUIRE(fx.acks.size() == 2);
        REQUIRE(fx.acks[0].dev == fx.id);
        REQUIRE(fx.acks[0].seq == 0);
        REQUIRE(fx.acks[1].seq == 1);
    };

    auto fx = build_playback_stream();
    run_play_two_blocks(*fx);
    expect_landed_and_acked_in_order(*fx);
}

TEST_CASE("05：播放壳短写分段续写，整块写完才回 411", "[05]") {
    struct Fx {
        std::unique_ptr<StioHarness> h;
        std::shared_ptr<PartialWritePcmShell> shell;
        DeviceId id = 0;
        std::vector<std::byte> block;
        bool started = false;
        bool wrote = false;
        bool second_started = false;
        bool early_ack = false;
        bool played = false;
        std::vector<std::byte> landed;
        size_t write_calls = 0;
        std::vector<StreamBlockAck> acks;

        ~Fx() {
            if (shell) shell->release_writes();
        }
    };

    // 回归：旧播放循环只调用一次 writei 就释放块，短写时后半块丢失。
    auto build_partial_playback_stream = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<StioHarness>();
        const StreamSpec spec = make_spec(kPlayback, kCapturePeriodFrames);
        fx->shell = std::make_shared<PartialWritePcmShell>(kPartialWriteChunkBytes);
        auto shell = fx->shell;
        fx->id = stio::attach(*fx->h->io, spec, fx->h->box.pipe(), fx->h->peer,
                              [shell](const StreamSpec&) -> PcmShellPtr { return shell; });
        fx->block = pattern_block(kPlayBlockBytes, 0x51);
        return fx;
    };
    auto run_write_block_with_partial_shell = [](Fx& fx) {
        fx.shell->hold_after_first_chunk();
        fx.started = stio::start(*fx.h->io, fx.id);
        fx.wrote = ipc::write_data(*fx.h->ip, fx.h->peer, fx.block);
        fx.second_started = fx.shell->wait_for_second_write(kDeliveryWait);
        fx.early_ack = wait_until([&] { return fx.h->box.count(kTypeAudioPlayed) > 0; },
                                  kEarlyAckWindow);
        fx.shell->release_writes();
        fx.played = fx.h->box.wait_type(kTypeAudioPlayed, kDeliveryWait);
        fx.landed = fx.shell->joined();
        fx.write_calls = fx.shell->write_calls();
        for (auto& e : fx.h->box.all())
            if (auto ack = ack_of(e)) fx.acks.push_back(*ack);
    };
    auto expect_full_block_written_before_ack = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.id != 0);
        REQUIRE(fx.started);
        REQUIRE(fx.wrote);
        REQUIRE(fx.second_started);
        REQUIRE_FALSE(fx.early_ack);
        REQUIRE(fx.played);
        INFO("每次最多写 " << kPartialWriteChunkBytes << "B，块大小 " << fx.block.size()
             << "B，调用次数=" << fx.write_calls);
        const size_t expected_calls =
            (fx.block.size() + kPartialWriteChunkBytes - 1) / kPartialWriteChunkBytes;
        REQUIRE(fx.write_calls >= expected_calls);
        const auto diff = first_diff(fx.landed, fx.block);
        INFO(diff_context(diff, fx.landed.size(), fx.block.size()));
        REQUIRE_FALSE(diff.has_value());
        REQUIRE(fx.acks.size() == 1);
        REQUIRE(fx.acks[0].seq == 0);
    };

    auto fx = build_partial_playback_stream();
    run_write_block_with_partial_shell(*fx);
    expect_full_block_written_before_ack(*fx);
}

TEST_CASE("05：播放壳返回 0 字节时丢弃计数且不投 411，后续块继续", "[05]") {
    struct Fx {
        std::unique_ptr<StioHarness> h;
        std::shared_ptr<ZeroOncePcmShell> shell;
        DeviceId id = 0;
        std::vector<std::byte> first;
        std::vector<std::byte> second;
        bool started = false;
        bool wrote = false;
        bool dropped_seen = false;
        uint64_t dropped = 0;
        bool played = false;
        size_t write_calls = 0;
        std::vector<std::byte> landed;
        std::vector<StreamBlockAck> acks;
    };

    // 回归：旧实现对 writei 返回 0 直接 return true，块被静默吞掉且无 dropped 计数；
    // 新契约：0 字节 = 未消费整块，dropped++，不投 411，后续块继续。
    auto build_zero_once_playback_stream = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<StioHarness>();
        const StreamSpec spec = make_spec(kPlayback, kCapturePeriodFrames);
        fx->shell = std::make_shared<ZeroOncePcmShell>();
        auto shell = fx->shell;
        fx->id = stio::attach(*fx->h->io, spec, fx->h->box.pipe(), fx->h->peer,
                              [shell](const StreamSpec&) -> PcmShellPtr { return shell; });
        fx->first = pattern_block(kPlayBlockBytes, 0x21);
        fx->second = pattern_block(kPlayBlockBytes, 0x41);
        return fx;
    };
    auto run_zero_write_then_second_block = [](Fx& fx) {
        fx.started = stio::start(*fx.h->io, fx.id);
        const bool wrote_first = ipc::write_data(*fx.h->ip, fx.h->peer, fx.first);
        fx.dropped_seen = wait_until([&] {
            auto info = stio::stream_info(*fx.h->io, fx.id);
            return info && info->dropped > 0;
        }, kDeliveryWait);
        if (auto info = stio::stream_info(*fx.h->io, fx.id)) fx.dropped = info->dropped;
        const bool wrote_second = ipc::write_data(*fx.h->ip, fx.h->peer, fx.second);
        fx.wrote = wrote_first && wrote_second;
        fx.played = fx.h->box.wait_type(kTypeAudioPlayed, kDeliveryWait);
        for (auto& e : fx.h->box.all())
            if (auto ack = ack_of(e)) fx.acks.push_back(*ack);
        fx.write_calls = fx.shell->write_calls();
        fx.landed = fx.shell->landed();
    };
    auto expect_zero_dropped_and_next_acked = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.id != 0);
        REQUIRE(fx.started);
        REQUIRE(fx.wrote);
        REQUIRE(fx.dropped_seen);
        REQUIRE(fx.dropped == 1);
        REQUIRE(fx.played);
        REQUIRE(fx.write_calls >= 2);
        const auto diff = first_diff(fx.landed, fx.second);
        INFO(diff_context(diff, fx.landed.size(), fx.second.size()));
        REQUIRE_FALSE(diff.has_value());
        REQUIRE(fx.acks.size() == 1);
        REQUIRE(fx.acks[0].seq == 1);
    };

    auto fx = build_zero_once_playback_stream();
    run_zero_write_then_second_block(*fx);
    expect_zero_dropped_and_next_acked(*fx);
}

TEST_CASE("05：默认 ALSA 播放壳按原样落盘整块 PCM，不叠加默认增益", "[05]") {
    struct Fx {
        std::unique_ptr<StioHarness> h;
        DeviceId id = 0;
        std::string path;
        std::vector<std::byte> block;
        bool started = false;
        bool wrote = false;
        bool played = false;
        size_t ack_count = 0;
        std::vector<std::byte> landed;
        bool had_gain = false;
        std::string old_gain;

        Fx() {
            if (const char* value = std::getenv("DOLL_ALSA_GAIN")) {
                had_gain = true;
                old_gain = value;
                ::unsetenv("DOLL_ALSA_GAIN");
            }
        }
        ~Fx() {
            if (had_gain) ::setenv("DOLL_ALSA_GAIN", old_gain.c_str(), 1);
            if (!path.empty()) ::unlink(path.c_str());
        }
    };

    // 回归：旧默认软件增益 8 会把 ±8000 级 PCM 放大削波，落盘内容与输入不一致。
    auto build_alsa_file_playback = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<StioHarness>();
        fx->path = "/tmp/doll-stio-alsa-" + std::to_string(::getpid()) + "-" +
                   std::to_string(g_stio_sock.fetch_add(1)) + ".raw";
        const StreamSpec spec{kPlayback, "file:" + fx->path,
                              AudioFormat{16000, 1, 16, kAlsaPlaybackFrames}};
        fx->id = stio::attach(*fx->h->io, spec, fx->h->box.pipe(), fx->h->peer,
                              stio::default_pcm_factory());
        fx->block = pattern_block(kAlsaPlaybackBytes, 0x33);
        return fx;
    };
    auto run_play_then_stop = [](Fx& fx) {
        fx.started = stio::start(*fx.h->io, fx.id);
        fx.wrote = ipc::write_data(*fx.h->ip, fx.h->peer, fx.block);
        fx.played = fx.h->box.wait_type(kTypeAudioPlayed, kDeliveryWait);
        fx.ack_count = fx.h->box.count(kTypeAudioPlayed);
        stio::stop(*fx.h->io);
        fx.landed = read_file_bytes(fx.path);
    };
    auto expect_exact_pcm_landed = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.id != 0);
        REQUIRE(fx.started);
        REQUIRE(fx.wrote);
        REQUIRE(fx.played);
        REQUIRE(fx.ack_count == 1);
        const auto diff = first_diff(fx.landed, fx.block);
        INFO(diff_context(diff, fx.landed.size(), fx.block.size()));
        REQUIRE_FALSE(diff.has_value());
    };

    auto fx = build_alsa_file_playback();
    run_play_then_stop(*fx);
    expect_exact_pcm_landed(*fx);
}

TEST_CASE("05：播放 writei 失败 recover + 412，流不中断", "[05]") {
    struct Fx {
        std::unique_ptr<StioHarness> h;
        std::shared_ptr<FakePcmShell> shell;
        DeviceId id = 0;
        std::vector<std::byte> bad;
        std::vector<std::byte> good;
        bool saw_xrun = false;
        bool saw_played = false;
        uint64_t xrun_count = 0;
        std::vector<std::vector<std::byte>> landed;
        std::vector<StreamBlockAck> acks;
    };

    auto build_playback_with_armed_failure = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<StioHarness>();
        const StreamSpec spec = make_spec(kPlayback, kCapturePeriodFrames);
        fx->shell = std::make_shared<FakePcmShell>(spec);
        auto shell = fx->shell;
        fx->id = stio::attach(*fx->h->io, spec, fx->h->box.pipe(), fx->h->peer,
                              [shell](const StreamSpec&) -> PcmShellPtr { return shell; });
        fx->shell->fail_next_write(-EPIPE);
        fx->bad = pattern_block(kPlayBlockBytes, 0x31);
        fx->good = pattern_block(kPlayBlockBytes, 0x41);
        return fx;
    };
    auto run_fail_then_recover = [](Fx& fx) {
        stio::start(*fx.h->io, fx.id);
        (void)ipc::write_data(*fx.h->ip, fx.h->peer, fx.bad);
        fx.saw_xrun = fx.h->box.wait_type(kTypeStreamXrun, kDeliveryWait);
        if (auto ev = fx.h->find(kTypeStreamXrun))
            fx.xrun_count = std::any_cast<StreamHealth>(ev->payload).xruns;
        (void)ipc::write_data(*fx.h->ip, fx.h->peer, fx.good);
        fx.saw_played = fx.h->box.wait_type(kTypeAudioPlayed, kDeliveryWait);
        fx.landed = fx.shell->played();
        for (auto& e : fx.h->box.all())
            if (auto ack = ack_of(e)) fx.acks.push_back(*ack);
    };
    auto expect_recovered_and_continued = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.saw_xrun);
        REQUIRE(fx.saw_played);
        REQUIRE(fx.xrun_count == 1);
        REQUIRE(fx.shell->recover_count() == 1);
        REQUIRE(fx.shell->last_recover_err() == -EPIPE);
        REQUIRE(fx.landed.size() == 1);
        REQUIRE(fx.landed[0] == fx.good);
        REQUIRE(fx.acks.size() == 1);
        REQUIRE(fx.acks[0].seq == 1);
    };

    auto fx = build_playback_with_armed_failure();
    run_fail_then_recover(*fx);
    expect_recovered_and_continued(*fx);
}

TEST_CASE("05：采集 readi 失败 recover + 412，流不中断", "[05]") {
    struct Fx {
        std::unique_ptr<StioHarness> h;
        std::shared_ptr<FakePcmShell> shell;
        DeviceId id = 0;
        std::vector<std::byte> fed;
        bool saw_xrun = false;
        bool saw_block = false;
        uint64_t xrun_count = 0;
        std::vector<std::byte> got;
    };

    auto build_capture_with_armed_failure = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<StioHarness>();
        const StreamSpec spec = make_spec(kCapture, kCapturePeriodFrames);
        fx->shell = std::make_shared<FakePcmShell>(spec);
        auto shell = fx->shell;
        fx->id = stio::attach(*fx->h->io, spec, fx->h->box.pipe(), fx->h->peer,
                              [shell](const StreamSpec&) -> PcmShellPtr { return shell; });
        fx->shell->fail_next_read(-EPIPE);
        fx->fed = pattern_block(kCaptureBlockBytes, 0x61);
        fx->shell->feed(fx->fed);
        return fx;
    };
    auto run_fail_then_recover = [](Fx& fx) {
        stio::start(*fx.h->io, fx.id);
        fx.saw_xrun = fx.h->box.wait_type(kTypeStreamXrun, kDeliveryWait);
        if (auto ev = fx.h->find(kTypeStreamXrun))
            fx.xrun_count = std::any_cast<StreamHealth>(ev->payload).xruns;
        fx.saw_block = fx.h->box.wait_type(kTypeIpcDataReady, kDeliveryWait);
        if (auto ev = fx.h->find(kTypeIpcDataReady)) {
            auto view = std::any_cast<DataBlockView>(ev->payload);
            fx.got.assign(static_cast<const std::byte*>(view.data),
                          static_cast<const std::byte*>(view.data) + view.len);
            ipc::release(*fx.h->ip, view);
        }
    };
    auto expect_recovered_and_continued = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        INFO("等待 412/DataReady 上限 " << kDeliveryWait.count() << "ms");
        REQUIRE(fx.saw_xrun);
        REQUIRE(fx.saw_block);
        REQUIRE(fx.xrun_count == 1);
        REQUIRE(fx.shell->recover_count() == 1);
        REQUIRE(fx.shell->last_recover_err() == -EPIPE);
        const auto diff = first_diff(fx.got, fx.fed);
        INFO(diff_context(diff, fx.got.size(), fx.fed.size()));
        REQUIRE_FALSE(diff.has_value());
    };

    auto fx = build_capture_with_armed_failure();
    run_fail_then_recover(*fx);
    expect_recovered_and_continued(*fx);
}

TEST_CASE("05：stop 收尾——worker 线程 join 后环不再写入", "[05]") {
    struct Fx {
        std::unique_ptr<StioHarness> h;
        std::shared_ptr<FakePcmShell> shell;
        DeviceId id = 0;
        std::vector<std::byte> first;
        bool delivered = false;
        int reads_before = 0;
        bool leaked_writes = false;
        bool resumed = true;
    };

    auto build_running_capture = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<StioHarness>();
        const StreamSpec spec = make_spec(kCapture, kCapturePeriodFrames);
        fx->shell = std::make_shared<FakePcmShell>(spec);
        auto shell = fx->shell;
        fx->id = stio::attach(*fx->h->io, spec, fx->h->box.pipe(), fx->h->peer,
                              [shell](const StreamSpec&) -> PcmShellPtr { return shell; });
        fx->first = pattern_block(kCaptureBlockBytes, 0x71);
        fx->shell->feed(fx->first);
        return fx;
    };
    auto run_stop_then_probe_ring = [](Fx& fx) {
        stio::start(*fx.h->io, fx.id);
        fx.delivered = fx.h->box.wait_type(kTypeIpcDataReady, kDeliveryWait);
        if (auto ev = fx.h->find(kTypeIpcDataReady)) {
            auto view = std::any_cast<DataBlockView>(ev->payload);
            ipc::release(*fx.h->ip, view);
        }
        stio::stop(*fx.h->io);
        fx.reads_before = fx.shell->readi_count();
        for (int i = 0; i < 5; ++i)
            fx.shell->feed(pattern_block(kCaptureBlockBytes, uint8_t(0x80 + i)));

        fx.leaked_writes = wait_until([&] { return fx.shell->readi_count() > fx.reads_before; },
                                      kStopWatchWindow);
        auto v = ipc::take_data(*fx.h->ip, fx.h->peer, 0);
        fx.resumed = v.has_value();
        if (v) ipc::release(*fx.h->ip, *v);
    };
    auto expect_no_worker_left = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.id != 0);
        INFO("等待首拍 DataReady 上限 " << kDeliveryWait.count() << "ms");
        REQUIRE(fx.delivered);
        INFO("stop 后观察窗口 " << kStopWatchWindow.count() << "ms 内不应再读壳/写环");
        REQUIRE_FALSE(fx.leaked_writes);
        REQUIRE_FALSE(fx.resumed);
    };

    auto fx = build_running_capture();
    run_stop_then_probe_ring(*fx);
    expect_no_worker_left(*fx);
}

TEST_CASE("05：stop 后门面一律拒绝（attach/start/detach）", "[05]") {
    struct Fx {
        std::unique_ptr<StioHarness> h;
        DeviceId id = 0;
        size_t count_after = 1;
        bool started_after = true;
        DeviceId reattached = 1;
    };

    auto build_stopped_facade = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<StioHarness>();
        const StreamSpec spec = make_spec(kCapture, kCapturePeriodFrames);
        auto shell = std::make_shared<FakePcmShell>(spec);
        fx->id = stio::attach(*fx->h->io, spec, fx->h->box.pipe(), fx->h->peer,
                              [shell](const StreamSpec&) -> PcmShellPtr { return shell; });
        stio::stop(*fx->h->io);
        return fx;
    };
    auto run_probe_after_stop = [](Fx& fx) {
        fx.reattached = stio::attach(*fx.h->io, make_spec(kCapture, kCapturePeriodFrames),
                                     fx.h->box.pipe(), fx.h->peer,
                                     [](const StreamSpec& s) -> PcmShellPtr {
                                         return std::make_shared<FakePcmShell>(s);
                                     });
        fx.started_after = stio::start(*fx.h->io, fx.id);
        stio::detach(*fx.h->io, fx.id);
        fx.count_after = stio::stream_count(*fx.h->io);
    };
    auto expect_live_gate_closed = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.id != 0);
        REQUIRE(fx.reattached == 0);
        REQUIRE_FALSE(fx.started_after);
        REQUIRE(fx.count_after == 0);
    };

    auto fx = build_stopped_facade();
    run_probe_after_stop(*fx);
    expect_live_gate_closed(*fx);
}

TEST_CASE("05：两条播放流的 411 各回各的 events 管道", "[05]") {
    struct Fx {
        std::unique_ptr<StioHarness> h;
        std::unique_ptr<EventBox> box2;
        std::shared_ptr<FakePcmShell> shell_a;
        std::shared_ptr<FakePcmShell> shell_b;
        std::vector<PeerId> ids;
        DeviceId a = 0;
        DeviceId b = 0;
        std::vector<std::byte> block;
        bool played_a = false;
        bool played_b = false;
        std::optional<StreamBlockAck> ack_a;
        std::optional<StreamBlockAck> ack_b;
        size_t count_a = 0;
        size_t count_b = 0;
    };

    auto build_two_playback_targets = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<StioHarness>();
        fx->box2 = std::make_unique<EventBox>(*fx->h->f.d);
        fx->ids = ipc::peer_ids(*fx->h->ip);
        const StreamSpec spec = make_spec(kPlayback, kCapturePeriodFrames);
        fx->shell_a = std::make_shared<FakePcmShell>(spec);
        fx->shell_b = std::make_shared<FakePcmShell>(spec);
        if (fx->ids.size() == 2) {
            auto sa = fx->shell_a;
            auto sb = fx->shell_b;
            fx->a = stio::attach(*fx->h->io, spec, fx->h->box.pipe(), fx->ids[0],
                                 [sa](const StreamSpec&) -> PcmShellPtr { return sa; });
            fx->b = stio::attach(*fx->h->io, spec, fx->box2->pipe(), fx->ids[1],
                                 [sb](const StreamSpec&) -> PcmShellPtr { return sb; });
        }
        fx->block = pattern_block(kPlayBlockBytes, 0x91);
        return fx;
    };
    auto run_play_one_block_each = [](Fx& fx) {
        if (fx.ids.size() != 2) return;
        (void)stio::start(*fx.h->io, fx.a);
        (void)stio::start(*fx.h->io, fx.b);
        (void)ipc::write_data(*fx.h->ip, fx.ids[0], fx.block);
        (void)ipc::write_data(*fx.h->ip, fx.ids[1], fx.block);
        fx.played_a = fx.h->box.wait_type(kTypeAudioPlayed, kDeliveryWait);
        fx.played_b = fx.box2->wait_type(kTypeAudioPlayed, kDeliveryWait);
        if (auto ev = fx.h->find(kTypeAudioPlayed)) fx.ack_a = ack_of(*ev);
        for (auto& e : fx.box2->all())
            if (auto ack = ack_of(e)) { fx.ack_b = ack; break; }
        fx.count_a = fx.h->box.count(kTypeAudioPlayed);
        fx.count_b = fx.box2->count(kTypeAudioPlayed);
    };
    auto expect_pipes_isolated = [](const Fx& fx) {
        REQUIRE(fx.ids.size() == 2);
        REQUIRE(fx.a != 0);
        REQUIRE(fx.b != 0);
        REQUIRE(fx.played_a);
        REQUIRE(fx.played_b);
        REQUIRE(fx.count_a == 1);
        REQUIRE(fx.count_b == 1);
        REQUIRE(fx.ack_a.has_value());
        REQUIRE(fx.ack_b.has_value());
        REQUIRE(fx.ack_a->dev == fx.a);
        REQUIRE(fx.ack_b->dev == fx.b);
    };

    auto fx = build_two_playback_targets();
    run_play_one_block_each(*fx);
    expect_pipes_isolated(*fx);
}

TEST_CASE("05：采集→环→拉取 2000 拍并发对账（seed=20261129，无丢失无重复）", "[05]") {
    struct Fx {
        std::unique_ptr<StioHarness> h;
        std::shared_ptr<FakePcmShell> shell;
        DeviceId id = 0;
        std::thread consumer;
        std::atomic<size_t> received_count{0};
        std::atomic<size_t> bad_index{std::numeric_limits<size_t>::max()};
        std::atomic<bool> stalled_flag{false};
        size_t received = 0;
        size_t first_bad = std::numeric_limits<size_t>::max();
        bool stalled = false;
        uint64_t dropped = ~0ull;
    };

    auto build_pull_consumer_stream = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<StioHarness>();
        const StreamSpec spec = make_spec(kCapture, kStressPeriodFrames);
        fx->shell = std::make_shared<FakePcmShell>(spec);
        auto shell = fx->shell;
        fx->id = stio::attach(*fx->h->io, spec, fx->h->box.pipe(), fx->h->peer,
                              [shell](const StreamSpec&) -> PcmShellPtr { return shell; });
        (void)ipc::take_data(*fx->h->ip, fx->h->peer, 0);
        return fx;
    };
    auto run_feed_and_drain_concurrently = [](Fx& fx) {
        stio::start(*fx.h->io, fx.id);
        fx.consumer = std::thread([&fx] {
            std::mt19937 jitter(kStressSeed);
            size_t expect = 0;
            int idle = 0;
            while (expect < size_t(kStressBlocks)) {
                std::this_thread::sleep_for(std::chrono::microseconds(jitter() % 50));
                auto v = ipc::take_data(*fx.h->ip, fx.h->peer, 1'000'000'000);
                if (!v) {
                    if (++idle >= 3) { fx.stalled_flag = true; return; }
                    continue;
                }
                idle = 0;
                const std::span<const std::byte> got(static_cast<const std::byte*>(v->data),
                                                     v->len);
                const auto want = pattern_block(kStressBlockBytes, uint8_t(expect));
                if (v->seq != expect || first_diff(got, want).has_value()) {
                    const size_t prev = fx.bad_index.load();
                    if (expect < prev) fx.bad_index.store(expect);
                }
                ipc::release(*fx.h->ip, *v);
                fx.received_count.fetch_add(1);
                ++expect;
            }
        });
        std::mt19937 jitter(kStressSeed + 1);
        for (int i = 0; i < kStressBlocks; ++i) {
            fx.shell->feed(pattern_block(kStressBlockBytes, uint8_t(i)));
            std::this_thread::sleep_for(std::chrono::microseconds(jitter() % 50));
        }
        fx.consumer.join();
        fx.received = fx.received_count.load();
        fx.first_bad = fx.bad_index.load();
        fx.stalled = fx.stalled_flag.load();
        if (auto info = stio::stream_info(*fx.h->io, fx.id)) fx.dropped = info->dropped;
    };
    auto expect_all_blocks_in_order = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.id != 0);
        INFO("并发对账 " << kStressBlocks << " 拍，seed=" << kStressSeed
             << "，实际收到=" << fx.received);
        REQUIRE_FALSE(fx.stalled);
        REQUIRE(fx.received == size_t(kStressBlocks));
        INFO("首个错序/错内容下标=" << fx.first_bad
             << "（哨兵=" << std::numeric_limits<size_t>::max() << "）");
        REQUIRE(fx.first_bad == std::numeric_limits<size_t>::max());
        INFO("容量核对：" << kStressBlocks << " 拍 × 32B 帧 = 64000B < 1MiB 环容，丢块应为 0");
        REQUIRE(fx.dropped == 0);
    };

    auto fx = build_pull_consumer_stream();
    run_feed_and_drain_concurrently(*fx);
    expect_all_blocks_in_order(*fx);
}

TEST_CASE("05：采集不可恢复错误置死 + 403，之后 start 拒绝", "[05]") {
    struct Fx {
        std::unique_ptr<StioHarness> h;
        std::shared_ptr<FakePcmShell> shell;
        DeviceId id = 0;
        bool got_dead = false;
        bool got_xrun = false;
        bool started_after = true;
        bool dead_info = false;
    };

    auto build_capture_stream = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<StioHarness>();
        const StreamSpec spec = make_spec(kCapture, kCapturePeriodFrames);
        fx->shell = std::make_shared<FakePcmShell>(spec);
        auto shell = fx->shell;
        fx->id = stio::attach(*fx->h->io, spec, fx->h->box.pipe(), fx->h->peer,
                              [shell](const StreamSpec&) -> PcmShellPtr { return shell; });
        return fx;
    };
    auto run_fatal_read = [](Fx& fx) {
        stio::start(*fx.h->io, fx.id);
        fx.shell->fail_next_read(-ENODEV);
        fx.got_dead = fx.h->box.wait_type(kTypeDeviceDead, kDeliveryWait);
        fx.got_xrun = fx.h->box.count(kTypeStreamXrun) != 0;
        fx.started_after = stio::start(*fx.h->io, fx.id);
        if (auto info = stio::stream_info(*fx.h->io, fx.id)) fx.dead_info = info->dead;
    };
    auto expect_device_dead = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.id != 0);
        REQUIRE(fx.got_dead);
        REQUIRE_FALSE(fx.got_xrun);
        REQUIRE_FALSE(fx.started_after);
        REQUIRE(fx.dead_info);
    };

    auto fx = build_capture_stream();
    run_fatal_read(*fx);
    expect_device_dead(*fx);
}
