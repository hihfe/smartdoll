// 06 机制测（01 事件循环 + 02 环回 + 04 定时 + 06 门面全真跑，ASR/TTS/LLM 三引擎换 mock）：
// ASR 切句/丢块/取消/失败、LLM 流式/首增量超时/断连/坏流/取消、TTS 出块/取消/失败、
// 同引擎串行与 64 流 × 1000 拍并发对账、stop 在飞任务 kBroken 结案。
// 全部用例为 Arrange-Act-Assert 三段式，每段一个具名函数（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "ai.h"
#include "ai_internal.h"
#include "common/fixture.h"
#include "common/llm_injector.h"
#include "ipc_internal.h"

using namespace doll::test;

namespace {

std::atomic<int> g_ai_sock{0};

constexpr auto kWait = std::chrono::milliseconds(3000);
constexpr auto kStressWait = std::chrono::milliseconds(20000);
constexpr uint32_t kStreamCount = 64;
constexpr uint32_t kBlocksPerStream = 1000;
constexpr size_t kStressBlockSamples = 8;   // 8 × 2B = 16B/拍；1000 拍恰为整句上限

VoiceMeta meta_for(uint32_t sequence, bool is_final) {
    VoiceMeta meta{};
    meta.sample_rate = 16000;
    meta.channels = 1;
    meta.bits_per_sample = 16;
    meta.sequence = sequence;
    meta.is_final = is_final ? 1 : 0;
    return meta;
}

std::vector<uint8_t> pcm_block(size_t samples, int16_t value) {
    std::vector<uint8_t> out;
    out.reserve(samples * 2);
    for (size_t i = 0; i < samples; ++i) {
        out.push_back(uint8_t(uint16_t(value) & 0xff));
        out.push_back(uint8_t(uint16_t(value) >> 8));
    }
    return out;
}

std::span<const std::byte> as_bytes(const std::vector<uint8_t>& pcm) {
    return std::span<const std::byte>(reinterpret_cast<const std::byte*>(pcm.data()), pcm.size());
}

struct MockAsr : AsrEngine {
    std::atomic<int> calls{0};
    std::atomic<int> concurrent{0};
    std::atomic<int> max_concurrent{0};
    std::atomic<int> delay_ms{0};
    std::atomic<int> err{0};
    std::atomic<uint32_t> last_rate{0};
    std::atomic<uint16_t> last_channels{0};
    std::atomic<uint16_t> last_bits{0};
    std::string text = "hello";

    std::expected<AsrDecoded, int32_t> decode(std::span<const std::byte>,
                                                  const AudioFormat& fmt) override {
        last_rate.store(fmt.sample_rate);
        last_channels.store(fmt.channels);
        last_bits.store(fmt.bits_per_sample);
        const int running = concurrent.fetch_add(1) + 1;
        int seen = max_concurrent.load();
        while (running > seen &&
               !max_concurrent.compare_exchange_weak(seen, running)) {
        }
        if (delay_ms.load() > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms.load()));
        calls.fetch_add(1);
        concurrent.fetch_sub(1);
        if (err.load() != 0) return std::unexpected(err.load());
        return AsrDecoded{text, 0.9f};
    }
};

struct MockTts : TtsEngine {
    std::atomic<bool> gate{true};
    std::atomic<int> block_count{3};
    std::atomic<int> block_bytes{4};
    std::atomic<int> err{0};
    std::atomic<int> delay_ms{0};
    std::atomic<int> concurrent{0};
    std::atomic<int> max_concurrent{0};
    AudioFormat native{16000, 1, 16, 0};

    AudioFormat format() const override { return native; }

    std::expected<void, int32_t> synthesize(std::string_view, const TtsSpec&,
                                            const TtsBlockSink& emit) override {
        const int running = concurrent.fetch_add(1) + 1;
        int seen = max_concurrent.load();
        while (running > seen && !max_concurrent.compare_exchange_weak(seen, running)) {
        }
        if (delay_ms.load() > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms.load()));
        while (!gate.load()) std::this_thread::yield();
        const int count = block_count.load();
        const int bytes = block_bytes.load();
        for (int i = 0; i < count; ++i) {
            TtsBlock block;
            block.pcm.assign(size_t(bytes), std::byte(uint8_t(i)));
            block.is_final = (i == count - 1);
            if (!emit(std::move(block))) {
                concurrent.fetch_sub(1);
                return {};
            }
        }
        concurrent.fetch_sub(1);
        if (err.load() != 0) return std::unexpected(err.load());
        return {};
    }
};

struct MockKws : KwsEngine {
    std::atomic<int> calls{0};
    std::atomic<int> trigger_at{1};   // 第 N 次 accept 起触发
    std::atomic<int> err{0};
    std::atomic<int> resets{0};
    std::string keyword = "小希";

    std::expected<std::optional<KwsHit>, int32_t> accept(std::span<const std::byte>,
                                                         const AudioFormat&) override {
        const int n = calls.fetch_add(1) + 1;
        if (err.load() != 0) return std::unexpected(err.load());
        if (n >= trigger_at.load()) return std::optional<KwsHit>{KwsHit{keyword, 0.9f}};
        return std::optional<KwsHit>{};
    }

    void reset() override { resets.fetch_add(1); }
};

struct AiHarness {
    LoopFixture f;
    TimerPtr    t;
    IpcPtr      ip;
    EventBox    box;
    std::shared_ptr<MockAsr> asr = std::make_shared<MockAsr>();
    std::shared_ptr<MockTts> tts = std::make_shared<MockTts>();
    std::shared_ptr<MockKws> kws = std::make_shared<MockKws>();
    LlmInjector llm;
    ai::AiPtr   ai;
    std::string path;
    PeerId      peer = 0;
    bool        peers_up = false;

    AiHarness(bool with_asr = true, bool with_tts = true, bool with_data_peer = true,
              bool with_kws = false)
        : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)), box(*f.d) {
        path = "/tmp/doll-ai-" + std::to_string(::getpid()) + "-" +
               std::to_string(g_ai_sock.fetch_add(1)) + ".sock";
        ipc::listen(*ip, path, box.pipe());
        peer = ipc::connect(*ip, path, box.pipe());
        peers_up = wait_until([&] { return ipc::peer_ids(*ip).size() == 2; }, kWait);
        AiDeps deps;
        if (with_asr) deps.asr = asr;
        if (with_tts) deps.tts = tts;
        if (with_kws) deps.kws = kws;
        deps.llm_endpoint.addr = "test";   // 非空 + net=nullptr = 事件注入模式
        deps.data_peer = with_data_peer ? peer : 0;
        ai = ai::create(*f.d, *t, *ip, std::move(deps));
        llm.d = f.d.get();
        llm.events = ai::inbox(*ai);
    }

    ~AiHarness() {
        ai::stop(*ai);
        tts->gate.store(true);   // 放行可能还在 gate 上的 mock TTS
        ai.reset();
        ipc::stop(*ip);
        ::unlink(path.c_str());
    }

    std::optional<Event> find(EventType type, size_t skip = 0) const {
        size_t matched = 0;
        for (const auto& ev : box.all())
            if (ev.type == type && matched++ == skip) return ev;
        return std::nullopt;
    }

    void feed(uint32_t src, uint32_t sequence, bool is_final,
              std::span<const uint8_t> pcm = {}) {
        const std::vector<uint8_t> fallback = pcm_block(8, 1000);
        const std::span<const uint8_t> data =
            pcm.empty() ? std::span<const uint8_t>(fallback) : pcm;
        ai::feed_audio(*ai, src, meta_for(sequence, is_final),
                       as_bytes(std::vector<uint8_t>(data.begin(), data.end())));
    }
};

AsrSpec make_asr_spec(uint32_t src, uint8_t seg_mode) {
    return AsrSpec{src, AudioFormat{16000, 1, 16, 160}, seg_mode, "zh"};
}

TtsSpec make_tts_spec(uint32_t route) {
    return TtsSpec{route, AudioFormat{16000, 1, 16, 4}, "default"};
}

// 长块回归：40s 单声道 16bit ≈ 1.28MB，超过 1MiB 环容量，必须靠背压写满。
constexpr uint32_t kLongTtsSeconds = 40;
constexpr uint32_t kLongTtsRate = 16000;
constexpr uint32_t kLongTtsPeriodFrames = 1600;
constexpr uint64_t kLongTtsPcmBytes = uint64_t(kLongTtsRate) * 2 * kLongTtsSeconds;

TtsSpec make_long_tts_spec(uint32_t route) {
    return TtsSpec{route, AudioFormat{kLongTtsRate, 1, 16, kLongTtsPeriodFrames}, "default"};
}

// 拉取态读者：TTS 写环期间持续取块并归还，模拟 05 播放线程，验证环满时不会丢块。
struct TtsDrainer {
    AiHarness& h;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> bytes{0};
    std::atomic<uint32_t> blocks{0};
    std::thread thread;

