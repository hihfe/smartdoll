// 06 客户端半边机制测：客户端桩经真实 UDS/02 请求表调 06 服务端，任务事件以 notify 回程。
// ASR/TTS/LLM 用公开 mock 引擎（include/ai_mock.h）；数据面块走真实共享内存环。
// 全部用例为 Arrange-Act-Assert 三段式（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "ai.h"
#include "ai_internal.h"
#include "ai_mock.h"
#include "common/fixture.h"
#include "common/llm_injector.h"
#include "ipc_internal.h"

using namespace doll::test;

namespace {

std::atomic<int> g_client_sock{0};

constexpr auto kWait = std::chrono::milliseconds(3000);
constexpr uint64_t kLlmTimeoutNs = 2'000'000'000ull;
constexpr uint32_t kAsrSrc = 7;
constexpr uint32_t kRoute = 7;
constexpr size_t kBlockSamples = 8;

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

std::vector<std::byte> voice_block(uint32_t src, uint32_t sequence, bool is_final,
                                   const std::vector<uint8_t>& pcm) {
    VoiceBlockHeader header{};
    header.peer = src;
    header.meta = meta_for(sequence, is_final);
    header.pcm_len = uint32_t(pcm.size());
    std::vector<std::byte> block(sizeof(header) + pcm.size());
    std::memcpy(block.data(), &header, sizeof(header));
    if (!pcm.empty())
        std::memcpy(block.data() + sizeof(header), pcm.data(), pcm.size());
    return block;
}

AsrSpec make_asr_spec(uint32_t src) {
    return AsrSpec{src, AudioFormat{16000, 1, 16, 160}, kSegUpstream, "zh"};
}

TtsSpec make_tts_spec(uint32_t route) {
    return TtsSpec{route, AudioFormat{16000, 1, 16, 1600}, "1"};
}

LlmRequest make_llm_request() {
    return LlmRequest{R"([{"role":"user","content":"你好"}])", "{}"};
}

// 同一进程内两个端点：服务端 = listen 侧，客户端 = connect 侧。
// 数据面单测里 05→06 的块直接写到服务端 peer（绕过客户端数据环，只验 06 的归流路径）。
struct ClientHarness {
    LoopFixture f;
    TimerPtr    t;
    IpcPtr      ip;
    EventBox    app;
    std::shared_ptr<AsrEngine>    asr;
    std::shared_ptr<TtsEngine>    tts;
    LlmInjector llm;
    ai::AiPtr   server;
    ai::AiPtr   client;
    std::string path;
    PeerId      hub = 0;
    PeerId      server_peer = 0;
    bool        up = false;
    std::atomic<bool> pump_stop{false};
    std::thread       llm_pump;

