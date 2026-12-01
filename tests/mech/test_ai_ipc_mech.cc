// 06 接 02 机制测：真实 UDS/请求表/共享内存环上跑 RPC 分派、notify 事件回程、
// 入站音频块归流、DataLost 作废与并发对账。ASR/TTS/LLM 换 mock 引擎。
// 全部用例为 Arrange-Act-Assert 三段式（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "ai.h"
#include "ai_internal.h"
#include "common/fixture.h"
#include "ipc_internal.h"

using namespace doll::test;

namespace {

using json = nlohmann::json;

std::atomic<int> g_rpc_sock{0};

constexpr auto kWait = std::chrono::milliseconds(3000);
constexpr auto kStressWait = std::chrono::milliseconds(20000);
constexpr uint64_t kCallTimeoutNs = 5'000'000'000ull;
constexpr uint64_t kStressRequestTimeoutNs = 20'000'000'000ull;
constexpr uint32_t kRoute = 3;
constexpr uint32_t kAsrSrc = 7;
constexpr size_t kBlockSamples = 8;            // 8 × 2B = 16B/拍
constexpr size_t kStressStreams = 4;
constexpr size_t kStressBlocksPerStream = 1000;
constexpr uint32_t kStressSeed = 20261130;
constexpr size_t kBadBlockCount = 3000;        // 40B/块 > 64KiB 环，必须 release 才能写完
constexpr size_t kRpcThreads = 64;
constexpr size_t kRpcPerThread = 4;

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
                                   const std::vector<uint8_t>& pcm,
                                   std::optional<uint32_t> declared_len = std::nullopt) {
    VoiceBlockHeader header{};
    header.peer = src;
    header.meta = meta_for(sequence, is_final);
    header.pcm_len = declared_len.value_or(uint32_t(pcm.size()));
    std::vector<std::byte> block(sizeof(header) + pcm.size());
    std::memcpy(block.data(), &header, sizeof(header));
    if (!pcm.empty())
        std::memcpy(block.data() + sizeof(header), pcm.data(), pcm.size());
    return block;
}

struct MockAsr : AsrEngine {
    std::atomic<int> calls{0};
    std::mutex mu;
    size_t total_bytes = 0;

    std::expected<AsrDecoded, int32_t> decode(std::span<const std::byte> pcm,
                                              const AudioFormat&) override {
        calls.fetch_add(1);
        {
            std::lock_guard lk(mu);
            total_bytes += pcm.size();
        }
        return AsrDecoded{"ok", 0.9f};
    }

    size_t bytes() {
        std::lock_guard lk(mu);
        return total_bytes;
    }
};

struct MockTts : TtsEngine {
    std::atomic<int> block_count{2};
    std::atomic<int> block_bytes{4};
    AudioFormat native{16000, 1, 16, 0};

    AudioFormat format() const override { return native; }

    std::expected<void, int32_t> synthesize(std::string_view, const TtsSpec&,
                                            const TtsBlockSink& emit) override {
        const int count = block_count.load();
        const int bytes = block_bytes.load();
        for (int i = 0; i < count; ++i) {
            TtsBlock block;
            block.pcm.assign(size_t(bytes), std::byte(uint8_t(i)));
            block.is_final = (i == count - 1);
            if (!emit(std::move(block))) return {};
        }
        return {};
    }
};

struct MockLlm : LlmTransport {
    Dispatcher* d = nullptr;
    PipeId      events = kNoPipe;
    uint64_t    conn = 0;
    std::mutex  mu;
    std::vector<std::string> sent;

    uint64_t open(PipeId pipe) override {
        events = pipe;
        conn = 1;
        return conn;
    }
    bool send_text(uint64_t, std::string_view body) override {
        std::lock_guard lk(mu);
        sent.emplace_back(body);
        return true;
    }
    void close(uint64_t) override {}

    size_t sent_count() {
        std::lock_guard lk(mu);
        return sent.size();
    }
    std::string sent_at(size_t index) {
        std::lock_guard lk(mu);
        return sent.at(index);
    }
};

std::string asr_body(uint32_t src, PipeId events) {
    json body;
    body["op"] = "asr_open";
    body["src"] = src;
    body["fmt"] = {{"sample_rate", 16000},
                   {"channels", 1},
                   {"bits_per_sample", 16},
                   {"period_frames", 160}};
    body["seg"] = kSegUpstream;
    body["lang"] = "zh";
    body["events"] = events;
    return body.dump();
}

std::string llm_body(PipeId events) {
    json body;
    body["op"] = "llm";
    body["messages"] = {{"role", "user"}, {"content", "你好"}};
    body["options"] = {{"temperature", 0.2}};
    body["timeout_ns"] = 2'000'000'000ull;
    body["events"] = events;
    return body.dump();
}

std::string tts_body(PipeId events) {
    json body;
    body["op"] = "tts";
    body["route"] = kRoute;
    body["fmt"] = {{"sample_rate", 16000},
                   {"channels", 1},
                   {"bits_per_sample", 16},
                   {"period_frames", 8}};
    body["voice"] = "1";
    body["text"] = "你好";
    body["events"] = events;
    return body.dump();
}

