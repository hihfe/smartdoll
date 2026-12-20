#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "ai.h"
#include "ai_internal.h"
#include "ai_mock.h"
#include "common/fixture.h"
#include "common/llm_injector.h"
#include "dlg.h"
#include "dlg_internal.h"
#include "ipc_internal.h"
#include "relay.h"

using namespace doll::test;

namespace {

std::atomic<int> g_dlg_sock{0};

constexpr auto kWait = std::chrono::milliseconds(3000);
constexpr uint32_t kMic = 7;
constexpr uint32_t kSpk = 7;
constexpr uint32_t kPeriodFrames = 320;
constexpr uint32_t kSampleRate = 16000;

DialogSpec make_spec(int64_t idle_ms = 60'000, uint64_t watch_ns = 5'000'000'000ull) {
    DialogSpec spec;
    spec.persona = "小希";
    spec.max_history = 8;
    spec.llm_first_ns = 2'000'000'000ull;
    spec.idle_ns = uint64_t(idle_ms) * 1'000'000ull;
    spec.watch_ns = watch_ns;
    spec.sentence_max = 60;
    return spec;
}

Route make_route(uint32_t mic = kMic, uint32_t spk = kSpk) {
    Route route;
    route.kind = kRouteLocal;
    route.mic = mic;
    route.spk = spk;
    route.fmt = AudioFormat{kSampleRate, 1, 16, kPeriodFrames};
    return route;
}

constexpr TerminalId kTerminalId = 7;
constexpr uint64_t   kTerminalBeginTs = 1;
constexpr uint64_t   kTerminalEndTs = 2;

std::string terminal_command_envelope(std::string_view command, uint64_t ts) {
    return std::string(R"({"dst":"dialog","ev":201,"pipe":1,"ts":)") + std::to_string(ts) +
           R"(,"from":7,"header":{"source":"7","msg_type":"command","timestamp":)" +
           std::to_string(ts) + R"(},"command":")" + std::string(command) +
           R"(","params":"{}"})";
}