    explicit TtsDrainer(AiHarness& harness) : h(harness) {
        (void)ipc::take_data(*h.ip, h.peer, 0);   // 先转拉取态，块只经 take_data 交付
        thread = std::thread([this] { drain(); });
    }
    ~TtsDrainer() {
        stop.store(true, std::memory_order_relaxed);
        if (thread.joinable()) thread.join();
    }

    void drain() {
        while (!stop.load(std::memory_order_relaxed)) {
            if (auto view = ipc::take_data(*h.ip, h.peer, 1'000'000)) {
                bytes.fetch_add(view->len, std::memory_order_relaxed);
                blocks.fetch_add(1, std::memory_order_relaxed);
                ipc::release(*h.ip, *view);
            }
        }
    }
};

LlmRequest make_llm_request() {
    return LlmRequest{R"({"role":"user","content":"hi"})", R"({"temperature":0.2})"};
}

std::vector<SpeechSeg> segs_of(const EventBox& box, EventType type) {
    std::vector<SpeechSeg> out;
    for (const auto& ev : box.all())
        if (ev.type == type) out.push_back(std::any_cast<SpeechSeg>(ev.payload));
    return out;
}

std::vector<AsrResult> asr_results_of(const EventBox& box) {
    std::vector<AsrResult> out;
    for (const auto& ev : box.all())
        if (ev.type == kTypeAsrFinal) out.push_back(std::any_cast<AsrResult>(ev.payload));
    return out;
}

std::vector<LlmDelta> deltas_of(const EventBox& box) {
    std::vector<LlmDelta> out;
    for (const auto& ev : box.all())
        if (ev.type == kTypeLlmDelta) out.push_back(std::any_cast<LlmDelta>(ev.payload));
    return out;
}

struct PcmBlock {
    VoiceBlockHeader       header{};
    std::vector<uint8_t>       payload;
};

std::vector<PcmBlock> pcm_blocks_of(AiHarness& h) {
    std::vector<PcmBlock> out;
    for (const auto& ev : h.box.all()) {
        if (ev.type != kTypeIpcDataReady) continue;
        auto view = std::any_cast<DataBlockView>(ev.payload);
        PcmBlock block;
        std::memcpy(&block.header, view.data, sizeof(block.header));
        const uint8_t* pcm = static_cast<const uint8_t*>(view.data) + sizeof(block.header);
        block.payload.assign(pcm, pcm + block.header.pcm_len);
        out.push_back(std::move(block));
        ipc::release(*h.ip, view);
    }
    return out;
}

}  // namespace

TEST_CASE("06：上游切句两句话各产一次边界与一次 AsrFinal（seg_seq 0/1）", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool got_finals = false;
        std::vector<SpeechSeg> begins;
        std::vector<SpeechSeg> ends;
        std::vector<AsrResult> finals;
    };

    auto build_upstream_stream = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->task = ai::asr_open(*fx->h->ai, make_asr_spec(7, kSegUpstream), fx->h->box.pipe());
        return fx;
    };
    auto run_feed_two_sentences = [](Fx& fx) {
        uint32_t seq = 0;
        for (int sentence = 0; sentence < 2; ++sentence) {
            for (int block = 0; block < 3; ++block) {
                const bool last = block == 2;
                fx.h->feed(7, seq++, last);
            }
        }
        fx.got_finals = wait_until([&] { return fx.h->box.count(kTypeAsrFinal) == 2; }, kWait);
        fx.begins = segs_of(fx.h->box, kTypeSpeechBegin);
        fx.ends = segs_of(fx.h->box, kTypeSpeechEnd);
        fx.finals = asr_results_of(fx.h->box);
        std::sort(fx.finals.begin(), fx.finals.end(),
                  [](const AsrResult& a, const AsrResult& b) { return a.seg_seq < b.seg_seq; });
    };
    auto expect_two_segments = [](const Fx& fx) {
        REQUIRE(fx.h->peers_up);
        REQUIRE(fx.task != 0);
        REQUIRE(fx.got_finals);
        REQUIRE(fx.begins.size() == 2);
        REQUIRE(fx.ends.size() == 2);
        REQUIRE(fx.finals.size() == 2);
        REQUIRE(fx.finals[0].seg_seq == 0);
        REQUIRE(fx.finals[1].seg_seq == 1);
        REQUIRE(fx.finals[0].text == "hello");
    };

    auto fx = build_upstream_stream();
    run_feed_two_sentences(*fx);
    expect_two_segments(*fx);
}

TEST_CASE("06：VAD 自切——有声开始、尾静音 300ms 收整句", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool got_final = false;
        std::vector<SpeechSeg> begins;
        std::vector<SpeechSeg> ends;
    };

    constexpr uint32_t kSilenceBlocksAtCut = 30;

    auto build_vad_stream = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->task = ai::asr_open(*fx->h->ai, make_asr_spec(7, kSegVad), fx->h->box.pipe());
        return fx;
    };
    auto run_voice_then_silence = [](Fx& fx) {
        uint32_t seq = 0;
        fx.h->feed(7, seq++, false, pcm_block(160, 2000));
        for (uint32_t i = 0; i < kSilenceBlocksAtCut; ++i)
            fx.h->feed(7, seq++, false, pcm_block(160, 0));
        fx.got_final = wait_until([&] { return fx.h->box.count(kTypeAsrFinal) == 1; }, kWait);
        fx.begins = segs_of(fx.h->box, kTypeSpeechBegin);
        fx.ends = segs_of(fx.h->box, kTypeSpeechEnd);
    };
    auto expect_one_segment = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.got_final);
        REQUIRE(fx.begins.size() == 1);
        REQUIRE(fx.ends.size() == 1);
        REQUIRE(fx.begins[0].seg_seq == 0);
        REQUIRE(fx.ends[0].seg_seq == 0);
    };

    auto fx = build_vad_stream();
    run_voice_then_silence(*fx);
    expect_one_segment(*fx);
}

TEST_CASE("06：入流 sequence 跳号报 kLost，整句作废不产 AsrFinal", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool got_error = false;
        std::optional<AiErrorInfo> error;
        size_t finals = 1;
    };

    auto build_stream = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->task = ai::asr_open(*fx->h->ai, make_asr_spec(7, kSegUpstream), fx->h->box.pipe());
        return fx;
    };
    auto run_feed_with_gap = [](Fx& fx) {
        fx.h->feed(7, 0, false);
        fx.h->feed(7, 2, true);   // seq 1 被丢
        fx.got_error = wait_until([&] { return fx.h->box.count(kTypeAiError) == 1; }, kWait);
        if (auto ev = fx.h->find(kTypeAiError))
            fx.error = std::any_cast<AiErrorInfo>(ev->payload);
        fx.finals = fx.h->box.count(kTypeAsrFinal);
    };
    auto expect_lost_segment_voided = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.got_error);
        REQUIRE(fx.error.has_value());
        REQUIRE(fx.error->err == int32_t(AiErr::kLost));
        REQUIRE(fx.finals == 0);
    };

    auto fx = build_stream();
    run_feed_with_gap(*fx);
    expect_lost_segment_voided(*fx);
}

TEST_CASE("06：ASR 取消后迟到代跑回流丢弃，不产 AsrFinal 且回 501", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool cancelled = false;
        bool late_seen = false;
        size_t finals = 1;
        uint64_t late = 0;
    };

    auto build_slow_decode_stream = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->h->asr->delay_ms.store(50);
        fx->task = ai::asr_open(*fx->h->ai, make_asr_spec(7, kSegUpstream), fx->h->box.pipe());
        return fx;
    };
    auto run_feed_then_cancel = [](Fx& fx) {
        fx.h->feed(7, 0, true);
        fx.h->box.wait_type(kTypeSpeechEnd, kWait);
        fx.cancelled = ai::cancel(*fx.h->ai, fx.task);
        fx.late_seen = wait_until([&] { return ai::late_drops(*fx.h->ai) >= 1; }, kWait);
        fx.finals = fx.h->box.count(kTypeAsrFinal);
        fx.late = ai::late_drops(*fx.h->ai);
    };
    auto expect_late_result_dropped = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.cancelled);
        REQUIRE(fx.late_seen);
        REQUIRE(fx.late >= 1);
        REQUIRE(fx.finals == 0);
        REQUIRE(fx.h->box.count(kTypeAiCancelDone) == 1);
    };

    auto fx = build_slow_decode_stream();
    run_feed_then_cancel(*fx);
    expect_late_result_dropped(*fx);
}