std::string cancel_body(TaskId task) {
    json body;
    body["op"] = "cancel";
    body["task"] = task;
    return body.dump();
}

struct RpcHarness {
    LoopFixture f;
    TimerPtr    t;
    IpcPtr      ip;
    EventBox    box;
    std::shared_ptr<MockAsr> asr = std::make_shared<MockAsr>();
    std::shared_ptr<MockTts> tts = std::make_shared<MockTts>();
    MockLlm     llm;
    ai::AiPtr   ai;
    std::string path;
    PeerId      ai_side_peer = 0;    // 06 看到的对端（主进程）
    PeerId      main_side_peer = 0;  // 主进程看到的对端（06）
    bool        is_connected = false;

    RpcHarness() : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)), box(*f.d) {
        path = "/tmp/doll-ai-rpc-" + std::to_string(::getpid()) + "-" +
               std::to_string(g_rpc_sock.fetch_add(1)) + ".sock";
        llm.d = f.d.get();
        AiDeps deps;
        deps.asr = asr;
        deps.tts = tts;
        deps.llm = &llm;
        deps.data_peer = 0;
        ai = ai::create(*f.d, *t, *ip, std::move(deps));
        ipc::listen(*ip, path, ai::inbox(*ai));
        main_side_peer = ipc::connect(*ip, path, box.pipe());
        is_connected = wait_until([&] { return ipc::peer_ids(*ip).size() == 2; }, kWait);
        if (is_connected) {
            for (PeerId id : ipc::peer_ids(*ip))
                if (id != main_side_peer) ai_side_peer = id;
        }
        ai::serve(*ai, main_side_peer);
    }

    ~RpcHarness() {
        const size_t pending = ai::task_count(*ai);   // stop 会为每个在飞任务回一条事件
        const size_t before = box.all().size();
        ai::stop(*ai);
        if (pending > 0) box.wait_count(before + pending, kWait);
        ai.reset();
        ipc::stop(*ip);                               // 等 stop 事件落盒后再关环/套接字，避免写到半关连接
        ::unlink(path.c_str());
    }

    struct RpcResult {
        RequestId id = 0;
        bool has_response = false;
        std::string response_body;
    };

    std::optional<IpcMessageView> response_of(RequestId id) {
        for (const Event& ev : box.all()) {
            if (ev.type != kTypeIpcResponse) continue;
            auto view = std::any_cast<IpcMessageView>(ev.payload);
            if (view.head.request_id == id) return view;
        }
        return std::nullopt;
    }

    RequestId request_async(const std::string& request_body,
                            uint64_t timeout_ns = kCallTimeoutNs) {
        IpcMessage message{};
        message.body = request_body;
        return ipc::request(*ip, main_side_peer, message, box.pipe(), timeout_ns);
    }

    RpcResult request(const std::string& request_body,
                      uint64_t timeout_ns = kCallTimeoutNs) {
        RpcResult result;
        result.id = request_async(request_body, timeout_ns);
        result.has_response = wait_until([&] { return response_of(result.id).has_value(); }, kWait);
        if (const auto view = response_of(result.id)) result.response_body = view->body;
        return result;
    }

    std::vector<Event> notifications() {
        std::vector<Event> out;
        for (const Event& ev : box.all()) {
            if (ev.type != kTypeIpcNotify) continue;
            const auto view = std::any_cast<IpcMessageView>(ev.payload);
            auto decoded = ai::decode_event_envelope(view.body);
            if (decoded) out.push_back(std::move(*decoded));
        }
        return out;
    }

    std::vector<Event> notifications_of(EventType type) {
        std::vector<Event> out;
        for (Event& ev : notifications())
            if (ev.type == type) out.push_back(std::move(ev));
        return out;
    }

    bool wait_notification(EventType type, std::chrono::milliseconds timeout = kWait) {
        return wait_until(
            [&] {
                for (const Event& ev : notifications())
                    if (ev.type == type) return true;
                return false;
            },
            timeout);
    }

    bool wait_data_blocks(size_t count, std::chrono::milliseconds timeout = kWait) {
        return wait_until([&] { return box.count(kTypeIpcDataReady) >= count; }, timeout);
    }

    bool wait_notification_count(EventType type, size_t count,
                                 std::chrono::milliseconds timeout = kWait) {
        return wait_until(
            [&] {
                size_t seen = 0;
                for (const Event& ev : notifications())
                    if (ev.type == type) ++seen;
                return seen >= count;
            },
            timeout);
    }

    bool write_raw(const std::vector<std::byte>& bytes,
                   std::chrono::milliseconds timeout = kWait) {
        const auto deadline = Clock::now() + timeout;
        while (Clock::now() < deadline) {
            if (ipc::write_data(*ip, ai_side_peer, bytes)) return true;
            std::this_thread::yield();
        }
        return false;
    }

    bool write_audio(uint32_t src, uint32_t sequence, bool is_final,
                     const std::vector<uint8_t>& pcm = pcm_block(kBlockSamples, 1000)) {
        return write_raw(voice_block(src, sequence, is_final, pcm));
    }

    struct PcmBlock {
        VoiceBlockHeader header{};
        std::vector<uint8_t> payload;
    };

    std::vector<PcmBlock> take_pcm_blocks() {
        std::vector<PcmBlock> out;
        for (const Event& ev : box.all()) {
            if (ev.type != kTypeIpcDataReady) continue;
            auto view = std::any_cast<DataBlockView>(ev.payload);
            PcmBlock block;
            std::memcpy(&block.header, view.data, sizeof(block.header));
            const auto* pcm = static_cast<const uint8_t*>(view.data) + sizeof(block.header);
            block.payload.assign(pcm, pcm + block.header.pcm_len);
            out.push_back(std::move(block));
            ipc::release(*ip, view);
        }
        return out;
    }

    RpcResult send_asr_open(uint32_t src) { return request(asr_body(src, box.pipe())); }

    std::optional<TaskId> task_of_id(const std::string& response_body) {
        const json body = json::parse(response_body, nullptr, false);
        if (body.is_discarded() || !body.value("ok", false)) return std::nullopt;
        return TaskId(body.value("task", 0ull));
    }

    std::optional<TaskId> task_of(const RpcResult& result) {
        if (!result.has_response) return std::nullopt;
        return task_of_id(result.response_body);
    }

    std::optional<TaskId> open_asr(uint32_t src) { return task_of(send_asr_open(src)); }
};

}  // namespace