Event make_terminal_command_event(dlg::Dialog& dialog, std::string body) {
    Event ev{};
    ev.type = kTypeIpcNotify;
    ev.pipe = dlg::inbox(dialog);
    ev.ts_ns = clock_ns();
    ev.payload = IpcMessageView{0, IpcHeader{}, std::move(body)};
    ev.def = &kTypeIpcNotify;
    return ev;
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

VoiceMeta meta_for(uint32_t sequence) {
    VoiceMeta meta{};
    meta.sample_rate = kSampleRate;
    meta.channels = 1;
    meta.bits_per_sample = 16;
    meta.sequence = sequence;
    return meta;
}

std::vector<std::byte> voice_payload(uint32_t peer, uint32_t sequence, bool final,
                                     std::span<const uint8_t> pcm) {
    VoiceBlockHeader header{};
    header.peer = peer;
    header.meta.sample_rate = kSampleRate;
    header.meta.channels = 1;
    header.meta.bits_per_sample = 16;
    header.meta.sequence = sequence;
    header.meta.is_final = final ? 1 : 0;
    header.pcm_len = uint32_t(pcm.size());
    std::vector<std::byte> out(sizeof(header) + pcm.size());
    std::memcpy(out.data(), &header, sizeof header);
    if (!pcm.empty()) std::memcpy(out.data() + sizeof(header), pcm.data(), pcm.size());
    return out;
}

struct DlgHarness {
    LoopFixture f;
    TimerPtr    t;
    IpcPtr      ip;
    EventBox    obs;
    std::shared_ptr<AsrEngine>    asr;
    std::shared_ptr<TtsEngine>    tts;
    LlmInjector   llm;
    ai::AiPtr     ai;
    dlg::DialogPtr dialog;
    std::string path;
    PeerId      dialog_peer = 0;
    SessionId   sid = 0;
    bool        up = false;
    uint32_t    feed_seq = 0;
    std::map<uint32_t, uint32_t> feed_seqs;
    std::atomic<bool> pump_stop{false};
    std::thread       llm_pump;

    explicit DlgHarness(bool with_llm = true, bool with_tts = true, uint32_t llm_delay_ms = 0,
                        DialogSpec spec = make_spec(), bool auto_begin = true)
        : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)), obs(*f.d) {
        path = "/tmp/doll-dlg-" + std::to_string(::getpid()) + "-" +
               std::to_string(g_dlg_sock.fetch_add(1)) + ".sock";
        asr = ai::mock::make_asr("介绍一下自己");
        if (with_tts) tts = ai::mock::make_tts();
        AiDeps deps;
        deps.asr = asr;
        deps.tts = tts;
        deps.kws = ai::mock::make_kws("小希", 2);
        if (with_llm) deps.llm_endpoint.addr = "test";
        ai = ai::create(*f.d, *t, *ip, deps);
        llm.d = f.d.get();
        llm.events = ai::inbox(*ai);
        ipc::listen(*ip, path, ai::inbox(*ai));
        dialog = dlg::create(*f.d, *t, *ip, spec, obs.pipe());
        dialog_peer = ipc::connect(*ip, path, dlg::inbox(*dialog));
        up = wait_until([&] { return ipc::peer_ids(*ip).size() == 2; }, kWait);
        ai::serve(*ai, dialog_peer);
        dlg::bind_ai(*dialog, *ai);
        dlg::bind_hub(*dialog, 0);
        dlg::set_tag_out(*dialog, false);
        if (auto_begin) {
            sid = dlg::begin(*dialog, make_route());
        }
        if (with_llm) {
            llm_pump = std::thread([this, llm_delay_ms] {
                const std::vector<std::string> chunks{"你好，", "我是小希。"};
                while (!pump_stop.load(std::memory_order_acquire)) {
                    if (!ai::has_llm_task(*ai)) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        continue;
                    }
                    for (const std::string& chunk : chunks) {
                        if (pump_stop.load() || !ai::has_llm_task(*ai)) break;
                        if (llm_delay_ms)
                            std::this_thread::sleep_for(
                                std::chrono::milliseconds(llm_delay_ms));
                        llm.push("data: {\"choices\":[{\"delta\":{\"content\":\"" +
                                 chunk + "\"}}]}\n\n");
                    }
                    if (ai::has_llm_task(*ai)) llm.push("data: [DONE]\n\n");
                    while (!pump_stop.load() && ai::has_llm_task(*ai))
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            });
        }
    }

    ~DlgHarness() {
        pump_stop.store(true, std::memory_order_release);
        if (llm_pump.joinable()) llm_pump.join();
        dlg::stop(*dialog);
        ai::stop(*ai);
        dialog.reset();
        ai.reset();
        ipc::stop(*ip);
        ::unlink(path.c_str());
    }

    void feed_voiced(uint32_t src, size_t blocks) {
        const auto pcm = pcm_block(kPeriodFrames, 1200);
        uint32_t& sequence = feed_seqs[src];
        for (size_t i = 0; i < blocks; ++i)
            ai::feed_audio(*ai, src, meta_for(sequence++), std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(pcm.data()), pcm.size()));
    }

    void feed_silence(uint32_t src, size_t blocks) {
        const auto pcm = pcm_block(kPeriodFrames, 0);
        uint32_t& sequence = feed_seqs[src];
        for (size_t i = 0; i < blocks; ++i)
            ai::feed_audio(*ai, src, meta_for(sequence++), std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(pcm.data()), pcm.size()));
    }

    void feed_sentence(uint32_t src = kMic) {
        feed_voiced(src, 10);
        feed_silence(src, 20);
    }

    SessionId begin_session(const Route& route) { return dlg::begin(*dialog, route); }

    bool wait_asr_ready(SessionId id) {
        return wait_until(
            [&] {
                const auto current = dlg::info(*dialog, id);
                return current.has_value() && current->asr_ready;
            },
            kWait);
    }

    std::vector<Turn> turns() {
        std::vector<Turn> out;
        for (const Event& ev : obs.all())
            if (ev.type == kTypeDlgTurnEnd) out.push_back(std::any_cast<Turn>(ev.payload));
        return out;
    }

    std::vector<Sentence> sentences() {
        std::vector<Sentence> out;
        for (const Event& ev : obs.all())
            if (ev.type == kTypeDlgSentence) out.push_back(std::any_cast<Sentence>(ev.payload));
        return out;
    }

    bool wait_turns(size_t count) {
        return wait_until([&] { return turns().size() >= count; }, kWait);
    }

    bool wait_listening() {
        return wait_until(
            [&] {
                const auto current = dlg::info(*dialog, sid);
                return current.has_value() && current->state == kDlgListening;
            },
            kWait);
    }
};

}