    explicit ClientHarness(uint32_t llm_delay_ms = 0,
                           std::vector<std::string> chunks = {"你好，", "我是小希。"})
        : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)), app(*f.d) {
        path = "/tmp/doll-ai-client-" + std::to_string(::getpid()) + "-" +
               std::to_string(g_client_sock.fetch_add(1)) + ".sock";
        asr = ai::mock::make_asr("你好，我是小希");
        tts = ai::mock::make_tts();
        AiDeps deps;
        deps.asr = asr;
        deps.tts = tts;
        deps.llm_endpoint.addr = "test";   // 事件注入模式
        server = ai::create(*f.d, *t, *ip, deps);
        llm.d = f.d.get();
        llm.events = ai::inbox(*server);
        ipc::listen(*ip, path, ai::inbox(*server));
        client = ai::open_client(*f.d, *t, *ip, app.pipe());
        hub = ipc::connect(*ip, path, ai::inbox(*client));
        ai::bind_hub(*client, hub);
        up = wait_until([&] { return ipc::peer_ids(*ip).size() == 2; }, kWait);
        for (PeerId id : ipc::peer_ids(*ip))
            if (id != hub) server_peer = id;
        ai::serve(*server, hub);
        llm_pump = std::thread([this, chunks = std::move(chunks), llm_delay_ms] {
            while (!pump_stop.load(std::memory_order_acquire)) {
                if (!ai::has_llm_task(*server)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    continue;
                }
                for (const std::string& chunk : chunks) {
                    if (pump_stop.load() || !ai::has_llm_task(*server)) break;
                    if (llm_delay_ms)
                        std::this_thread::sleep_for(std::chrono::milliseconds(llm_delay_ms));
                    llm.push("data: {\"choices\":[{\"delta\":{\"content\":\"" + chunk +
                             "\"}}]}\n\n");
                }
                if (ai::has_llm_task(*server)) llm.push("data: [DONE]\n\n");
                while (!pump_stop.load() && ai::has_llm_task(*server))
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }

    ~ClientHarness() {
        pump_stop.store(true, std::memory_order_release);
        if (llm_pump.joinable()) llm_pump.join();
        ai::stop(*server);
        ai::stop(*client);
        client.reset();
        server.reset();
        ipc::stop(*ip);
        ::unlink(path.c_str());
    }

    bool write_audio(uint32_t sequence, bool is_final) {
        return ipc::write_data(*ip, server_peer,
                               voice_block(kAsrSrc, sequence, is_final,
                                           pcm_block(kBlockSamples, 1200)));
    }

    std::vector<Event> of_type(EventType type) {
        std::vector<Event> out;
        for (const Event& ev : app.all())
            if (ev.type == type) out.push_back(ev);
        return out;
    }

    std::vector<DataBlockView> take_blocks(std::vector<Event>& events) {
        std::vector<DataBlockView> blocks;
        for (Event& ev : events) {
            if (ev.type != kTypeIpcDataReady) continue;
            auto view = std::any_cast<DataBlockView>(ev.payload);
            blocks.push_back(view);
        }
        return blocks;
    }
};

}  // namespace

TEST_CASE("06 客户端：asr_open 经 02 建流，音频块回 512 终稿", "[06][client][ipc]") {
    struct Fx {
        std::unique_ptr<ClientHarness> h;
        TaskId task = 0;
        bool acked = false;
        bool wrote = false;
        std::vector<Event> finals;
    };

    auto build_asr_stream = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<ClientHarness>();
        return fx;
    };
    auto run_open_and_feed = [](Fx& fx) {
        fx.task = ai::asr_open(*fx.h->client, make_asr_spec(kAsrSrc), fx.h->app.pipe());
        fx.acked = fx.h->app.wait_type(kTypeAiOpenAck, kWait);
        fx.wrote = fx.h->write_audio(0, true);
        fx.h->app.wait_type(kTypeAsrFinal, kWait);
        fx.finals = fx.h->of_type(kTypeAsrFinal);
    };
    auto expect_final_text = [](const Fx& fx) {
        REQUIRE(fx.h->up);
        REQUIRE(fx.task != 0);
        REQUIRE(fx.acked);
        REQUIRE(fx.wrote);
        REQUIRE(fx.finals.size() == 1u);
        bool ack_matches = false;
        for (const Event& ev : fx.h->of_type(kTypeAiOpenAck))
            if (std::any_cast<TaskId>(ev.payload) == fx.task) ack_matches = true;
        REQUIRE(ack_matches);
        const auto& result = std::any_cast<const AsrResult&>(fx.finals[0].payload);
        REQUIRE(result.task == fx.task);
        REQUIRE(result.text == "你好，我是小希");
    };

    auto fx = build_asr_stream();
    run_open_and_feed(*fx);
    expect_final_text(*fx);
}

TEST_CASE("06 客户端：llm_request 自动回流增量并正常结案", "[06][client][ipc]") {
    struct Fx {
        std::unique_ptr<ClientHarness> h;
        TaskId task = 0;
        std::vector<Event> deltas;
        std::optional<LlmDone> done;
    };

    auto build_llm_client = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<ClientHarness>();
        return fx;
    };
    auto run_llm = [](Fx& fx) {
        fx.task = ai::llm_request(*fx.h->client, make_llm_request(), fx.h->app.pipe(),
                                  kLlmTimeoutNs);
        fx.h->app.wait_type(kTypeLlmDone, kWait);
        fx.deltas = fx.h->of_type(kTypeLlmDelta);
        const auto dones = fx.h->of_type(kTypeLlmDone);
        if (!dones.empty()) fx.done = std::any_cast<LlmDone>(dones.back().payload);
    };
    auto expect_streamed_text = [](const Fx& fx) {
        REQUIRE(fx.h->up);
        REQUIRE(fx.task != 0);
        REQUIRE(fx.deltas.size() == 2u);
        std::string text;
        for (const Event& ev : fx.deltas)
            text += std::any_cast<const LlmDelta&>(ev.payload).text;
        REQUIRE(text == "你好，我是小希。");
        REQUIRE(fx.done.has_value());
        REQUIRE(fx.done->task == fx.task);
        REQUIRE(fx.done->status == int32_t(AiErr::kOk));
    };

    auto fx = build_llm_client();
    run_llm(*fx);
    expect_streamed_text(*fx);
}