TEST_CASE("06+02：asr_open RPC 建单并登记一条流", "[06][rpc][ipc]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        RpcHarness::RpcResult result;
        std::optional<TaskId> task;
        size_t streams = 0;
    };

    auto build_harness_and_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_asr_open_rpc = [](Fx& fx) {
        fx.result = fx.h->request(asr_body(kAsrSrc, fx.h->box.pipe()));
        fx.task = fx.h->task_of(fx.result);
        fx.streams = ai::stream_count(*fx.h->ai);
    };
    auto expect_task_and_stream_registered = [](const Fx& fx) {
        REQUIRE(fx.h->is_connected);
        REQUIRE(fx.result.has_response);
        REQUIRE(fx.task.has_value());
        REQUIRE(*fx.task != 0u);
        REQUIRE(fx.streams == 1u);
    };

    auto fx = build_harness_and_request();
    run_asr_open_rpc(*fx);
    expect_task_and_stream_registered(*fx);
}

TEST_CASE("06+02：重复 src 的 asr_open RPC 被拒且原流保留", "[06][rpc][ipc]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        std::optional<TaskId> first;
        RpcHarness::RpcResult second_result;
        bool is_second_ok = true;
        size_t streams = 0;
    };

    auto build_two_requests = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_duplicate_asr_open = [](Fx& fx) {
        fx.first = fx.h->open_asr(kAsrSrc);
        fx.second_result = fx.h->request(asr_body(kAsrSrc, fx.h->box.pipe()));
        if (fx.second_result.has_response)
            fx.is_second_ok = json::parse(fx.second_result.response_body).value("ok", true);
        fx.streams = ai::stream_count(*fx.h->ai);
    };
    auto expect_second_rejected_and_first_kept = [](const Fx& fx) {
        REQUIRE(fx.first.has_value());
        REQUIRE(fx.second_result.has_response);
        REQUIRE_FALSE(fx.is_second_ok);
        REQUIRE(fx.streams == 1u);
    };

    auto fx = build_two_requests();
    run_duplicate_asr_open(*fx);
    expect_second_rejected_and_first_kept(*fx);
}

TEST_CASE("06+02：缺字段的 asr_open RPC 被拒且不登记流", "[06][rpc][ipc]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        RpcHarness::RpcResult result;
        bool is_ok = true;
        size_t streams = 1;
    };

    auto build_missing_fmt_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_malformed_asr_open = [](Fx& fx) {
        json body;
        body["op"] = "asr_open";
        body["src"] = kAsrSrc;
        body["events"] = fx.h->box.pipe();
        fx.result = fx.h->request(body.dump());
        if (fx.result.has_response) fx.is_ok = json::parse(fx.result.response_body).value("ok", true);
        fx.streams = ai::stream_count(*fx.h->ai);
    };
    auto expect_rejected_without_stream = [](const Fx& fx) {
        REQUIRE(fx.result.has_response);
        REQUIRE_FALSE(fx.is_ok);
        REQUIRE(fx.streams == 0u);
    };

    auto fx = build_missing_fmt_request();
    run_malformed_asr_open(*fx);
    expect_rejected_without_stream(*fx);
}

TEST_CASE("06+02：llm RPC 组出 messages/options 报文并建单", "[06][rpc][ipc]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        RpcHarness::RpcResult result;
        std::optional<TaskId> task;
        size_t sent = 0;
        std::string body;
    };

    auto build_llm_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_llm_rpc = [](Fx& fx) {
        fx.result = fx.h->request(llm_body(fx.h->box.pipe()));
        fx.task = fx.h->task_of(fx.result);
        fx.sent = fx.h->llm.sent_count();
        if (fx.sent > 0) fx.body = fx.h->llm.sent_at(0);
    };
    auto expect_llm_request_assembled = [](const Fx& fx) {
        REQUIRE(fx.task.has_value());
        REQUIRE(*fx.task != 0u);
        REQUIRE(fx.sent == 1u);
        const json body = json::parse(fx.body);
        REQUIRE(body["stream"] == true);
        REQUIRE(body["messages"]["content"] == "你好");
        REQUIRE(body["options"]["temperature"] == 0.2);
    };

    auto fx = build_llm_request();
    run_llm_rpc(*fx);
    expect_llm_request_assembled(*fx);
}