TEST_CASE("dlg：两轮对话走完 512→550→580→581 并归档两轮", "[dlg][mech]") {
    struct Fx {
        std::unique_ptr<DlgHarness> h;
        bool first_ready = false;
        bool second_ready = false;
        bool listened = false;
        std::vector<Turn> turns;
        std::vector<Sentence> sentences;
        std::optional<dlg::DialogInfo> last_info;
    };

    auto build_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<DlgHarness>();
        return fx;
    };
    auto run_two_turns = [](Fx& fx) {
        fx.h->feed_sentence();
        fx.first_ready = fx.h->wait_turns(1);
        fx.listened = fx.h->wait_listening();
        fx.h->feed_sentence();
        fx.second_ready = fx.h->wait_turns(2);
        fx.turns = fx.h->turns();
        fx.sentences = fx.h->sentences();
        fx.last_info = dlg::info(*fx.h->dialog, fx.h->sid);
    };
    auto expect_two_turns = [](const Fx& fx) {
        REQUIRE(fx.h->up);
        REQUIRE(fx.h->sid != 0);
        REQUIRE(fx.first_ready);
        REQUIRE(fx.listened);
        REQUIRE(fx.second_ready);
        REQUIRE(fx.turns.size() == 2u);
        REQUIRE(fx.turns[0].turn_seq == 0u);
        REQUIRE(fx.turns[1].turn_seq == 1u);
        REQUIRE(fx.turns[0].heard == "介绍一下自己");
        REQUIRE(fx.turns[0].reply == "你好，我是小希。");
        REQUIRE(fx.turns[0].status == int32_t(DlgErr::kOk));
        REQUIRE(fx.turns[1].status == int32_t(DlgErr::kOk));
        REQUIRE(fx.last_info.has_value());
        REQUIRE(fx.last_info->history == 2u);
        REQUIRE_FALSE(fx.sentences.empty());
        REQUIRE(fx.sentences.front().text == "你好，我是小希。");
    };

    auto fx = build_harness();
    run_two_turns(*fx);
    expect_two_turns(*fx);
}

TEST_CASE("dlg：思考态收到 SpeechBegin 触发 barge-in，本轮归档 kInterrupted", "[dlg][mech]") {
    struct Fx {
        std::unique_ptr<DlgHarness> h;
        bool thinking = false;
        bool interrupted = false;
        bool recovered = false;
        std::vector<Turn> turns;
    };

    auto build_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<DlgHarness>(true, true, 120);
        return fx;
    };
    auto run_barge_in = [](Fx& fx) {
        fx.h->feed_sentence();
        fx.thinking = wait_until(
            [&] {
                const auto info = dlg::info(*fx.h->dialog, fx.h->sid);
                return info.has_value() && info->state == kDlgThinking;
            },
            kWait);
        const auto info = dlg::info(*fx.h->dialog, fx.h->sid);
        Event begin{};
        begin.type = kTypeSpeechBegin;
        begin.pipe = dlg::inbox(*fx.h->dialog);
        begin.ts_ns = clock_ns();
        begin.payload = SpeechSeg{info ? info->asr : 0, 0, begin.ts_ns};
        begin.def = &kTypeSpeechBegin;
        disp::post(*fx.h->f.d, begin);
        fx.interrupted = fx.h->wait_turns(1);
        fx.h->feed_sentence();
        fx.recovered = fx.h->wait_turns(2);
        fx.turns = fx.h->turns();
    };
    auto expect_interrupted_then_ok = [](const Fx& fx) {
        REQUIRE(fx.thinking);
        REQUIRE(fx.interrupted);
        REQUIRE(fx.recovered);
        REQUIRE(fx.turns.size() == 2u);
        REQUIRE(fx.turns[0].status == int32_t(DlgErr::kInterrupted));
        REQUIRE(fx.turns[1].status == int32_t(DlgErr::kOk));
    };

    auto fx = build_harness();
    run_barge_in(*fx);
    expect_interrupted_then_ok(*fx);
}

