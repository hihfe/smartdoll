#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "ai.h"

namespace ai {

inline constexpr EventDef kTypeAiAudioFeed{509, kAi, Qos::kBlock};

struct AudioFeed {
    uint32_t               src;
    VoiceMeta              meta;
    std::vector<std::byte> pcm;
};

struct AsrRunDone {
    TaskId      task;
    uint32_t    seg_seq;
    int32_t     err;
    std::string text;
    float       confidence;
};

struct TtsRunDone {
    TaskId  task;
    int32_t err;
};

struct TaskEntry {
    TaskId      id = 0;
    uint8_t     kind = 0;
    PipeId      events = kNoPipe;
    PeerId      peer = 0;
    uint32_t    tag = 0;
    TimerHandle th = 0;
};

class TaskTable {
public:
    using entry_type = TaskEntry;
    using id_type = TaskId;

    TaskId add(uint8_t kind, PipeId events, uint32_t tag, PeerId peer = 0);
    TaskId add_with_id(TaskId hint, uint8_t kind, PipeId events, uint32_t tag,
                       PeerId peer = 0);
    std::optional<TaskEntry> find(TaskId) const;
    std::optional<TaskEntry> take(TaskId);
    bool has(TaskId) const;
    void set_timer(TaskId, TimerHandle);
    std::vector<TaskEntry> take_all();
    std::vector<TaskEntry> take_kind(uint8_t kind);
    bool has_kind(uint8_t kind) const;
    size_t size() const;
    uint64_t late_drops() const;
    void note_late();

private:
    mutable std::mutex mu_;
    std::map<TaskId, TaskEntry> rows_;
    std::atomic<uint64_t> next_id_{1};
    std::atomic<uint64_t> late_{0};
};

struct SpeechState {
    TaskId      task = 0;
    AsrSpec     spec{};
    PipeId      events = kNoPipe;
    PeerId      peer = 0;
    uint32_t    next_seg = 0;
    uint64_t    expect_seq = 0;
    bool        in_speech = false;
    uint64_t    silence_ns = 0;
    uint64_t    silence_cut_ns = 300'000'000ull;
    int32_t     energy_threshold = 300;
    bool        began = false;
    std::vector<uint8_t> seg_buf;
    uint64_t    blocks = 0;
    uint64_t    segments = 0;
    uint64_t    lost = 0;
};

struct WakeState {
    TaskId   task = 0;
    KwsSpec  spec{};
    PipeId   events = kNoPipe;
    PeerId   peer = 0;
    uint64_t cooldown_until_ns = 0;
    uint64_t blocks = 0;
    uint64_t hits = 0;
};

struct LlmParseState {
    std::string acc;
    std::string done_tail;
    std::string usage;
    bool        done = false;
    uint64_t    deltas = 0;
};

constexpr AudioFormat kModelAudioFormat{16000, 1, 16, 0};
constexpr uint64_t    kVadSilenceCutNs = 300'000'000;
constexpr size_t      kSegMaxPcmBytes  = 256'000;
constexpr int32_t     kVadEnergyThreshold = 300;

std::expected<std::vector<uint8_t>, int32_t> normalize(std::span<const std::byte> pcm,
                                                      const VoiceMeta& meta,
                                                      const AudioFormat& target);
std::vector<uint8_t> enhance(std::span<const uint8_t> pcm);
std::string sanitize_tts_text(std::string_view text);

bool     seg_is_voiced(std::span<const uint8_t> pcm16, int32_t threshold);
uint32_t vad_step(SpeechState& state, std::span<const uint8_t> pcm16, bool is_final);
bool     accept_sequence(SpeechState& state, uint64_t sequence);

struct SpeechInfo {
    TaskId   task;
    uint32_t next_seg;
    uint64_t expect_seq;
    bool     in_speech;
    size_t   buffered;
    uint64_t blocks;
    uint64_t segments;
    uint64_t lost;
};

struct WakeInfo {
    TaskId   task;
    uint64_t blocks;
    uint64_t hits;
};
std::optional<SpeechInfo> speech_info(Ai&, uint32_t src);
std::optional<WakeInfo> wake_info(Ai&, uint32_t src);
size_t   stream_count(Ai&);
size_t   wake_count(Ai&);
size_t   task_count(Ai&);
bool     has_llm_task(Ai&);
std::string last_llm_body(Ai&);
bool     is_net_peer_down(std::string_view body);
uint64_t late_drops(Ai&);
uint64_t tts_write_drops(Ai&);
uint64_t notify_drops(Ai&);
uint64_t data_drops(Ai&);

std::expected<std::string, int32_t> encode_llm_request(const LlmRequest&, uint8_t dialect,
                                                       std::string_view model);
std::expected<std::vector<LlmDelta>, int32_t> decode_llm_chunk(LlmParseState&, std::string_view);
std::string decode_llm_usage(std::string_view payload);
bool feed_done_scan(std::string& tail, std::string_view text);

std::vector<std::byte> pack_tts_block(uint32_t route, VoiceMeta, std::span<const std::byte> pcm);

enum class RpcOp : uint8_t { kAsrOpen, kKwsOpen, kLlm, kTts, kCancel };

struct RpcCall {
    RpcOp       op = RpcOp::kCancel;
    AsrSpec     asr{};
    KwsSpec     kws{};
    LlmRequest  llm{};
    TtsSpec     tts{};
    std::string text;
    TaskId      task = 0;
    TaskId      hint = 0;
    PipeId      events = kNoPipe;
    uint64_t    timeout_ns = 0;
};
std::expected<RpcCall, int32_t> parse_rpc_call(std::string_view request_body);
std::string encode_rpc_ok(TaskId task);
std::string encode_rpc_fail();

std::string encode_asr_open_request(const AsrSpec&, PipeId events, TaskId hint);
std::string encode_kws_open_request(const KwsSpec&, PipeId events, TaskId hint);
std::string encode_llm_request_call(const LlmRequest&, PipeId events, uint64_t timeout_ns,
                                    TaskId hint);
std::string encode_tts_request(const TtsSpec&, std::string_view text, PipeId events,
                               TaskId hint);
std::string encode_cancel_request(TaskId);

struct RpcResult {
    bool   ok = false;
    TaskId task = 0;
};
std::expected<RpcResult, int32_t> parse_rpc_response(std::string_view body);

struct OutstandingCall {
    TaskId task = 0;
    RpcOp  op = RpcOp::kCancel;
    PipeId events = kNoPipe;
};

struct ClientState {
    Dispatcher* d = nullptr;
    Ipc*        ipc = nullptr;
    PipeId      inbox = kNoPipe;
    PipeId      app_events = kNoPipe;
    std::atomic<PeerId> hub{0};
    std::atomic<bool>   live{true};
    std::atomic<TaskId> next_task{1ull << 63};