TEST_CASE("06+02：tts RPC 以 notify 回 Begin 且与响应任务一致", "[06][rpc][ipc]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        RpcHarness::RpcResult result;
        std::optional<TaskId> task;
        std::vector<Event> begins;
    };

    auto build_tts_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_tts_rpc = [](Fx& fx) {
        fx.result = fx.h->request(tts_body(fx.h->box.pipe()));
        fx.task = fx.h->task_of(fx.result);
        fx.h->wait_notification(kTypeTtsBegin);
        fx.begins = fx.h->notifications_of(kTypeTtsBegin);
    };
    auto expect_begin_notified = [](const Fx& fx) {
        REQUIRE(fx.task.has_value());
        REQUIRE(fx.begins.size() == 1u);
        const Event& begin = fx.begins[0];
        REQUIRE(begin.pipe == fx.h->box.pipe());
        REQUIRE(std::any_cast<TaskId>(begin.payload) == *fx.task);
    };

    auto fx = build_tts_request();
    run_tts_rpc(*fx);
    expect_begin_notified(*fx);
}

TEST_CASE("06+02：tts RPC 的 PCM 块按 route 上环", "[06][rpc][ipc]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        RpcHarness::RpcResult result;
        std::optional<TaskId> task;
        std::vector<RpcHarness::PcmBlock> blocks;
    };

    auto build_tts_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_tts_and_collect_blocks = [](Fx& fx) {
        fx.result = fx.h->request(tts_body(fx.h->box.pipe()));
        fx.task = fx.h->task_of(fx.result);
        fx.h->wait_notification(kTypeTtsDone);
        fx.h->wait_data_blocks(2);
        fx.blocks = fx.h->take_pcm_blocks();
    };
    auto expect_blocks_routed = [](const Fx& fx) {
        REQUIRE(fx.task.has_value());
        REQUIRE(fx.blocks.size() == 2u);
        REQUIRE(fx.blocks[0].header.peer == kRoute);
        REQUIRE(fx.blocks[1].header.peer == kRoute);
        REQUIRE(fx.blocks[0].header.meta.sequence == 0u);
        REQUIRE(fx.blocks[1].header.meta.sequence == 1u);
        REQUIRE(fx.blocks[0].header.meta.is_final == 0u);
        REQUIRE(fx.blocks[1].header.meta.is_final == 1u);
    };

    auto fx = build_tts_request();
    run_tts_and_collect_blocks(*fx);
    expect_blocks_routed(*fx);
}

TEST_CASE("06+02：tts RPC 完成后 Done 以 notify 回程", "[06][rpc][ipc]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        RpcHarness::RpcResult result;
        std::optional<TaskId> task;
        std::vector<Event> dones;
    };

    auto build_tts_request = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_tts_and_collect_done = [](Fx& fx) {
        fx.result = fx.h->request(tts_body(fx.h->box.pipe()));
        fx.task = fx.h->task_of(fx.result);
        fx.h->wait_notification(kTypeTtsDone);
        fx.dones = fx.h->notifications_of(kTypeTtsDone);
    };
    auto expect_done_notified = [](const Fx& fx) {
        REQUIRE(fx.task.has_value());
        REQUIRE(fx.dones.size() == 1u);
        REQUIRE(fx.dones[0].pipe == fx.h->box.pipe());
        REQUIRE(std::any_cast<TaskId>(fx.dones[0].payload) == *fx.task);
    };

    auto fx = build_tts_request();
    run_tts_and_collect_done(*fx);
    expect_done_notified(*fx);
}

TEST_CASE("06+02：cancel RPC 回 501 并摘除任务与流", "[06][rpc][ipc]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        std::optional<TaskId> task;
        RpcHarness::RpcResult result;
        bool is_ok = false;
        size_t tasks = 1;
        size_t streams = 1;
        std::vector<Event> cancels;
    };

    auto build_open_then_cancel = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_cancel_rpc = [](Fx& fx) {
        fx.task = fx.h->open_asr(kAsrSrc);
        if (!fx.task) return;
        fx.result = fx.h->request(cancel_body(*fx.task));
        if (fx.result.has_response) fx.is_ok = json::parse(fx.result.response_body).value("ok", false);
        fx.h->wait_notification(kTypeAiCancelDone);
        fx.cancels = fx.h->notifications_of(kTypeAiCancelDone);
        fx.tasks = ai::task_count(*fx.h->ai);
        fx.streams = ai::stream_count(*fx.h->ai);
    };
    auto expect_cancel_receipt_and_cleanup = [](const Fx& fx) {
        REQUIRE(fx.task.has_value());
        REQUIRE(fx.result.has_response);
        REQUIRE(fx.is_ok);
        REQUIRE(fx.tasks == 0u);
        REQUIRE(fx.streams == 0u);
        REQUIRE(fx.cancels.size() == 1u);
        REQUIRE(std::any_cast<TaskId>(fx.cancels[0].payload) == *fx.task);
    };

    auto fx = build_open_then_cancel();
    run_cancel_rpc(*fx);
    expect_cancel_receipt_and_cleanup(*fx);
}