TEST_CASE("dlg：关闭 barge-in 后思考态 SpeechBegin 不打断本轮", "[dlg][mech]") {
    struct Fx {
        std::unique_ptr<DlgHarness> h;
        bool thinking = false;
        bool completed = false;
        std::vector<Turn> turns;
    };

    auto build_no_barge = [] {
        auto spec = make_spec();
        spec.barge_in = false;
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<DlgHarness>(true, true, 200, spec);
        return fx;
    };
    auto run_speech_begin = [](Fx& fx) {
        fx.h->feed_sentence();
        fx.thinking = wait_until(
            [&] {
                const auto info = dlg::info(*fx.h->dialog, fx.h->sid);
                return info.has_value() && info->state == kDlgThinking;
            },
            kWait);
        const auto info = dlg::info(*fx.h->dialog, fx.h->sid);
        Event begin{};
        begin.type = kTypeSpeechBegin;
        begin.pipe = dlg::inbox(*fx.h->dialog);
        begin.ts_ns = clock_ns();
        begin.payload = SpeechSeg{info ? info->asr : 0, 0, begin.ts_ns};
        begin.def = &kTypeSpeechBegin;
        disp::post(*fx.h->f.d, begin);
        Event final_ev{};
        final_ev.type = kTypeAsrFinal;
        final_ev.pipe = dlg::inbox(*fx.h->dialog);
        final_ev.ts_ns = clock_ns();
        final_ev.payload = AsrResult{info ? info->asr : 0, 0, "插话", 0.0f, final_ev.ts_ns};
        final_ev.def = &kTypeAsrFinal;
        disp::post(*fx.h->f.d, final_ev);
        fx.completed = fx.h->wait_turns(1);
        fx.h->wait_listening();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        fx.turns = fx.h->turns();
    };
    auto expect_turn_not_interrupted = [](const Fx& fx) {
        REQUIRE(fx.thinking);
        REQUIRE(fx.completed);
        REQUIRE(fx.turns.size() == 1u);
        REQUIRE(fx.turns[0].status == int32_t(DlgErr::kOk));
    };

    auto fx = build_no_barge();
    run_speech_begin(*fx);
    expect_turn_not_interrupted(*fx);
}

TEST_CASE("dlg：LLM 不可用时说兜底话并归档 kLlmFail", "[dlg][mech]") {
    struct Fx {
        std::unique_ptr<DlgHarness> h;
        bool done = false;
        std::vector<Turn> turns;
        std::vector<Sentence> sentences;
    };

    auto build_without_llm = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<DlgHarness>(false, true);
        return fx;
    };
    auto run_turn = [](Fx& fx) {
        fx.h->feed_sentence();
        fx.done = fx.h->wait_turns(1);
        fx.turns = fx.h->turns();
        fx.sentences = fx.h->sentences();
    };
    auto expect_fallback = [](const Fx& fx) {
        REQUIRE(fx.done);
        REQUIRE(fx.turns.size() == 1u);
        REQUIRE(fx.turns[0].status == int32_t(DlgErr::kLlmFail));
        REQUIRE_FALSE(fx.sentences.empty());
        REQUIRE(fx.sentences.back().text.find("没听清") != std::string::npos);
    };

    auto fx = build_without_llm();
    run_turn(*fx);
    expect_fallback(*fx);
}

TEST_CASE("dlg：TTS 不可用时一轮归档 kTtsFail 并回倾听", "[dlg][mech]") {
    struct Fx {
        std::unique_ptr<DlgHarness> h;
        bool done = false;
        bool listened = false;
        std::vector<Turn> turns;
    };

    auto build_without_tts = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<DlgHarness>(true, false);
        return fx;
    };
    auto run_turn = [](Fx& fx) {
        fx.h->feed_sentence();
        fx.done = fx.h->wait_turns(1);
        fx.listened = fx.h->wait_listening();
        fx.turns = fx.h->turns();
    };
    auto expect_tts_failure = [](const Fx& fx) {
        REQUIRE(fx.done);
        REQUIRE(fx.listened);
        REQUIRE(fx.turns.size() == 1u);
        REQUIRE(fx.turns[0].status == int32_t(DlgErr::kTtsFail));
    };

    auto fx = build_without_tts();
    run_turn(*fx);
    expect_tts_failure(*fx);
}