    std::mutex mu;
    std::map<RequestId, OutstandingCall> outstanding;
    std::map<RequestId, IpcMessageView>  early;
};

void on_client_event(ClientState&, const Event&);
void client_shutdown(ClientState&);
AiPtr make_client_ai(Dispatcher&, Timer&, Ipc&, std::unique_ptr<ClientState>);
ClientState* client_of(Ai&);

TaskId client_next_task(Ai&);
bool   client_send(Ai&, RpcOp, TaskId task, PipeId events, std::string body,
                   uint64_t timeout_ns);
bool   client_cancel(Ai&, TaskId);

std::expected<std::string, int32_t> encode_event_envelope(const Event&);
std::expected<Event, int32_t> decode_event_envelope(std::string_view envelope_body);

std::expected<std::vector<std::byte>, int32_t> convert_pcm(std::span<const std::byte> pcm,
                                                           const AudioFormat& from,
                                                           const AudioFormat& to);
std::vector<std::vector<std::byte>> chunk_pcm(std::span<const std::byte> pcm,
                                              const AudioFormat& fmt);

Event make_seg_event(TaskId, uint32_t seg_seq, EventType, PipeId, uint64_t now_ns);
Event to_event(const AsrResult&, PipeId, uint64_t now_ns);
Event make_cancel_event(TaskId, PipeId, uint64_t now_ns);
Event make_llm_done_event(TaskId, int32_t status, std::string usage, PipeId, uint64_t now_ns);
Event make_ai_error_event(TaskId, int32_t err, std::string what, PipeId, uint64_t now_ns);

void feed_audio(Ai&, uint32_t src, const VoiceMeta&, std::span<const std::byte> pcm);

}