TEST_CASE("06+02：cancel 不存在的任务回 ok=false 且无 501", "[06][rpc][ipc]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        RpcHarness::RpcResult result;
        bool is_ok = true;
        size_t cancels = 1;
    };

    auto build_unknown_cancel = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_cancel_unknown = [](Fx& fx) {
        fx.result = fx.h->request(cancel_body(999));
        if (fx.result.has_response) fx.is_ok = json::parse(fx.result.response_body).value("ok", true);
        fx.cancels = fx.h->notifications_of(kTypeAiCancelDone).size();
    };
    auto expect_rejected_without_receipt = [](const Fx& fx) {
        REQUIRE(fx.result.has_response);
        REQUIRE_FALSE(fx.is_ok);
        REQUIRE(fx.cancels == 0u);
    };

    auto fx = build_unknown_cancel();
    run_cancel_unknown(*fx);
    expect_rejected_without_receipt(*fx);
}

TEST_CASE("06+02：未知 op 回 ok=false 且不建任务", "[06][rpc][ipc]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        RpcHarness::RpcResult result;
        bool is_ok = true;
        size_t tasks = 1;
    };

    auto build_unknown_op = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_unknown_op = [](Fx& fx) {
        fx.result = fx.h->request(R"({"op":"translate","events":1})");
        if (fx.result.has_response) fx.is_ok = json::parse(fx.result.response_body).value("ok", true);
        fx.tasks = ai::task_count(*fx.h->ai);
    };
    auto expect_rejected_without_task = [](const Fx& fx) {
        REQUIRE(fx.result.has_response);
        REQUIRE_FALSE(fx.is_ok);
        REQUIRE(fx.tasks == 0u);
    };

    auto fx = build_unknown_op();
    run_unknown_op(*fx);
    expect_rejected_without_task(*fx);
}

TEST_CASE("06+02：stop 后 RPC 回 ok=false 且不建任务", "[06][rpc][ipc]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        RpcHarness::RpcResult result;
        bool is_ok = true;
        size_t tasks = 1;
    };

    auto build_after_stop = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_rpc_after_stop = [](Fx& fx) {
        ai::stop(*fx.h->ai);
        fx.result = fx.h->request(asr_body(kAsrSrc, fx.h->box.pipe()));
        if (fx.result.has_response) fx.is_ok = json::parse(fx.result.response_body).value("ok", true);
        fx.tasks = ai::task_count(*fx.h->ai);
    };
    auto expect_rejected_after_stop = [](const Fx& fx) {
        REQUIRE(fx.result.has_response);
        REQUIRE_FALSE(fx.is_ok);
        REQUIRE(fx.tasks == 0u);
    };

    auto fx = build_after_stop();
    run_rpc_after_stop(*fx);
    expect_rejected_after_stop(*fx);
}

TEST_CASE("06+02：stop 时远程在飞 LLM 以 551 kBroken 回程", "[06][rpc][ipc]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        std::optional<TaskId> task;
        std::vector<Event> dones;
    };

    auto build_llm_then_stop = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_stop_with_llm = [](Fx& fx) {
        fx.task = fx.h->task_of(fx.h->request(llm_body(fx.h->box.pipe())));
        ai::stop(*fx.h->ai);
        fx.h->wait_notification(kTypeLlmDone);
        fx.dones = fx.h->notifications_of(kTypeLlmDone);
    };
    auto expect_broken_done = [](const Fx& fx) {
        REQUIRE(fx.task.has_value());
        REQUIRE(fx.dones.size() == 1u);
        const auto& done = std::any_cast<const LlmDone&>(fx.dones[0].payload);
        REQUIRE(done.task == *fx.task);
        REQUIRE(done.status == int32_t(AiErr::kBroken));
        REQUIRE(fx.dones[0].pipe == fx.h->box.pipe());
    };

    auto fx = build_llm_then_stop();
    run_stop_with_llm(*fx);
    expect_broken_done(*fx);
}

TEST_CASE("06+02：单块 is_final 经数据面触发边界与 AsrFinal", "[06][ipc][data]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        std::optional<TaskId> task;
        bool written = false;
        std::vector<Event> ends;
        std::vector<Event> finals;
    };

    auto build_stream_and_block = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_feed_final_block = [](Fx& fx) {
        fx.task = fx.h->open_asr(kAsrSrc);
        fx.written = fx.h->write_audio(kAsrSrc, 0, true);
        fx.h->wait_notification(kTypeAsrFinal);
        fx.ends = fx.h->notifications_of(kTypeSpeechEnd);
        fx.finals = fx.h->notifications_of(kTypeAsrFinal);
    };
    auto expect_final_event = [](const Fx& fx) {
        REQUIRE(fx.task.has_value());
        REQUIRE(fx.written);
        REQUIRE(fx.ends.size() == 1u);
        REQUIRE(fx.finals.size() == 1u);
        const auto& result = std::any_cast<const AsrResult&>(fx.finals[0].payload);
        REQUIRE(result.task == *fx.task);
        REQUIRE(result.seg_seq == 0u);
        REQUIRE(fx.finals[0].pipe == fx.h->box.pipe());
    };

    auto fx = build_stream_and_block();
    run_feed_final_block(*fx);
    expect_final_event(*fx);
}