TEST_CASE("dlg：空闲超时回待机并结束会话", "[dlg][mech]") {
    struct Fx {
        std::unique_ptr<DlgHarness> h;
        bool idle_event = false;
        bool ended = false;
        size_t sessions = 1;
    };

    auto build_idle_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<DlgHarness>(true, true, 0, make_spec(100));
        return fx;
    };
    auto run_idle = [](Fx& fx) {
        fx.idle_event = fx.h->obs.wait_type(kTypeDlgState, kWait);
        const bool saw_idle = wait_until(
            [&] {
                for (const Event& ev : fx.h->obs.all()) {
                    if (ev.type != kTypeDlgState) continue;
                    if (std::any_cast<DlgStateInfo>(ev.payload).state == kDlgIdle) return true;
                }
                return false;
            },
            std::chrono::milliseconds(1000));
        fx.idle_event = fx.idle_event && saw_idle;
        fx.sessions = dlg::session_count(*fx.h->dialog);
        fx.ended = !dlg::info(*fx.h->dialog, fx.h->sid).has_value();
    };
    auto expect_idle = [](const Fx& fx) {
        REQUIRE(fx.idle_event);
        REQUIRE(fx.sessions == 0u);
        REQUIRE(fx.ended);
    };

    auto fx = build_idle_harness();
    run_idle(*fx);
    expect_idle(*fx);
}

TEST_CASE("dlg：入站 TTS 块剥语音头换封为 05 裸 PCM 上 hub", "[dlg][mech]") {
    struct Fx {
        std::unique_ptr<DlgHarness> h;
        std::unique_ptr<EventBox> sink;
        PeerId sink_peer = 0;
        std::vector<uint8_t> pcm = {1, 2, 3, 4, 5, 6, 7, 8};
        std::vector<std::byte> inbound;
        std::vector<std::byte> tagged;
        bool posted = false;
        bool forwarded = false;
        std::vector<std::byte> received;
    };

    auto build_forwarding = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<DlgHarness>();
        fx->sink = std::make_unique<EventBox>(*fx->h->f.d);
        fx->sink_peer = ipc::connect(*fx->h->ip, fx->h->path, fx->sink->pipe());
        dlg::bind_hub(*fx->h->dialog, fx->sink_peer);
        dlg::set_tag_out(*fx->h->dialog, true);
        fx->inbound = voice_payload(kSpk, 0, true, fx->pcm);
        return fx;
    };
    auto run_forward = [](Fx& fx) {
        fx.tagged = relay::tagged(relay::kRoleAi, fx.inbound);
        DataBlockView view{fx.tagged.data(), fx.tagged.size(), 0xFFFFFFu, 0, 0, 0};
        Event ev{};
        ev.type = kTypeIpcDataReady;
        ev.pipe = dlg::inbox(*fx.h->dialog);
        ev.ts_ns = clock_ns();
        ev.payload = view;
        ev.def = &kTypeIpcDataReady;
        disp::post(*fx.h->f.d, ev);
        fx.posted = true;
        fx.forwarded = fx.sink->wait_type(kTypeIpcDataReady, kWait);
        for (const Event& got : fx.sink->all()) {
            if (got.type != kTypeIpcDataReady) continue;
            auto block = std::any_cast<DataBlockView>(got.payload);
            const auto* bytes = static_cast<const std::byte*>(block.data);
            fx.received.assign(bytes, bytes + block.len);
            ipc::release(*fx.h->ip, block);
        }
    };
    auto expect_tagged_pcm = [](const Fx& fx) {
        REQUIRE(fx.posted);
        REQUIRE(fx.forwarded);
        REQUIRE(fx.received.size() == relay::kTagBytes + fx.pcm.size());
        REQUIRE(static_cast<uint8_t>(fx.received[0]) == relay::kRoleStio);
        REQUIRE(std::memcmp(fx.received.data() + relay::kTagBytes, fx.pcm.data(),
                            fx.pcm.size()) == 0);
    };

    auto fx = build_forwarding();
    run_forward(*fx);
    expect_tagged_pcm(*fx);
}