TEST_CASE("06 客户端：快速首增量不会被 kTimeout 误杀", "[06][client][ipc]") {
    struct Fx {
        std::unique_ptr<ClientHarness> h;
        TaskId task = 0;
        std::vector<LlmDone> dones;
    };

    auto build_fast_llm = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<ClientHarness>();
        return fx;
    };
    auto run_short_timeout = [](Fx& fx) {
        fx.task = ai::llm_request(*fx.h->client, make_llm_request(), fx.h->app.pipe(),
                                  100'000'000ull);
        fx.h->app.wait_type(kTypeLlmDone, kWait);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        for (const Event& ev : fx.h->of_type(kTypeLlmDone))
            fx.dones.push_back(std::any_cast<LlmDone>(ev.payload));
    };
    auto expect_only_ok_done = [](const Fx& fx) {
        REQUIRE(fx.h->up);
        REQUIRE(fx.task != 0);
        REQUIRE(fx.dones.size() == 1u);
        REQUIRE(fx.dones[0].status == int32_t(AiErr::kOk));
    };

    auto fx = build_fast_llm();
    run_short_timeout(*fx);
    expect_only_ok_done(*fx);
}

TEST_CASE("06 客户端：synthesize 回 580/581 且 PCM 块按 route 上环", "[06][client][ipc]") {
    struct Fx {
        std::unique_ptr<ClientHarness> h;
        TaskId task = 0;
        std::vector<Event> begins;
        std::vector<Event> dones;
        std::vector<Event> data_events;
        std::vector<DataBlockView> blocks;
        std::vector<VoiceBlockHeader> headers;
    };

    auto build_tts_client = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<ClientHarness>();
        return fx;
    };
    auto run_tts = [](Fx& fx) {
        fx.task = ai::synthesize(*fx.h->client, make_tts_spec(kRoute), "你好",
                                 fx.h->app.pipe());
        fx.h->app.wait_type(kTypeTtsDone, kWait);
        wait_until([&] { return fx.h->app.count(kTypeIpcDataReady) >= 2u; }, kWait);
        fx.begins = fx.h->of_type(kTypeTtsBegin);
        fx.dones = fx.h->of_type(kTypeTtsDone);
        fx.data_events = fx.h->of_type(kTypeIpcDataReady);
        fx.blocks = fx.h->take_blocks(fx.data_events);
        for (const DataBlockView& view : fx.blocks) {
            VoiceBlockHeader header{};
            std::memcpy(&header, view.data, sizeof header);
            fx.headers.push_back(header);
        }
    };
    auto expect_blocks = [](const Fx& fx) {
        REQUIRE(fx.h->up);
        REQUIRE(fx.task != 0);
        REQUIRE(fx.begins.size() == 1u);
        REQUIRE(fx.dones.size() == 1u);
        REQUIRE(fx.blocks.size() >= 2u);
        REQUIRE(fx.headers.front().peer == kRoute);
        REQUIRE(fx.headers.front().pcm_len > 0u);
        REQUIRE(fx.headers.back().meta.is_final == 1u);
    };

    auto fx = build_tts_client();
    run_tts(*fx);
    expect_blocks(*fx);
    for (DataBlockView& view : fx->blocks) ipc::release(*fx->h->ip, view);
}