TEST_CASE("06+02：三块按序拼成一句只产一次 AsrFinal", "[06][ipc][data]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        std::optional<TaskId> task;
        std::vector<bool> writes;
        std::vector<Event> finals;
        int asr_calls = 0;
        size_t asr_bytes = 0;
    };

    auto build_stream_and_blocks = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_feed_three_blocks = [](Fx& fx) {
        fx.task = fx.h->open_asr(kAsrSrc);
        fx.writes.push_back(fx.h->write_audio(kAsrSrc, 0, false));
        fx.writes.push_back(fx.h->write_audio(kAsrSrc, 1, false));
        fx.writes.push_back(fx.h->write_audio(kAsrSrc, 2, true));
        fx.h->wait_notification(kTypeAsrFinal);
        fx.finals = fx.h->notifications_of(kTypeAsrFinal);
        fx.asr_calls = fx.h->asr->calls.load();
        fx.asr_bytes = fx.h->asr->bytes();
    };
    auto expect_one_result_with_full_pcm = [](const Fx& fx) {
        REQUIRE(fx.task.has_value());
        for (bool written : fx.writes) REQUIRE(written);
        REQUIRE(fx.finals.size() == 1u);
        REQUIRE(fx.asr_calls == 1);
        REQUIRE(fx.asr_bytes == 3 * kBlockSamples * 2);
    };

    auto fx = build_stream_and_blocks();
    run_feed_three_blocks(*fx);
    expect_one_result_with_full_pcm(*fx);
}

TEST_CASE("06+02：无对应流的音频块被丢弃且环槽位可复用", "[06][ipc][data]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        std::optional<TaskId> task;
        bool all_written = true;
        bool valid_written = false;
        uint64_t drops = 0;
        std::vector<Event> finals;
    };

    auto build_unknown_stream_blocks = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_flood_unknown_then_valid = [](Fx& fx) {
        fx.task = fx.h->open_asr(kAsrSrc);
        const auto pcm = pcm_block(kBlockSamples, 1000);
        for (size_t i = 0; i < kBadBlockCount; ++i) {
            if (!fx.h->write_raw(voice_block(99, uint32_t(i), false, pcm))) {
                fx.all_written = false;
                break;
            }
        }
        fx.valid_written = fx.h->write_audio(kAsrSrc, 0, true);
        fx.h->wait_notification(kTypeAsrFinal);
        fx.finals = fx.h->notifications_of(kTypeAsrFinal);
        fx.drops = ai::data_drops(*fx.h->ai);
    };
    auto expect_dropped_and_reusable = [](const Fx& fx) {
        REQUIRE(fx.task.has_value());
        REQUIRE(fx.all_written);
        REQUIRE(fx.valid_written);
        REQUIRE(fx.drops >= kBadBlockCount);
        REQUIRE(fx.finals.size() == 1u);
    };

    auto fx = build_unknown_stream_blocks();
    run_flood_unknown_then_valid(*fx);
    expect_dropped_and_reusable(*fx);
}

TEST_CASE("06+02：pcm_len 与载荷不符的块被丢弃且环槽位可复用", "[06][ipc][data]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        std::optional<TaskId> task;
        bool all_written = true;
        bool valid_written = false;
        uint64_t drops = 0;
        std::vector<Event> finals;
    };

    auto build_malformed_blocks = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_flood_malformed_then_valid = [](Fx& fx) {
        fx.task = fx.h->open_asr(kAsrSrc);
        const auto pcm = pcm_block(kBlockSamples, 1000);
        for (size_t i = 0; i < kBadBlockCount; ++i) {
            const auto bad = voice_block(kAsrSrc, uint32_t(i), false, pcm,
                                         uint32_t(pcm.size() + 1));
            if (!fx.h->write_raw(bad)) {
                fx.all_written = false;
                break;
            }
        }
        fx.valid_written = fx.h->write_audio(kAsrSrc, 0, true);
        fx.h->wait_notification(kTypeAsrFinal);
        fx.finals = fx.h->notifications_of(kTypeAsrFinal);
        fx.drops = ai::data_drops(*fx.h->ai);
    };
    auto expect_malformed_dropped_and_reusable = [](const Fx& fx) {
        REQUIRE(fx.task.has_value());
        REQUIRE(fx.all_written);
        REQUIRE(fx.valid_written);
        REQUIRE(fx.drops >= kBadBlockCount);
        REQUIRE(fx.finals.size() == 1u);
    };

    auto fx = build_malformed_blocks();
    run_flood_malformed_then_valid(*fx);
    expect_malformed_dropped_and_reusable(*fx);
}