TEST_CASE("dlg：多会话并存，任务事件按 TaskId 归属，结束一个不影响另一个", "[dlg][mech]") {
    struct Fx {
        std::unique_ptr<DlgHarness> h;
        SessionId first = 0;
        SessionId second = 0;
        uint32_t src_first = 0;
        uint32_t src_second = 0;
        bool ready_first = false;
        bool ready_second = false;
        bool turn_first = false;
        bool turn_second = false;
        size_t sessions_before_end = 0;
        size_t sessions_after_end = 0;
        std::vector<Turn> turns;
        std::optional<dlg::DialogInfo> second_info;
    };

    auto build_two_sessions = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<DlgHarness>();
        fx->first = fx->h->sid;
        fx->second = fx->h->begin_session(make_route(8, 8));
        if (const auto info = dlg::info(*fx->h->dialog, fx->first))
            fx->src_first = info->asr_src;
        if (const auto info = dlg::info(*fx->h->dialog, fx->second))
            fx->src_second = info->asr_src;
        fx->ready_first = fx->h->wait_asr_ready(fx->first);
        fx->ready_second = fx->h->wait_asr_ready(fx->second);
        fx->sessions_before_end = dlg::session_count(*fx->h->dialog);
        return fx;
    };
    auto run_two_turns = [](Fx& fx) {
        fx.h->feed_sentence(fx.src_first);
        fx.turn_first = fx.h->wait_turns(1);
        fx.h->feed_sentence(fx.src_second);
        fx.turn_second = fx.h->wait_turns(2);
        fx.turns = fx.h->turns();
        dlg::end(*fx.h->dialog, fx.first, int32_t(DlgErr::kOk));
        fx.sessions_after_end = dlg::session_count(*fx.h->dialog);
        fx.second_info = dlg::info(*fx.h->dialog, fx.second);
    };
    auto expect_sessions_isolated = [](const Fx& fx) {
        REQUIRE(fx.h->up);
        REQUIRE(fx.first != 0);
        REQUIRE(fx.second != 0);
        REQUIRE(fx.first != fx.second);
        REQUIRE(fx.src_first != fx.src_second);
        REQUIRE(fx.ready_first);
        REQUIRE(fx.ready_second);
        REQUIRE(fx.sessions_before_end == 2u);
        REQUIRE(fx.turn_first);
        REQUIRE(fx.turn_second);
        REQUIRE(fx.turns.size() == 2u);
        REQUIRE(fx.turns[0].session == fx.first);
        REQUIRE(fx.turns[0].turn_seq == 0u);
        REQUIRE(fx.turns[1].session == fx.second);
        REQUIRE(fx.turns[1].turn_seq == 0u);
        REQUIRE(fx.turns[0].heard == "介绍一下自己");
        REQUIRE(fx.sessions_after_end == 1u);
        REQUIRE(fx.second_info.has_value());
    };

    auto fx = build_two_sessions();
    run_two_turns(*fx);
    expect_sessions_isolated(*fx);
}

TEST_CASE("dlg：05 的 411/412 观测事件经控制面计数", "[dlg][mech]") {
    struct Fx {
        std::unique_ptr<DlgHarness> h;
        bool counted = false;
        uint64_t xruns = 0;
        uint64_t acks = 0;
    };

    auto build_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<DlgHarness>();
        return fx;
    };
    auto run_post_events = [](Fx& fx) {
        const auto post = [&](const char* body) {
            IpcMessageView view{};
            view.from = 0;
            view.head.type = uint16_t(EventType(kTypeIpcNotify));
            view.body = body;
            Event ev{};
            ev.type = kTypeIpcNotify;
            ev.pipe = dlg::inbox(*fx.h->dialog);
            ev.ts_ns = clock_ns();
            ev.payload = view;
            ev.def = &kTypeIpcNotify;
            disp::post(*fx.h->f.d, ev);
        };
        post(R"({"op":"device_event","ev":412,"dev":1,"xruns":3})");
        post(R"({"op":"device_event","ev":411,"dev":1,"seq":5})");
        fx.counted = wait_until(
            [&] {
                return dlg::device_events(*fx.h->dialog) == 1 &&
                       dlg::playback_acks(*fx.h->dialog) == 1;
            },
            kWait);
        fx.xruns = dlg::device_events(*fx.h->dialog);
        fx.acks = dlg::playback_acks(*fx.h->dialog);
    };
    auto expect_counted = [](const Fx& fx) {
        REQUIRE(fx.counted);
        REQUIRE(fx.xruns == 1u);
        REQUIRE(fx.acks == 1u);
    };

    auto fx = build_harness();
    run_post_events(*fx);
    expect_counted(*fx);
}