TEST_CASE("06：ASR 引擎失败报 kAiError(kEngine) 并摘流", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool got_error = false;
        std::optional<AiErrorInfo> error;
        size_t streams = 1;
    };

    auto build_failing_engine_stream = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->h->asr->err.store(int32_t(AiErr::kEngine));
        fx->task = ai::asr_open(*fx->h->ai, make_asr_spec(7, kSegUpstream), fx->h->box.pipe());
        return fx;
    };
    auto run_feed_final = [](Fx& fx) {
        fx.h->feed(7, 0, true);
        fx.got_error = wait_until([&] { return fx.h->box.count(kTypeAiError) == 1; }, kWait);
        if (auto ev = fx.h->find(kTypeAiError))
            fx.error = std::any_cast<AiErrorInfo>(ev->payload);
        fx.streams = ai::stream_count(*fx.h->ai);
    };
    auto expect_engine_error = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.got_error);
        REQUIRE(fx.error.has_value());
        REQUIRE(fx.error->err == int32_t(AiErr::kEngine));
        REQUIRE(fx.streams == 0);
    };

    auto fx = build_failing_engine_stream();
    run_feed_final(*fx);
    expect_engine_error(*fx);
}

TEST_CASE("06：LLM 正常流——报文送达、增量保序、usage 透传、Done(0)", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool sent_seen = false;
        bool done_seen = false;
        std::string sent_body;
        std::vector<LlmDelta> deltas;
        std::optional<LlmDone> done;
    };

    auto build_llm_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->task = ai::llm_request(*fx->h->ai, make_llm_request(), fx->h->box.pipe(),
                                   std::chrono::seconds(1).count() * 1'000'000'000ull);
        return fx;
    };
    auto run_push_stream = [](Fx& fx) {
        fx.sent_seen = wait_until([&] { return ai::has_llm_task(*fx.h->ai); }, kWait);
        if (fx.sent_seen) fx.sent_body = ai::last_llm_body(*fx.h->ai);
        fx.h->llm.push("data: {\"choices\":[{\"delta\":{\"content\":\"Hel\"}}]}\n");
        fx.h->llm.push("data: {\"choices\":[{\"delta\":{\"content\":\"lo\"}}]}\n");
        fx.h->llm.push("data: {\"usage\":{\"total_tokens\":42}}\n");
        fx.h->llm.push("data: [DONE]\n");
        fx.done_seen = wait_until([&] { return fx.h->box.count(kTypeLlmDone) == 1; }, kWait);
        fx.deltas = deltas_of(fx.h->box);
        if (auto ev = fx.h->find(kTypeLlmDone))
            fx.done = std::any_cast<LlmDone>(ev->payload);
    };
    auto expect_stream_result = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.sent_seen);
        REQUIRE(fx.sent_body.find("\"messages\"") != std::string::npos);
        REQUIRE(fx.done_seen);
        REQUIRE(fx.deltas.size() == 2);
        REQUIRE(fx.deltas[0].text == "Hel");
        REQUIRE(fx.deltas[1].text == "lo");
        REQUIRE(fx.done.has_value());
        REQUIRE(fx.done->status == 0);
        REQUIRE(fx.done->usage.find("42") != std::string::npos);
    };

    auto fx = build_llm_request();
    run_push_stream(*fx);
    expect_stream_result(*fx);
}

TEST_CASE("06：LLM 首增量超时结案 Done(kTimeout)，迟到增量丢弃", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool done_seen = false;
        std::optional<LlmDone> done;
        bool late_seen = false;
        size_t deltas = 1;
    };

    constexpr uint64_t kFirstDeltaTimeout = 50ull * 1'000'000ull;

    auto build_timeout_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->task = ai::llm_request(*fx->h->ai, make_llm_request(), fx->h->box.pipe(),
                                   kFirstDeltaTimeout);
        return fx;
    };
    auto run_wait_timeout_then_push = [](Fx& fx) {
        wait_until([&] { return ai::has_llm_task(*fx.h->ai); }, kWait);
        fx.done_seen = wait_until([&] { return fx.h->box.count(kTypeLlmDone) == 1; }, kWait);
        if (auto ev = fx.h->find(kTypeLlmDone))
            fx.done = std::any_cast<LlmDone>(ev->payload);
        fx.h->llm.push("data: {\"choices\":[{\"delta\":{\"content\":\"late\"}}]}\n");
        fx.late_seen = wait_until([&] { return ai::late_drops(*fx.h->ai) >= 1; }, kWait);
        fx.deltas = fx.h->box.count(kTypeLlmDelta);
    };
    auto expect_timeout_and_late_drop = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.done_seen);
        REQUIRE(fx.done.has_value());
        REQUIRE(fx.done->status == int32_t(AiErr::kTimeout));
        REQUIRE(fx.late_seen);
        REQUIRE(fx.deltas == 0);
    };

    auto fx = build_timeout_request();
    run_wait_timeout_then_push(*fx);
    expect_timeout_and_late_drop(*fx);
}

TEST_CASE("06：LLM 连接断开未决任务以 Done(kBroken) 结案", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool done_seen = false;
        std::optional<LlmDone> done;
    };

    auto build_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->task = ai::llm_request(*fx->h->ai, make_llm_request(), fx->h->box.pipe(), 0);
        return fx;
    };
    auto run_down = [](Fx& fx) {
        wait_until([&] { return ai::has_llm_task(*fx.h->ai); }, kWait);
        fx.h->llm.down();
        fx.done_seen = wait_until([&] { return fx.h->box.count(kTypeLlmDone) == 1; }, kWait);
        if (auto ev = fx.h->find(kTypeLlmDone))
            fx.done = std::any_cast<LlmDone>(ev->payload);
    };
    auto expect_broken_done = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.done_seen);
        REQUIRE(fx.done.has_value());
        REQUIRE(fx.done->status == int32_t(AiErr::kBroken));
    };

    auto fx = build_request();
    run_down(*fx);
    expect_broken_done(*fx);
}

TEST_CASE("06：LLM 坏流以 Done(kBadStream) 结案", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool done_seen = false;
        std::optional<LlmDone> done;
    };

    auto build_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->task = ai::llm_request(*fx->h->ai, make_llm_request(), fx->h->box.pipe(), 0);
        return fx;
    };
    auto run_push_bad_chunk = [](Fx& fx) {
        wait_until([&] { return ai::has_llm_task(*fx.h->ai); }, kWait);
        fx.h->llm.push("data: {bad}\n");
        fx.done_seen = wait_until([&] { return fx.h->box.count(kTypeLlmDone) == 1; }, kWait);
        if (auto ev = fx.h->find(kTypeLlmDone))
            fx.done = std::any_cast<LlmDone>(ev->payload);
    };
    auto expect_bad_stream_done = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.done_seen);
        REQUIRE(fx.done.has_value());
        REQUIRE(fx.done->status == int32_t(AiErr::kBadStream));
    };

    auto fx = build_request();
    run_push_bad_chunk(*fx);
    expect_bad_stream_done(*fx);
}

TEST_CASE("06：LLM 206 非 2xx 以 Done(kRejected) 结案", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool done_seen = false;
        std::optional<LlmDone> done;
    };

    auto build_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->task = ai::llm_request(*fx->h->ai, make_llm_request(), fx->h->box.pipe(), 0);
        return fx;
    };
    auto run_head_401 = [](Fx& fx) {
        (void)wait_until([&] { return ai::has_llm_task(*fx.h->ai); }, kWait);
        fx.h->llm.head(401);
        fx.done_seen = wait_until([&] { return fx.h->box.count(kTypeLlmDone) == 1; }, kWait);
        if (auto ev = fx.h->find(kTypeLlmDone))
            fx.done = std::any_cast<LlmDone>(ev->payload);
    };
    auto expect_rejected = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.done_seen);
        REQUIRE(fx.done.has_value());
        REQUIRE(fx.done->status == int32_t(AiErr::kRejected));
    };

    auto fx = build_request();
    run_head_401(*fx);
    expect_rejected(*fx);
}

TEST_CASE("06：LLM 207 why=0 未见 [DONE] 以 Done(kBadStream) 结案", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool done_seen = false;
        std::optional<LlmDone> done;
    };

    auto build_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->task = ai::llm_request(*fx->h->ai, make_llm_request(), fx->h->box.pipe(), 0);
        return fx;
    };
    auto run_end_without_done = [](Fx& fx) {
        (void)wait_until([&] { return ai::has_llm_task(*fx.h->ai); }, kWait);
        fx.h->llm.push("data: {\"choices\":[{\"delta\":{\"content\":\"x\"}}]}\n");
        (void)wait_until([&] { return fx.h->box.count(kTypeLlmDelta) == 1; }, kWait);
        fx.h->llm.end(0);
        fx.done_seen = wait_until([&] { return fx.h->box.count(kTypeLlmDone) == 1; }, kWait);
        if (auto ev = fx.h->find(kTypeLlmDone))
            fx.done = std::any_cast<LlmDone>(ev->payload);
    };
    auto expect_bad_stream = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.done_seen);
        REQUIRE(fx.done.has_value());
        REQUIRE(fx.done->status == int32_t(AiErr::kBadStream));
    };

    auto fx = build_request();
    run_end_without_done(*fx);
    expect_bad_stream(*fx);
}