TEST_CASE("06+02：数据面 sequence 跳号报 kLost 且不产 AsrFinal", "[06][ipc][data]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        std::optional<TaskId> task;
        bool first_written = false;
        bool gap_written = false;
        std::vector<Event> errors;
        std::vector<Event> finals;
    };

    auto build_stream = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_skip_sequence = [](Fx& fx) {
        fx.task = fx.h->open_asr(kAsrSrc);
        fx.first_written = fx.h->write_audio(kAsrSrc, 0, false);
        fx.gap_written = fx.h->write_audio(kAsrSrc, 2, true);
        fx.h->wait_notification(kTypeAiError);
        fx.errors = fx.h->notifications_of(kTypeAiError);
        fx.finals = fx.h->notifications_of(kTypeAsrFinal);
    };
    auto expect_lost_error_without_result = [](const Fx& fx) {
        REQUIRE(fx.task.has_value());
        REQUIRE(fx.first_written);
        REQUIRE(fx.gap_written);
        REQUIRE(fx.errors.size() == 1u);
        const auto& error = std::any_cast<const AiErrorInfo&>(fx.errors[0].payload);
        REQUIRE(error.task == *fx.task);
        REQUIRE(error.err == int32_t(AiErr::kLost));
        REQUIRE(fx.finals.empty());
    };

    auto fx = build_stream();
    run_skip_sequence(*fx);
    expect_lost_error_without_result(*fx);
}

TEST_CASE("06+02：DataLost 作废在攒整句并报 kLost", "[06][ipc][data]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        std::optional<TaskId> task;
        bool written = false;
        std::vector<Event> errors;
        std::vector<Event> finals;
        std::optional<ai::SpeechInfo> info;
    };

    auto build_stream = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_data_lost = [](Fx& fx) {
        fx.task = fx.h->open_asr(kAsrSrc);
        fx.written = fx.h->write_audio(kAsrSrc, 0, false);
        fx.h->wait_notification(kTypeSpeechBegin);
        disp::post(*fx.h->f.d,
                   Event{kTypeIpcDataLost, 0, ai::inbox(*fx.h->ai), clock_ns(),
                         IpcLostPayload{1, 0, 1}, &kTypeIpcDataLost});
        fx.h->wait_notification(kTypeAiError);
        fx.errors = fx.h->notifications_of(kTypeAiError);
        fx.finals = fx.h->notifications_of(kTypeAsrFinal);
        fx.info = ai::speech_info(*fx.h->ai, kAsrSrc);
    };
    auto expect_buffered_segment_aborted = [](const Fx& fx) {
        REQUIRE(fx.task.has_value());
        REQUIRE(fx.written);
        REQUIRE(fx.errors.size() == 1u);
        const auto& error = std::any_cast<const AiErrorInfo&>(fx.errors[0].payload);
        REQUIRE(error.task == *fx.task);
        REQUIRE(error.err == int32_t(AiErr::kLost));
        REQUIRE(fx.finals.empty());
        REQUIRE(fx.info.has_value());
        REQUIRE(fx.info->buffered == 0u);
        REQUIRE(fx.info->in_speech == false);
        REQUIRE(fx.info->lost == 1u);
    };

    auto fx = build_stream();
    run_data_lost(*fx);
    expect_buffered_segment_aborted(*fx);
}

TEST_CASE("06+02：DataLost 后重新收完整句照常产 AsrFinal", "[06][ipc][data]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        std::optional<TaskId> task;
        std::vector<bool> writes;
        std::vector<Event> finals;
    };

    auto build_stream = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_recover_after_lost = [](Fx& fx) {
        fx.task = fx.h->open_asr(kAsrSrc);
        fx.writes.push_back(fx.h->write_audio(kAsrSrc, 0, false));
        fx.h->wait_notification(kTypeSpeechBegin);
        disp::post(*fx.h->f.d,
                   Event{kTypeIpcDataLost, 0, ai::inbox(*fx.h->ai), clock_ns(),
                         IpcLostPayload{1, 0, 1}, &kTypeIpcDataLost});
        fx.h->wait_notification(kTypeAiError);
        fx.writes.push_back(fx.h->write_audio(kAsrSrc, 1, false));
        fx.writes.push_back(fx.h->write_audio(kAsrSrc, 2, true));
        fx.h->wait_notification(kTypeAsrFinal);
        fx.finals = fx.h->notifications_of(kTypeAsrFinal);
    };
    auto expect_recovered_result = [](const Fx& fx) {
        REQUIRE(fx.task.has_value());
        for (bool written : fx.writes) REQUIRE(written);
        REQUIRE(fx.finals.size() == 1u);
        const auto& result = std::any_cast<const AsrResult&>(fx.finals[0].payload);
        REQUIRE(result.task == *fx.task);
        REQUIRE(result.seg_seq == 0u);
    };

    auto fx = build_stream();
    run_recover_after_lost(*fx);
    expect_recovered_result(*fx);
}