TEST_CASE("06 客户端：cancel 摘除任务并回 501", "[06][client][ipc]") {
    struct Fx {
        std::unique_ptr<ClientHarness> h;
        TaskId task = 0;
        bool cancelled = false;
        std::vector<Event> acks;
    };

    auto build_cancel = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<ClientHarness>();
        return fx;
    };
    auto run_cancel = [](Fx& fx) {
        fx.task = ai::asr_open(*fx.h->client, make_asr_spec(kAsrSrc), fx.h->app.pipe());
        fx.cancelled = ai::cancel(*fx.h->client, fx.task);
        fx.h->app.wait_type(kTypeAiCancelDone, kWait);
        fx.acks = fx.h->of_type(kTypeAiCancelDone);
    };
    auto expect_ack = [](const Fx& fx) {
        REQUIRE(fx.h->up);
        REQUIRE(fx.task != 0);
        REQUIRE(fx.cancelled);
        REQUIRE(fx.acks.size() == 1u);
        REQUIRE(std::any_cast<TaskId>(fx.acks[0].payload) == fx.task);
    };

    auto fx = build_cancel();
    run_cancel(*fx);
    expect_ack(*fx);
}

TEST_CASE("06 客户端：未绑定 hub 时门面一律返回 0", "[06][client][ipc]") {
    struct Fx {
        std::unique_ptr<LoopFixture> f;
        TimerPtr t;
        IpcPtr ip;
        std::unique_ptr<EventBox> app;
        ai::AiPtr client;
        TaskId asr = 1;
        TaskId llm = 1;
        TaskId tts = 1;
        bool cancel = true;
    };

    auto build_unbound_client = [] {
        auto fx = std::make_unique<Fx>();
        fx->f = std::make_unique<LoopFixture>();
        fx->t = tmr::create(*fx->f->d);
        fx->ip = ipc::create(*fx->f->d, *fx->t);
        fx->app = std::make_unique<EventBox>(*fx->f->d);
        fx->client = ai::open_client(*fx->f->d, *fx->t, *fx->ip, fx->app->pipe());
        return fx;
    };
    auto run_calls = [](Fx& fx) {
        fx.asr = ai::asr_open(*fx.client, make_asr_spec(kAsrSrc), fx.app->pipe());
        fx.llm = ai::llm_request(*fx.client, make_llm_request(), fx.app->pipe(), kLlmTimeoutNs);
        fx.tts = ai::synthesize(*fx.client, make_tts_spec(kRoute), "你好", fx.app->pipe());
        fx.cancel = ai::cancel(*fx.client, 1);
    };
    auto expect_rejected = [](const Fx& fx) {
        REQUIRE(fx.asr == 0);
        REQUIRE(fx.llm == 0);
        REQUIRE(fx.tts == 0);
        REQUIRE_FALSE(fx.cancel);
    };

    auto fx = build_unbound_client();
    run_calls(*fx);
    expect_rejected(*fx);
}

TEST_CASE("06：第二个 llm_request 被拒且首个照常完成", "[06][client][ipc]") {
    struct Fx {
        std::unique_ptr<ClientHarness> h;
        TaskId first = 0;
        TaskId second = 1;
        std::vector<LlmDone> dones;
        std::vector<AiErrorInfo> errors;
    };

    auto build_slow_llm = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<ClientHarness>(20);
        return fx;
    };
    auto run_second_request = [](Fx& fx) {
        fx.first = ai::llm_request(*fx.h->client, make_llm_request(), fx.h->app.pipe(),
                                   kLlmTimeoutNs);
        fx.second = ai::llm_request(*fx.h->client, make_llm_request(), fx.h->app.pipe(),
                                    kLlmTimeoutNs);
        fx.h->app.wait_type(kTypeLlmDone, kWait);
        fx.h->app.wait_type(kTypeAiError, kWait);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        for (const Event& ev : fx.h->of_type(kTypeLlmDone))
            fx.dones.push_back(std::any_cast<LlmDone>(ev.payload));
        for (const Event& ev : fx.h->of_type(kTypeAiError))
            fx.errors.push_back(std::any_cast<AiErrorInfo>(ev.payload));
    };
    auto expect_first_survives = [](const Fx& fx) {
        REQUIRE(fx.h->up);
        REQUIRE(fx.first != 0);
        REQUIRE(fx.second != 0);
        REQUIRE(fx.dones.size() == 1u);
        REQUIRE(fx.dones[0].task == fx.first);
        REQUIRE(fx.dones[0].status == int32_t(AiErr::kOk));
        bool rejected = false;
        for (const AiErrorInfo& error : fx.errors)
            if (error.task == fx.second && error.err == int32_t(AiErr::kRejected))
                rejected = true;
        REQUIRE(rejected);
    };

    auto fx = build_slow_llm();
    run_second_request(*fx);
    expect_first_survives(*fx);
}