TEST_CASE("06：LLM 207/203 kTimeout 映射 Done(kTimeout)", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId end_task = 0;
        TaskId down_task = 0;
        std::optional<LlmDone> end_done;
        std::optional<LlmDone> down_done;
    };

    auto build_requests = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->end_task = ai::llm_request(*fx->h->ai, make_llm_request(), fx->h->box.pipe(), 0);
        return fx;
    };
    auto run_end_timeout = [](Fx& fx) {
        (void)wait_until([&] { return ai::has_llm_task(*fx.h->ai); }, kWait);
        fx.h->llm.end(int32_t(NetErr::kTimeout));
        (void)wait_until([&] { return fx.h->box.count(kTypeLlmDone) == 1; }, kWait);
        if (auto ev = fx.h->find(kTypeLlmDone))
            fx.end_done = std::any_cast<LlmDone>(ev->payload);
    };
    auto run_down_timeout = [](Fx& fx) {
        (void)wait_until([&] { return fx.h->box.count(kTypeLlmDone) == 1; }, kWait);
        fx.down_task = ai::llm_request(*fx.h->ai, make_llm_request(), fx.h->box.pipe(), 0);
        (void)wait_until([&] { return ai::has_llm_task(*fx.h->ai); }, kWait);
        fx.h->llm.down(int32_t(NetErr::kTimeout));
        (void)wait_until([&] { return fx.h->box.count(kTypeLlmDone) == 2; }, kWait);
        if (auto ev = fx.h->find(kTypeLlmDone, 1))
            fx.down_done = std::any_cast<LlmDone>(ev->payload);
    };
    auto expect_timeout_mapping = [](const Fx& fx) {
        REQUIRE(fx.end_task != 0);
        REQUIRE(fx.down_task != 0);
        REQUIRE(fx.end_done.has_value());
        REQUIRE(fx.down_done.has_value());
        REQUIRE(fx.end_done->status == int32_t(AiErr::kTimeout));
        REQUIRE(fx.down_done->status == int32_t(AiErr::kTimeout));
    };

    auto fx = build_requests();
    run_end_timeout(*fx);
    run_down_timeout(*fx);
    expect_timeout_mapping(*fx);
}

TEST_CASE("06：LLM 取消后停收增量，迟到文本丢弃且回 501", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool first_delta_seen = false;
        bool cancelled = false;
        bool late_seen = false;
        size_t deltas = 0;
        size_t done = 1;
    };

    auto build_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->task = ai::llm_request(*fx->h->ai, make_llm_request(), fx->h->box.pipe(), 0);
        return fx;
    };
    auto run_cancel_between_chunks = [](Fx& fx) {
        wait_until([&] { return ai::has_llm_task(*fx.h->ai); }, kWait);
        fx.h->llm.push("data: {\"choices\":[{\"delta\":{\"content\":\"one\"}}]}\n");
        fx.first_delta_seen = wait_until([&] { return fx.h->box.count(kTypeLlmDelta) == 1; }, kWait);
        fx.cancelled = ai::cancel(*fx.h->ai, fx.task);
        fx.h->llm.push("data: {\"choices\":[{\"delta\":{\"content\":\"two\"}}]}\n");
        fx.late_seen = wait_until([&] { return ai::late_drops(*fx.h->ai) >= 1; }, kWait);
        fx.deltas = fx.h->box.count(kTypeLlmDelta);
        fx.done = fx.h->box.count(kTypeLlmDone);
    };
    auto expect_stopped_after_cancel = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.first_delta_seen);
        REQUIRE(fx.cancelled);
        REQUIRE(fx.late_seen);
        REQUIRE(fx.deltas == 1);
        REQUIRE(fx.done == 0);
        REQUIRE(fx.h->box.count(kTypeAiCancelDone) == 1);
    };

    auto fx = build_request();
    run_cancel_between_chunks(*fx);
    expect_stopped_after_cancel(*fx);
}

TEST_CASE("06：TTS 正常出块——Begin、块头 route/seq/is_final、Done", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool done_seen = false;
        std::vector<VoiceBlockHeader> headers;
        std::vector<std::vector<uint8_t>> payloads;
        size_t begins = 0;
        size_t dones = 0;
    };

    auto build_tts_task = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->task = ai::synthesize(*fx->h->ai, make_tts_spec(7), "hello", fx->h->box.pipe());
        return fx;
    };
    auto run_collect_blocks = [](Fx& fx) {
        fx.done_seen = wait_until(
            [&] { return fx.h->box.count(kTypeTtsDone) == 1 &&
                         fx.h->box.count(kTypeIpcDataReady) == 3; },
            kWait);
        for (const auto& ev : fx.h->box.all()) {
            if (ev.type != kTypeIpcDataReady) continue;
            auto view = std::any_cast<DataBlockView>(ev.payload);
            VoiceBlockHeader header{};
            std::memcpy(&header, view.data, sizeof(header));
            fx.headers.push_back(header);
            const uint8_t* pcm = static_cast<const uint8_t*>(view.data) + sizeof(header);
            fx.payloads.emplace_back(pcm, pcm + header.pcm_len);
            ipc::release(*fx.h->ip, view);
        }
        fx.begins = fx.h->box.count(kTypeTtsBegin);
        fx.dones = fx.h->box.count(kTypeTtsDone);
    };
    auto expect_three_blocks = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.done_seen);
        REQUIRE(fx.begins == 1);
        REQUIRE(fx.dones == 1);
        REQUIRE(fx.headers.size() == 3);
        for (size_t i = 0; i < fx.headers.size(); ++i) {
            REQUIRE(fx.headers[i].peer == 7);
            REQUIRE(fx.headers[i].meta.sequence == i);
            REQUIRE(fx.headers[i].meta.is_final == (i == 2 ? 1 : 0));
            REQUIRE(fx.headers[i].pcm_len == 4);
            REQUIRE(fx.payloads[i].size() == 4);
            REQUIRE(fx.payloads[i][0] == uint8_t(i));
        }
    };

    auto fx = build_tts_task();
    run_collect_blocks(*fx);
    expect_three_blocks(*fx);
}

TEST_CASE("06：TTS 取消后不再出块、不投 Done，回 501", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool begin_seen = false;
        bool cancelled = false;
        bool late_seen = false;
        size_t blocks = 1;
        size_t dones = 1;
    };

    auto build_gated_tts = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->h->tts->gate.store(false);
        fx->task = ai::synthesize(*fx->h->ai, make_tts_spec(7), "hello", fx->h->box.pipe());
        return fx;
    };
    auto run_cancel_then_release = [](Fx& fx) {
        fx.begin_seen = wait_until([&] { return fx.h->box.count(kTypeTtsBegin) == 1; }, kWait);
        fx.cancelled = ai::cancel(*fx.h->ai, fx.task);
        fx.h->tts->gate.store(true);
        fx.late_seen = wait_until([&] { return ai::late_drops(*fx.h->ai) >= 1; }, kWait);
        fx.blocks = fx.h->box.count(kTypeIpcDataReady);
        fx.dones = fx.h->box.count(kTypeTtsDone);
    };
    auto expect_no_blocks_after_cancel = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.begin_seen);
        REQUIRE(fx.cancelled);
        REQUIRE(fx.late_seen);
        REQUIRE(fx.blocks == 0);
        REQUIRE(fx.dones == 0);
        REQUIRE(fx.h->box.count(kTypeAiCancelDone) == 1);
    };

    auto fx = build_gated_tts();
    run_cancel_then_release(*fx);
    expect_no_blocks_after_cancel(*fx);
}

TEST_CASE("06：TTS 引擎失败报 kAiError(kEngine) 且不投 Done", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool got_error = false;
        std::optional<AiErrorInfo> error;
        size_t dones = 1;
    };

    auto build_failing_tts = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->h->tts->err.store(int32_t(AiErr::kEngine));
        fx->task = ai::synthesize(*fx->h->ai, make_tts_spec(7), "hello", fx->h->box.pipe());
        return fx;
    };
    auto run_synthesize = [](Fx& fx) {
        fx.got_error = wait_until([&] { return fx.h->box.count(kTypeAiError) == 1; }, kWait);
        if (auto ev = fx.h->find(kTypeAiError))
            fx.error = std::any_cast<AiErrorInfo>(ev->payload);
        fx.dones = fx.h->box.count(kTypeTtsDone);
    };
    auto expect_tts_engine_error = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.got_error);
        REQUIRE(fx.error.has_value());
        REQUIRE(fx.error->err == int32_t(AiErr::kEngine));
        REQUIRE(fx.dones == 0);
    };

    auto fx = build_failing_tts();
    run_synthesize(*fx);
    expect_tts_engine_error(*fx);
}