TEST_CASE("06+02：4 流 × 1000 块并发经数据面全部整句对账（seed=20261130）",
          "[06][ipc][data][stress]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        std::vector<std::optional<TaskId>> tasks;
        std::latch start{1};
        std::vector<std::thread> producers;
        std::atomic<bool> all_written{true};
        std::vector<Event> finals;
        int asr_calls = 0;
        size_t asr_bytes = 0;
    };

    auto build_streams = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        for (size_t i = 0; i < kStressStreams; ++i)
            fx->tasks.push_back(fx->h->open_asr(uint32_t(100 + i)));
        return fx;
    };
    auto run_concurrent_streams = [](Fx& fx) {
        for (size_t i = 0; i < kStressStreams; ++i) {
            fx.producers.emplace_back([&fx, i] {
                fx.start.wait();
                std::mt19937 rng(uint32_t(kStressSeed + i));
                std::uniform_int_distribution<int> delay_us(0, 200);
                for (size_t block = 0; block < kStressBlocksPerStream; ++block) {
                    if ((block % 16) == 0)
                        std::this_thread::sleep_for(std::chrono::microseconds(delay_us(rng)));
                    const bool final = (block + 1 == kStressBlocksPerStream);
                    const auto pcm = pcm_block(kBlockSamples, 1000);
                    if (!fx.h->write_audio(uint32_t(100 + i), uint32_t(block), final, pcm)) {
                        fx.all_written.store(false);
                        return;
                    }
                }
            });
        }
        fx.start.count_down();
        for (std::thread& producer : fx.producers) producer.join();
        fx.h->wait_notification_count(kTypeAsrFinal, kStressStreams, kStressWait);
        fx.finals = fx.h->notifications_of(kTypeAsrFinal);
        fx.asr_calls = fx.h->asr->calls.load();
        fx.asr_bytes = fx.h->asr->bytes();
    };
    auto expect_all_streams_reconciled = [](const Fx& fx) {
        REQUIRE(fx.all_written.load());
        REQUIRE(fx.finals.size() == kStressStreams);
        std::set<TaskId> expected;
        for (const auto& task : fx.tasks) {
            REQUIRE(task.has_value());
            expected.insert(*task);
        }
        std::set<TaskId> actual;
        for (const Event& ev : fx.finals) {
            const auto& result = std::any_cast<const AsrResult&>(ev.payload);
            actual.insert(result.task);
            REQUIRE(result.seg_seq == 0u);
        }
        REQUIRE(actual == expected);
        REQUIRE(fx.asr_calls == int(kStressStreams));
        REQUIRE(fx.asr_bytes == kStressStreams * kStressBlocksPerStream * kBlockSamples * 2);
        REQUIRE(fx.h->notifications_of(kTypeAiError).empty());
    };

    auto fx = build_streams();
    run_concurrent_streams(*fx);
    expect_all_streams_reconciled(*fx);
}

// 回归：02 RequestTable 曾用无锁 insert + unordered_map，并发登记时重排使 ticket 持的条目悬垂，
// 表现为响应丢失/SIGSEGV。本用例同时压 02 请求表与 06 RPC 登记。
TEST_CASE("06+02：256 个并发 asr_open RPC 全部建单且任务唯一（seed=20261130）",
          "[06][rpc][ipc][stress]") {
    struct Fx {
        std::unique_ptr<RpcHarness> h;
        std::latch start{1};
        std::vector<std::thread> clients;
        std::mutex mu;
        std::vector<std::pair<uint32_t, RequestId>> requests;
        std::vector<std::optional<TaskId>> tasks;
        size_t responses = 0;
        size_t streams = 0;
    };

    auto build_harness = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<RpcHarness>();
        return fx;
    };
    auto run_concurrent_requests = [](Fx& fx) {
        for (size_t thread = 0; thread < kRpcThreads; ++thread) {
            fx.clients.emplace_back([&fx, thread] {
                fx.start.wait();
                std::mt19937 rng(uint32_t(kStressSeed + thread));
                std::uniform_int_distribution<int> delay_us(0, 200);
                for (size_t round = 0; round < kRpcPerThread; ++round) {
                    std::this_thread::sleep_for(std::chrono::microseconds(delay_us(rng)));
                    const uint32_t src = uint32_t(thread * kRpcPerThread + round + 1);
                    const RequestId id = fx.h->request_async(
                        asr_body(src, fx.h->box.pipe()), kStressRequestTimeoutNs);
                    std::lock_guard lk(fx.mu);
                    fx.requests.emplace_back(src, id);
                }
            });
        }
        fx.start.count_down();
        for (std::thread& client : fx.clients) client.join();
        fx.h->box.wait_count(kRpcThreads * kRpcPerThread, kStressWait);
        fx.responses = fx.h->box.count(kTypeIpcResponse);
        for (const auto& [src, id] : fx.requests) {
            (void)src;
            const auto view = fx.h->response_of(id);
            fx.tasks.push_back(view ? fx.h->task_of_id(view->body) : std::nullopt);
        }
        fx.streams = ai::stream_count(*fx.h->ai);
    };
    auto expect_all_tasks_unique = [](const Fx& fx) {
        const size_t expected = kRpcThreads * kRpcPerThread;
        REQUIRE(fx.responses == expected);
        REQUIRE(fx.tasks.size() == expected);
        std::set<TaskId> ids;
        for (size_t i = 0; i < fx.tasks.size(); ++i) {
            INFO("第 " << i << " 个 asr_open 未拿到 task");
            REQUIRE(fx.tasks[i].has_value());
            REQUIRE(*fx.tasks[i] != 0u);
            ids.insert(*fx.tasks[i]);
        }
        REQUIRE(ids.size() == expected);
        REQUIRE(fx.streams == expected);
    };

    auto fx = build_harness();
    run_concurrent_requests(*fx);
    expect_all_tasks_unique(*fx);
}