TEST_CASE("dlg：空闲唤醒命中后才开会话，会话内再命中不重复开", "[dlg][mech][wake]") {
    struct Fx {
        DialogSpec spec;
        std::unique_ptr<DlgHarness> h;
        bool started = false;
        bool ready = false;
        bool opened = false;
        bool turned = false;
        size_t sessions_after_turn = 0;
        size_t sessions_after_repeat = 0;
        std::vector<Turn> turns;
    };

    auto build_wake_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->spec = make_spec();
        fx->spec.wake_src = 1001;
        fx->spec.wake_keywords_buf = "x :x";
        fx->spec.wake_route = make_route();
        fx->h = std::make_unique<DlgHarness>(true, true, 0, fx->spec, false);
        return fx;
    };
    auto run_wake = [](Fx& fx) {
        fx.started = dlg::start_wake(*fx.h->dialog);
        fx.ready = dlg::wake_ready(*fx.h->dialog);
        fx.h->feed_voiced(1001, 2);
        fx.opened = wait_until([&] { return dlg::session_count(*fx.h->dialog) == 1; }, kWait);
        fx.h->feed_sentence(kMic);
        fx.turned = fx.h->wait_turns(1);
        fx.sessions_after_turn = dlg::session_count(*fx.h->dialog);
        fx.h->feed_voiced(1001, 2);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        fx.sessions_after_repeat = dlg::session_count(*fx.h->dialog);
        fx.turns = fx.h->turns();
    };
    auto expect_single_session = [](const Fx& fx) {
        REQUIRE(fx.started);
        REQUIRE(fx.ready);
        REQUIRE(fx.opened);
        REQUIRE(fx.turned);
        REQUIRE(fx.sessions_after_turn == 1u);
        REQUIRE(fx.sessions_after_repeat == 1u);
        REQUIRE(fx.turns.size() == 1u);
        REQUIRE(fx.turns[0].heard == "介绍一下自己");
        REQUIRE(fx.turns[0].status == int32_t(DlgErr::kOk));
    };

    auto fx = build_wake_harness();
    run_wake(*fx);
    expect_single_session(*fx);
}

TEST_CASE("dlg：终端消息信封命令 begin 建终端路会话", "[dlg][mech]") {
    struct Fx {
        std::unique_ptr<DlgHarness> h;
        bool begun = false;
        std::optional<dlg::DialogInfo> info;
    };

    auto build_idle_dialog = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<DlgHarness>(false, false, 0, make_spec(), false);
        return fx;
    };
    auto run_begin_command = [](Fx& fx) {
        disp::post(*fx.h->f.d,
                   make_terminal_command_event(*fx.h->dialog,
                                               terminal_command_envelope("begin",
                                                                          kTerminalBeginTs)));
        fx.begun = wait_until([&] { return dlg::session_count(*fx.h->dialog) == 1; }, kWait);
        fx.info = dlg::info(*fx.h->dialog, 1);
    };
    auto expect_terminal_session_begun = [](const Fx& fx) {
        REQUIRE(fx.h->up);
        REQUIRE(fx.begun);
        REQUIRE(fx.info.has_value());
        REQUIRE(fx.info->asr_src == kTerminalId);
    };

    auto fx = build_idle_dialog();
    run_begin_command(*fx);
    expect_terminal_session_begun(*fx);
}

TEST_CASE("dlg：终端消息信封命令 end 结束终端会话", "[dlg][mech]") {
    struct Fx {
        std::unique_ptr<DlgHarness> h;
        bool begun = false;
        bool ended = false;
        size_t remaining = 1;
    };

    auto build_idle_dialog = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<DlgHarness>(false, false, 0, make_spec(), false);
        return fx;
    };
    auto run_end_command = [](Fx& fx) {
        disp::post(*fx.h->f.d,
                   make_terminal_command_event(*fx.h->dialog,
                                               terminal_command_envelope("begin",
                                                                          kTerminalBeginTs)));
        fx.begun = wait_until([&] { return dlg::session_count(*fx.h->dialog) == 1; }, kWait);
        disp::post(*fx.h->f.d,
                   make_terminal_command_event(*fx.h->dialog,
                                               terminal_command_envelope("end",
                                                                          kTerminalEndTs)));
        fx.ended = wait_until([&] { return dlg::session_count(*fx.h->dialog) == 0; }, kWait);
        fx.remaining = dlg::session_count(*fx.h->dialog);
    };
    auto expect_terminal_session_ended = [](const Fx& fx) {
        REQUIRE(fx.h->up);
        REQUIRE(fx.begun);
        REQUIRE(fx.ended);
        REQUIRE(fx.remaining == 0u);
    };

    auto fx = build_idle_dialog();
    run_end_command(*fx);
    expect_terminal_session_ended(*fx);
}