TEST_CASE("06：同 ASR 引擎任务串行，解码不交错", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId first = 0;
        TaskId second = 0;
        bool got_two = false;
        int max_concurrent = 0;
        int calls = 0;
    };

    auto build_two_streams = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->h->asr->delay_ms.store(20);
        fx->first = ai::asr_open(*fx->h->ai, make_asr_spec(7, kSegUpstream), fx->h->box.pipe());
        fx->second = ai::asr_open(*fx->h->ai, make_asr_spec(8, kSegUpstream), fx->h->box.pipe());
        return fx;
    };
    auto run_feed_both_finals = [](Fx& fx) {
        fx.h->feed(7, 0, true);
        fx.h->feed(8, 0, true);
        fx.got_two = wait_until([&] { return fx.h->box.count(kTypeAsrFinal) == 2; }, kWait);
        fx.max_concurrent = fx.h->asr->max_concurrent.load();
        fx.calls = fx.h->asr->calls.load();
    };
    auto expect_serialized = [](const Fx& fx) {
        REQUIRE(fx.first != 0);
        REQUIRE(fx.second != 0);
        REQUIRE(fx.got_two);
        REQUIRE(fx.calls == 2);
        REQUIRE(fx.max_concurrent == 1);
    };

    auto fx = build_two_streams();
    run_feed_both_finals(*fx);
    expect_serialized(*fx);
}

TEST_CASE("06：64 流 × 1000 拍并发投递，全部整句识别无丢失（seed=20261130）", "[06][mech][concurrency]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        std::vector<TaskId> tasks;
        bool all_done = false;
        size_t finals = 0;
        size_t calls = 0;
        size_t lost_streams = 0;
    };

    constexpr uint64_t kStressSeed = 20261130;

    auto build_64_streams = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        for (uint32_t src = 0; src < kStreamCount; ++src)
            fx->tasks.push_back(ai::asr_open(*fx->h->ai, make_asr_spec(src, kSegUpstream),
                                             fx->h->box.pipe()));
        return fx;
    };
    auto run_parallel_feed = [](Fx& fx) {
        std::vector<std::thread> producers;
        producers.reserve(kStreamCount);
        for (uint32_t src = 0; src < kStreamCount; ++src) {
            producers.emplace_back([&fx, src] {
                std::mt19937 rng(uint32_t(kStressSeed) + src);
                std::uniform_int_distribution<int> jitter(0, 3);
                std::vector<uint8_t> block = pcm_block(kStressBlockSamples, 1000);
                for (uint32_t seq = 0; seq < kBlocksPerStream; ++seq) {
                    const bool last = seq + 1 == kBlocksPerStream;
                    for (int yield_count = jitter(rng); yield_count > 0; --yield_count)
                std::this_thread::yield();
                    fx.h->feed(src, seq, last, block);
                }
            });
        }
        for (auto& th : producers) th.join();
        fx.all_done = wait_until(
            [&] { return fx.h->box.count(kTypeAsrFinal) == kStreamCount; }, kStressWait);
        fx.finals = fx.h->box.count(kTypeAsrFinal);
        fx.calls = size_t(fx.h->asr->calls.load());
        for (uint32_t src = 0; src < kStreamCount; ++src) {
            auto info = ai::speech_info(*fx.h->ai, src);
            if (!info || info->lost != 0 || info->segments != 1) ++fx.lost_streams;
        }
    };
    auto expect_full_reconciliation = [](const Fx& fx) {
        REQUIRE(fx.tasks.size() == kStreamCount);
        REQUIRE(fx.all_done);
        REQUIRE(fx.finals == kStreamCount);
        REQUIRE(fx.calls == kStreamCount);
        REQUIRE(fx.lost_streams == 0);
    };

    auto fx = build_64_streams();
    run_parallel_feed(*fx);
    expect_full_reconciliation(*fx);
}

TEST_CASE("06：stop 时在飞 ASR/LLM/TTS 全部以 kBroken 结案", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId asr = 0;
        TaskId llm = 0;
        TaskId tts = 0;
        bool errors_seen = false;
        bool done_seen = false;
        std::vector<AiErrorInfo> errors;
        std::optional<LlmDone> done;
    };

    auto build_three_inflight = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->h->asr->delay_ms.store(200);
        fx->h->tts->gate.store(false);
        fx->asr = ai::asr_open(*fx->h->ai, make_asr_spec(7, kSegUpstream), fx->h->box.pipe());
        fx->llm = ai::llm_request(*fx->h->ai, make_llm_request(), fx->h->box.pipe(), 0);
        fx->tts = ai::synthesize(*fx->h->ai, make_tts_spec(7), "hello", fx->h->box.pipe());
        return fx;
    };
    auto run_stop_and_collect = [](Fx& fx) {
        wait_until([&] { return fx.h->box.count(kTypeTtsBegin) == 1; }, kWait);
        ai::stop(*fx.h->ai);
        fx.h->tts->gate.store(true);
        fx.errors_seen = wait_until([&] { return fx.h->box.count(kTypeAiError) == 2; }, kWait);
        fx.done_seen = wait_until([&] { return fx.h->box.count(kTypeLlmDone) == 1; }, kWait);
        for (const auto& ev : fx.h->box.all())
            if (ev.type == kTypeAiError)
                fx.errors.push_back(std::any_cast<AiErrorInfo>(ev.payload));
        if (auto ev = fx.h->find(kTypeLlmDone))
            fx.done = std::any_cast<LlmDone>(ev->payload);
    };
    auto expect_all_broken = [](const Fx& fx) {
        REQUIRE(fx.asr != 0);
        REQUIRE(fx.llm != 0);
        REQUIRE(fx.tts != 0);
        REQUIRE(fx.errors_seen);
        REQUIRE(fx.done_seen);
        REQUIRE(fx.errors.size() == 2);
        for (const auto& error : fx.errors)
            REQUIRE(error.err == int32_t(AiErr::kBroken));
        REQUIRE(fx.done.has_value());
        REQUIRE(fx.done->status == int32_t(AiErr::kBroken));
    };

    auto fx = build_three_inflight();
    run_stop_and_collect(*fx);
    expect_all_broken(*fx);
}

TEST_CASE("06：同一 src 重复 asr_open 拒单，原流保留", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId first = 0;
        TaskId second = 1;
        size_t streams = 0;
        size_t tasks = 0;
        bool got_final = false;
    };

    auto build_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        return fx;
    };
    auto run_reopen_and_feed = [](Fx& fx) {
        fx.first = ai::asr_open(*fx.h->ai, make_asr_spec(7, kSegUpstream), fx.h->box.pipe());
        fx.second = ai::asr_open(*fx.h->ai, make_asr_spec(7, kSegUpstream), fx.h->box.pipe());
        fx.streams = ai::stream_count(*fx.h->ai);
        fx.tasks = ai::task_count(*fx.h->ai);
        fx.h->feed(7, 0, true);
        fx.got_final = wait_until([&] { return fx.h->box.count(kTypeAsrFinal) == 1; }, kWait);
    };
    auto expect_single_registration = [](const Fx& fx) {
        REQUIRE(fx.first != 0);
        REQUIRE(fx.second == 0);
        REQUIRE(fx.streams == 1);
        REQUIRE(fx.tasks == 1);
        REQUIRE(fx.got_final);
    };

    auto fx = build_harness();
    run_reopen_and_feed(*fx);
    expect_single_registration(*fx);
}

TEST_CASE("06：64 轮 × 64 线程并发 asr_open 每轮仅一单成功（seed=20261130）",
          "[06][mech][concurrency]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        std::vector<size_t> successes_per_round;
        size_t streams = 0;
        size_t tasks = 0;
    };

    constexpr int      kRounds = 64;
    constexpr int      kContenders = 64;
    constexpr uint64_t kSeed = 20261130;

    auto build_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->successes_per_round.reserve(kRounds);
        return fx;
    };
    auto contend_once = [](Fx& fx, int round) {
        std::vector<TaskId> ids(kContenders);
        std::latch start(kContenders);
        std::vector<std::thread> threads;
        threads.reserve(kContenders);
        for (int i = 0; i < kContenders; ++i) {
            threads.emplace_back([&, round, i] {
                std::mt19937 rng(kSeed + uint32_t(round) * 1000 + uint32_t(i));
                std::uniform_int_distribution<int> jitter(0, 5);
                start.arrive_and_wait();
                for (int yield_count = jitter(rng); yield_count > 0; --yield_count)
                    std::this_thread::yield();
                ids[i] = ai::asr_open(*fx.h->ai,
                                      make_asr_spec(uint32_t(round), kSegUpstream),
                                      fx.h->box.pipe());
            });
        }
        for (auto& th : threads) th.join();
        size_t successes = 0;
        for (TaskId id : ids)
            if (id != 0) ++successes;
        fx.successes_per_round.push_back(successes);
    };
    auto run_concurrent_open_rounds = [&contend_once](Fx& fx) {
        for (int round = 0; round < kRounds; ++round) contend_once(fx, round);
        fx.streams = ai::stream_count(*fx.h->ai);
        fx.tasks = ai::task_count(*fx.h->ai);
    };
    auto expect_one_success_per_round = [](const Fx& fx) {
        REQUIRE(fx.successes_per_round.size() == kRounds);
        for (int round = 0; round < kRounds; ++round) {
            CAPTURE(round);
            REQUIRE(fx.successes_per_round[size_t(round)] == 1);
        }
        REQUIRE(fx.streams == size_t(kRounds));
        REQUIRE(fx.tasks == size_t(kRounds));
    };

    auto fx = build_harness();
    run_concurrent_open_rounds(*fx);
    expect_one_success_per_round(*fx);
}

TEST_CASE("06：ASR 引擎缺省时 asr_open 拒单并回 kEngine", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 1;
        bool got_error = false;
        std::optional<AiErrorInfo> error;
    };

    auto build_harness_without_asr = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>(false, true);
        return fx;
    };
    auto run_open_asr = [](Fx& fx) {
        fx.task = ai::asr_open(*fx.h->ai, make_asr_spec(7, kSegUpstream), fx.h->box.pipe());
        fx.got_error = wait_until([&] { return fx.h->box.count(kTypeAiError) == 1; }, kWait);
        if (auto ev = fx.h->find(kTypeAiError))
            fx.error = std::any_cast<AiErrorInfo>(ev->payload);
    };
    auto expect_rejected = [](const Fx& fx) {
        REQUIRE(fx.task == 0);
        REQUIRE(fx.got_error);
        REQUIRE(fx.error.has_value());
        REQUIRE(fx.error->task == 0);
        REQUIRE(fx.error->err == int32_t(AiErr::kEngine));
    };

    auto fx = build_harness_without_asr();
    run_open_asr(*fx);
    expect_rejected(*fx);
}

TEST_CASE("06：TTS 引擎缺省时 synthesize 拒单并回 kEngine", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 1;
        bool got_error = false;
        std::optional<AiErrorInfo> error;
    };

    auto build_harness_without_tts = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>(true, false);
        return fx;
    };
    auto run_synthesize = [](Fx& fx) {
        fx.task = ai::synthesize(*fx.h->ai, make_tts_spec(7), "hello", fx.h->box.pipe());
        fx.got_error = wait_until([&] { return fx.h->box.count(kTypeAiError) == 1; }, kWait);
        if (auto ev = fx.h->find(kTypeAiError))
            fx.error = std::any_cast<AiErrorInfo>(ev->payload);
    };
    auto expect_rejected = [](const Fx& fx) {
        REQUIRE(fx.task == 0);
        REQUIRE(fx.got_error);
        REQUIRE(fx.error.has_value());
        REQUIRE(fx.error->task == 0);
        REQUIRE(fx.error->err == int32_t(AiErr::kEngine));
    };

    auto fx = build_harness_without_tts();
    run_synthesize(*fx);
    expect_rejected(*fx);
}

TEST_CASE("06：TTS 引擎原生 8k 输出归一化为目标 16k", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TtsSpec spec{7, AudioFormat{16000, 1, 16, 0}, ""};
        TaskId task = 0;
        bool done_seen = false;
        std::vector<PcmBlock> blocks;
    };

    auto build_native_8k_engine = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->h->tts->native = AudioFormat{8000, 1, 16, 0};
        fx->h->tts->block_count.store(1);
        fx->h->tts->block_bytes.store(8);   // 4 帧 @8k
        return fx;
    };
    auto run_collect = [](Fx& fx) {
        fx.task = ai::synthesize(*fx.h->ai, fx.spec, "hello", fx.h->box.pipe());
        fx.done_seen = wait_until(
            [&] { return fx.h->box.count(kTypeTtsDone) == 1 &&
                         fx.h->box.count(kTypeIpcDataReady) == 1; },
            kWait);
        fx.blocks = pcm_blocks_of(*fx.h);
    };
    auto expect_converted_block = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.done_seen);
        REQUIRE(fx.blocks.size() == 1);
        REQUIRE(fx.blocks[0].header.peer == 7);
        REQUIRE(fx.blocks[0].header.meta.sample_rate == 16000);
        REQUIRE(fx.blocks[0].header.meta.sequence == 0);
        REQUIRE(fx.blocks[0].header.meta.is_final == 1);
        REQUIRE(fx.blocks[0].header.pcm_len == 16);   // 4 帧 @8k -> 8 帧 @16k
        REQUIRE(fx.blocks[0].payload.size() == 16);
    };

    auto fx = build_native_8k_engine();
    run_collect(*fx);
    expect_converted_block(*fx);
}

TEST_CASE("06：TTS 输出按 period_frames 重切块", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TtsSpec spec{7, AudioFormat{16000, 1, 16, 4}, ""};   // 4 帧 = 8 字节
        TaskId task = 0;
        bool done_seen = false;
        std::vector<PcmBlock> blocks;
    };

    auto build_native_16k_engine = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->h->tts->native = AudioFormat{16000, 1, 16, 0};
        fx->h->tts->block_count.store(1);
        fx->h->tts->block_bytes.store(16);   // 8 帧 @16k -> 2 拍
        return fx;
    };
    auto run_collect = [](Fx& fx) {
        fx.task = ai::synthesize(*fx.h->ai, fx.spec, "hello", fx.h->box.pipe());
        fx.done_seen = wait_until(
            [&] { return fx.h->box.count(kTypeTtsDone) == 1 &&
                         fx.h->box.count(kTypeIpcDataReady) == 2; },
            kWait);
        fx.blocks = pcm_blocks_of(*fx.h);
    };
    auto expect_two_blocks = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.done_seen);
        REQUIRE(fx.blocks.size() == 2);
        for (size_t i = 0; i < fx.blocks.size(); ++i) {
            CAPTURE(i);
            REQUIRE(fx.blocks[i].header.peer == 7);
            REQUIRE(fx.blocks[i].header.meta.sequence == i);
            REQUIRE(fx.blocks[i].header.meta.is_final == (i + 1 == fx.blocks.size() ? 1 : 0));
            REQUIRE(fx.blocks[i].header.pcm_len == 8);
            REQUIRE(fx.blocks[i].payload.size() == 8);
        }
    };

    auto fx = build_native_16k_engine();
    run_collect(*fx);
    expect_two_blocks(*fx);
}

TEST_CASE("06：TTS 引擎零出块仍以 Done 结案且无 PCM", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool done_seen = false;
        size_t blocks = 1;
    };

    auto build_silent_engine = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->h->tts->block_count.store(0);
        return fx;
    };
    auto run_wait_done = [](Fx& fx) {
        fx.task = ai::synthesize(*fx.h->ai, make_tts_spec(7), "hello", fx.h->box.pipe());
        fx.done_seen = wait_until([&] { return fx.h->box.count(kTypeTtsDone) == 1; }, kWait);
        fx.blocks = fx.h->box.count(kTypeIpcDataReady);
    };
    auto expect_done_without_pcm = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.done_seen);
        REQUIRE(fx.blocks == 0);
    };

    auto fx = build_silent_engine();
    run_wait_done(*fx);
    expect_done_without_pcm(*fx);
}

TEST_CASE("06：TTS 数据面无对端时丢弃计数但任务仍完成", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool done_seen = false;
        size_t blocks = 1;
        uint64_t drops = 0;
    };

    auto build_no_data_peer = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>(true, true, false);
        return fx;
    };
    auto run_wait_done = [](Fx& fx) {
        fx.task = ai::synthesize(*fx.h->ai, make_tts_spec(7), "hello", fx.h->box.pipe());
        fx.done_seen = wait_until([&] { return fx.h->box.count(kTypeTtsDone) == 1; }, kWait);
        fx.blocks = fx.h->box.count(kTypeIpcDataReady);
        fx.drops = ai::tts_write_drops(*fx.h->ai);
    };
    auto expect_drops_counted = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.done_seen);
        REQUIRE(fx.blocks == 0);
        REQUIRE(fx.drops == 3);
    };

    auto fx = build_no_data_peer();
    run_wait_done(*fx);
    expect_drops_counted(*fx);
}

TEST_CASE("06：TTS 单块超过环容量时持续取块写满，丢块为 0", "[06][mech][backpressure]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        std::unique_ptr<TtsDrainer> drainer;
        TaskId task = 0;
        bool done = false;
        uint64_t drops = 0;
        uint64_t drained = 0;
        uint32_t blocks = 0;
    };

    auto build_long_tts = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->h->tts->block_count.store(1);
        fx->h->tts->block_bytes.store(int(kLongTtsPcmBytes));
        return fx;
    };
    auto run_synthesize_and_drain = [](Fx& fx) {
        fx.drainer = std::make_unique<TtsDrainer>(*fx.h);
        fx.task = ai::synthesize(*fx.h->ai, make_long_tts_spec(7), "long", fx.h->box.pipe());
        fx.done = wait_until([&] { return fx.h->box.count(kTypeTtsDone) >= 1; }, kStressWait);
        fx.drops = ai::tts_write_drops(*fx.h->ai);
        fx.drained = fx.drainer->bytes.load();
        fx.blocks = fx.drainer->blocks.load();
    };
    auto expect_all_pcm_written = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.done);
        REQUIRE(fx.drops == 0);
        REQUIRE(fx.blocks > 0);
        REQUIRE(fx.drained >= kLongTtsPcmBytes);
    };

    auto fx = build_long_tts();
    run_synthesize_and_drain(*fx);
    expect_all_pcm_written(*fx);
}

TEST_CASE("06：64 单并发 TTS 由同一引擎串行合成（seed=20261130）",
          "[06][mech][concurrency]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        std::vector<TaskId> tasks;
        bool all_done = false;
        int max_concurrent = 0;
        size_t blocks = 0;
    };

    constexpr int      kTaskCount = 64;
    constexpr int      kBlocksPerTask = 3;
    constexpr int      kEngineDelayMs = 2;
    constexpr uint64_t kSeed = 20261130;

    auto build_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->h->tts->delay_ms.store(kEngineDelayMs);
        fx->h->tts->block_count.store(kBlocksPerTask);
        fx->tasks.reserve(kTaskCount);
        return fx;
    };
    auto run_submit_many = [](Fx& fx) {
        for (int i = 0; i < kTaskCount; ++i) {
            std::mt19937 rng(kSeed + uint32_t(i));
            std::uniform_int_distribution<int> jitter(0, 5);
            for (int yield_count = jitter(rng); yield_count > 0; --yield_count)
                std::this_thread::yield();
            fx.tasks.push_back(
                ai::synthesize(*fx.h->ai, make_tts_spec(7), "hello", fx.h->box.pipe()));
        }
        fx.all_done = wait_until(
            [&] { return fx.h->box.count(kTypeTtsDone) == kTaskCount &&
                         fx.h->box.count(kTypeIpcDataReady) ==
                             size_t(kTaskCount) * kBlocksPerTask; },
            kStressWait);
        fx.max_concurrent = fx.h->tts->max_concurrent.load();
        fx.blocks = fx.h->box.count(kTypeIpcDataReady);
    };
    auto expect_serialized = [](const Fx& fx) {
        REQUIRE(fx.tasks.size() == size_t(kTaskCount));
        for (int i = 0; i < kTaskCount; ++i) {
            CAPTURE(i);
            REQUIRE(fx.tasks[size_t(i)] != 0);
        }
        REQUIRE(fx.all_done);
        REQUIRE(fx.blocks == size_t(kTaskCount) * kBlocksPerTask);
        REQUIRE(fx.max_concurrent == 1);
    };

    auto fx = build_harness();
    run_submit_many(*fx);
    expect_serialized(*fx);
}

TEST_CASE("06：排队中的 TTS 任务取消后不再合成，已开跑任务照常完成", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId running = 0;
        TaskId queued = 0;
        bool cancelled = false;
        bool done_seen = false;
        std::vector<PcmBlock> blocks;
        size_t dones = 0;
        size_t cancel_done = 0;
    };

    auto build_gated_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->h->tts->gate.store(false);
        return fx;
    };
    auto run_cancel_queued_then_release = [](Fx& fx) {
        fx.running = ai::synthesize(*fx.h->ai, make_tts_spec(7), "one", fx.h->box.pipe());
        wait_until([&] { return fx.h->box.count(kTypeTtsBegin) == 1; }, kWait);
        fx.queued = ai::synthesize(*fx.h->ai, make_tts_spec(8), "two", fx.h->box.pipe());
        wait_until([&] { return fx.h->box.count(kTypeTtsBegin) == 2; }, kWait);
        fx.cancelled = ai::cancel(*fx.h->ai, fx.queued);
        fx.h->tts->gate.store(true);
        fx.done_seen = wait_until([&] { return fx.h->box.count(kTypeTtsDone) == 1; }, kWait);
        fx.blocks = pcm_blocks_of(*fx.h);
        fx.dones = fx.h->box.count(kTypeTtsDone);
        fx.cancel_done = fx.h->box.count(kTypeAiCancelDone);
    };
    auto expect_only_running_task_outputs = [](const Fx& fx) {
        REQUIRE(fx.running != 0);
        REQUIRE(fx.queued != 0);
        REQUIRE(fx.cancelled);
        REQUIRE(fx.done_seen);
        REQUIRE(fx.dones == 1);
        REQUIRE(fx.cancel_done == 1);
        REQUIRE(fx.blocks.size() == 3);
        for (const auto& block : fx.blocks) REQUIRE(block.header.peer == 7);
    };

    auto fx = build_gated_harness();
    run_cancel_queued_then_release(*fx);
    expect_only_running_task_outputs(*fx);
}

TEST_CASE("06：排队中的 ASR 任务取消后不再推理", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId running = 0;
        TaskId queued = 0;
        TaskId next = 0;
        bool cancelled = false;
        bool got_two_finals = false;
        size_t finals = 0;
        size_t calls = 0;
        size_t streams = 0;
        uint64_t late = 1;
    };

    auto build_delayed_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        fx->h->asr->delay_ms.store(80);
        return fx;
    };
    auto run_cancel_queued_and_follow_up = [](Fx& fx) {
        fx.running = ai::asr_open(*fx.h->ai, make_asr_spec(7, kSegUpstream),
                                  fx.h->box.pipe());
        fx.queued = ai::asr_open(*fx.h->ai, make_asr_spec(8, kSegUpstream),
                                 fx.h->box.pipe());
        fx.next = ai::asr_open(*fx.h->ai, make_asr_spec(9, kSegUpstream),
                               fx.h->box.pipe());
        fx.h->feed(7, 0, true);
        fx.h->feed(8, 0, true);
        wait_until([&] { return fx.h->box.count(kTypeSpeechEnd) == 2; }, kWait);
        fx.cancelled = ai::cancel(*fx.h->ai, fx.queued);
        fx.h->feed(9, 0, true);
        fx.got_two_finals =
            wait_until([&] { return fx.h->box.count(kTypeAsrFinal) == 2; }, kStressWait);
        fx.finals = fx.h->box.count(kTypeAsrFinal);
        fx.calls = size_t(fx.h->asr->calls.load());
        fx.streams = ai::stream_count(*fx.h->ai);
        fx.late = ai::late_drops(*fx.h->ai);
    };
    auto expect_no_queued_inference = [](const Fx& fx) {
        REQUIRE(fx.running != 0);
        REQUIRE(fx.queued != 0);
        REQUIRE(fx.next != 0);
        REQUIRE(fx.cancelled);
        REQUIRE(fx.got_two_finals);
        REQUIRE(fx.finals == 2);
        REQUIRE(fx.calls == 2);   // 排队单被取消后没有进引擎
        REQUIRE(fx.streams == 2);
        REQUIRE(fx.late == 0);
    };

    auto fx = build_delayed_harness();
    run_cancel_queued_and_follow_up(*fx);
    expect_no_queued_inference(*fx);
}

TEST_CASE("06：TTS 输出格式非法时报 kEngine 且不投 Done", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TtsSpec spec{7, AudioFormat{16000, 1, 24, 4}, ""};
        TaskId task = 0;
        bool got_error = false;
        std::optional<AiErrorInfo> error;
        size_t dones = 1;
        size_t blocks = 1;
    };

    auto build_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        return fx;
    };
    auto run_wait_error = [](Fx& fx) {
        fx.task = ai::synthesize(*fx.h->ai, fx.spec, "hello", fx.h->box.pipe());
        fx.got_error = wait_until([&] { return fx.h->box.count(kTypeAiError) == 1; }, kWait);
        if (auto ev = fx.h->find(kTypeAiError))
            fx.error = std::any_cast<AiErrorInfo>(ev->payload);
        fx.dones = fx.h->box.count(kTypeTtsDone);
        fx.blocks = fx.h->box.count(kTypeIpcDataReady);
    };
    auto expect_engine_error = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.got_error);
        REQUIRE(fx.error.has_value());
        REQUIRE(fx.error->err == int32_t(AiErr::kEngine));
        REQUIRE(fx.dones == 0);
        REQUIRE(fx.blocks == 0);
    };

    auto fx = build_harness();
    run_wait_error(*fx);
    expect_engine_error(*fx);
}

TEST_CASE("06：ASR 引擎收到的是归一化后的模型规格，而非原始输入格式", "[06][mech]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool got_final = false;
        uint32_t rate = 0;
        uint16_t channels = 0;
        uint16_t bits = 0;
    };

    constexpr uint32_t kStereoFrames = 480;
    constexpr uint16_t kChannels = 2;
    constexpr uint16_t kBitsPerSample = 16;
    constexpr size_t kStereoSamples = size_t(kStereoFrames) * kChannels;

    auto build_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>();
        return fx;
    };
    auto run_feed_48k_stereo = [](Fx& fx) {
        fx.task = ai::asr_open(*fx.h->ai,
                               AsrSpec{7, AudioFormat{48000, kChannels, kBitsPerSample, 480},
                                       kSegUpstream, "zh"},
                               fx.h->box.pipe());
        const std::vector<uint8_t> pcm = pcm_block(kStereoSamples, 1000);
        VoiceMeta meta{};
        meta.sample_rate = 48000;
        meta.channels = kChannels;
        meta.bits_per_sample = kBitsPerSample;
        meta.sequence = 0;
        meta.is_final = 1;
        ai::feed_audio(*fx.h->ai, 7, meta, as_bytes(pcm));
        fx.got_final = wait_until([&] { return fx.h->box.count(kTypeAsrFinal) == 1; }, kWait);
        fx.rate = fx.h->asr->last_rate.load();
        fx.channels = fx.h->asr->last_channels.load();
        fx.bits = fx.h->asr->last_bits.load();
    };
    auto expect_model_format = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.got_final);
        REQUIRE(fx.rate == 16000);
        REQUIRE(fx.channels == 1);
        REQUIRE(fx.bits == 16);
    };

    auto fx = build_harness();
    run_feed_48k_stereo(*fx);
    expect_model_format(*fx);
}

KwsSpec make_kws_spec(uint32_t src, uint32_t cooldown_ms = 1500) {
    KwsSpec spec{};
    spec.src = src;
    spec.fmt = AudioFormat{16000, 1, 16, 320};
    spec.keywords_buf = "x :x";
    spec.cooldown_ms = cooldown_ms;
    return spec;
}

size_t count_events(const EventBox& box, EventType type) {
    size_t count = 0;
    for (const Event& ev : box.all())
        if (ev.type == type) ++count;
    return count;
}

TEST_CASE("06：KWS 命中投 515，冷却内抑制重复，冷却后可再触发", "[06][mech][wake]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        bool first = false;
        bool cooled = false;
        bool second = false;
        std::optional<ai::WakeInfo> info;
    };

    auto build_kws = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>(true, true, true, true);
        return fx;
    };
    auto run_hits = [](Fx& fx) {
        fx.task = ai::kws_open(*fx.h->ai, make_kws_spec(1001, 100), fx.h->box.pipe());
        fx.h->feed(1001, 0, false);
        fx.first = wait_until([&] { return count_events(fx.h->box, kTypeWakeHit) == 1; }, kWait);
        fx.h->feed(1001, 1, false);
        fx.cooled = wait_until(
            [&] {
                const auto current = ai::wake_info(*fx.h->ai, 1001);
                return current.has_value() && current->blocks == 2;
            },
            kWait);
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        fx.h->feed(1001, 2, false);
        fx.second = wait_until([&] { return count_events(fx.h->box, kTypeWakeHit) == 2; }, kWait);
        fx.info = ai::wake_info(*fx.h->ai, 1001);
    };
    auto expect_two_hits = [](const Fx& fx) {
        REQUIRE(fx.task != 0);
        REQUIRE(fx.first);
        REQUIRE(fx.cooled);
        REQUIRE(fx.second);
        REQUIRE(fx.info.has_value());
        REQUIRE(fx.info->blocks == 3u);
        REQUIRE(fx.info->hits == 2u);
        REQUIRE(fx.h->kws->resets.load() == 3);   // 命中（含被冷却压掉的）后都清解码态
    };

    auto fx = build_kws();
    run_hits(*fx);
    expect_two_hits(*fx);
}

TEST_CASE("06：唤醒流与 ASR 流按 src 分流，互不串流", "[06][mech][wake]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId kws = 0;
        TaskId asr = 0;
        size_t wake_hits = 0;
        size_t asr_finals = 0;
        std::optional<ai::WakeInfo> wake;
        std::optional<ai::SpeechInfo> speech;
    };

    auto build_two_streams = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>(true, false, false, true);
        return fx;
    };
    auto run_both = [](Fx& fx) {
        fx.kws = ai::kws_open(*fx.h->ai, make_kws_spec(1001), fx.h->box.pipe());
        fx.asr = ai::asr_open(*fx.h->ai, make_asr_spec(7, kSegVad), fx.h->box.pipe());
        fx.h->feed(1001, 0, false);
        (void)wait_until([&] { return count_events(fx.h->box, kTypeWakeHit) == 1; }, kWait);
        fx.h->feed(7, 0, false);
        const std::vector<uint8_t> silence = pcm_block(8, 0);
        fx.h->feed(7, 1, true, silence);
        (void)wait_until([&] { return count_events(fx.h->box, kTypeAsrFinal) == 1; }, kWait);
        fx.wake_hits = count_events(fx.h->box, kTypeWakeHit);
        fx.asr_finals = count_events(fx.h->box, kTypeAsrFinal);
        fx.wake = ai::wake_info(*fx.h->ai, 1001);
        fx.speech = ai::speech_info(*fx.h->ai, 7);
    };
    auto expect_isolated = [](const Fx& fx) {
        REQUIRE(fx.kws != 0);
        REQUIRE(fx.asr != 0);
        REQUIRE(fx.wake_hits == 1u);
        REQUIRE(fx.asr_finals == 1u);
        REQUIRE(fx.wake.has_value());
        REQUIRE(fx.wake->blocks == 1u);
        REQUIRE(fx.speech.has_value());
        REQUIRE(fx.speech->blocks == 2u);
        REQUIRE(fx.speech->segments == 1u);
    };

    auto fx = build_two_streams();
    run_both(*fx);
    expect_isolated(*fx);
}

TEST_CASE("06：ASR 流不得复用唤醒流 src（后开者拒单）", "[06][mech][wake]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId wake = 0;
        TaskId asr = 0;
        bool error_seen = false;
        std::optional<Event> error;
        size_t streams = 1;
    };

    auto build_with_kws = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>(true, false, false, true);
        return fx;
    };
    auto run_open_wake_then_asr = [](Fx& fx) {
        fx.wake = ai::kws_open(*fx.h->ai, make_kws_spec(1001), fx.h->box.pipe());
        fx.asr = ai::asr_open(*fx.h->ai, make_asr_spec(1001, kSegVad), fx.h->box.pipe());
        fx.error_seen =
            wait_until([&] { return count_events(fx.h->box, kTypeAiError) == 1; }, kWait);
        fx.error = fx.h->find(kTypeAiError);
        fx.streams = ai::stream_count(*fx.h->ai);
    };
    auto expect_asr_rejected = [](const Fx& fx) {
        REQUIRE(fx.wake != 0);
        REQUIRE(fx.asr == 0);
        REQUIRE(fx.error_seen);
        REQUIRE(fx.error.has_value());
        REQUIRE(std::any_cast<AiErrorInfo>(fx.error->payload).err ==
                int32_t(AiErr::kRejected));
        REQUIRE(fx.streams == 0u);   // 拒单不留下 ASR 流（否则永远收不到块）
    };

    auto fx = build_with_kws();
    run_open_wake_then_asr(*fx);
    expect_asr_rejected(*fx);
}

TEST_CASE("06：KWS 引擎缺省时 kws_open 拒单并回 kEngine", "[06][mech][wake]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId task = 0;
        std::optional<Event> error;
    };

    auto build_without_kws = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>(true, false, false, false);
        return fx;
    };
    auto run_open = [](Fx& fx) {
        fx.task = ai::kws_open(*fx.h->ai, make_kws_spec(1001), fx.h->box.pipe());
        (void)wait_until([&] { return count_events(fx.h->box, kTypeAiError) == 1; }, kWait);
        fx.error = fx.h->find(kTypeAiError);
    };
    auto expect_rejected = [](const Fx& fx) {
        REQUIRE(fx.task == 0);
        REQUIRE(fx.error.has_value());
        const auto* info = std::any_cast<AiErrorInfo>(&fx.error->payload);
        REQUIRE(info != nullptr);
        REQUIRE(info->err == int32_t(AiErr::kEngine));
        REQUIRE(ai::wake_count(*fx.h->ai) == 0u);
    };

    auto fx = build_without_kws();
    run_open(*fx);
    expect_rejected(*fx);
}

TEST_CASE("06：唤醒流单实例，第二路 kws_open 被拒且首路保留", "[06][mech][wake]") {
    struct Fx {
        std::unique_ptr<AiHarness> h;
        TaskId first = 0;
        TaskId second = 0;
        size_t wake_streams = 0;
        std::optional<Event> error;
    };

    auto build_two_opens = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<AiHarness>(true, false, false, true);
        return fx;
    };
    auto run_second_open = [](Fx& fx) {
        fx.first = ai::kws_open(*fx.h->ai, make_kws_spec(1001), fx.h->box.pipe());
        fx.second = ai::kws_open(*fx.h->ai, make_kws_spec(1002), fx.h->box.pipe());
        (void)wait_until([&] { return count_events(fx.h->box, kTypeAiError) == 1; }, kWait);
        fx.wake_streams = ai::wake_count(*fx.h->ai);
        for (const Event& ev : fx.h->box.all())
            if (ev.type == kTypeAiError) fx.error = ev;
    };
    auto expect_first_kept = [](const Fx& fx) {
        REQUIRE(fx.first != 0);
        REQUIRE(fx.second == 0);
        REQUIRE(fx.wake_streams == 1u);
        REQUIRE(fx.error.has_value());
        const auto* info = std::any_cast<AiErrorInfo>(&fx.error->payload);
        REQUIRE(info != nullptr);
        REQUIRE(info->err == int32_t(AiErr::kRejected));
    };

    auto fx = build_two_opens();
    run_second_open(*fx);
    expect_first_kept(*fx);
}
