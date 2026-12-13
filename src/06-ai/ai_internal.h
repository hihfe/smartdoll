#pragma once

// ===== ai_internal.h：06 内脏头（纯函数 + 任务账本 + 白盒观测口） =====
// tests 白盒可见；应用层只 include ai.h（封装靠文件边界）。
//
// 落地偏移（相对 doc/modules/06-ai.md）：
//   · 任务账本用 take() 原子销账（一把锁内查 + 摘），不落 settle 切面——settle 协议的
//     find() 返回裸指针跨线程会被 cancel/stop 摘掉；并发用例要求终态唯一化在锁内完成。
//   · LLM 直连 03 事件 kTypeNetHttpHead/kTypeNetText/kTypeNetTextEnd/kTypeNetDown；
//     kTypeAiLlmText/kTypeAiLlmDown（506/507）已随 LlmTransport 退役。
//   · 509 = 进程内音频注入（feed_audio）：等价 02 数据面块，绕过环；仅测试/调试用。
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

// ===== 内部事件（只回 06 自己的 inbox） =====
inline constexpr EventDef kTypeAiAudioFeed{509, kAi, Qos::kBlock}; // 进程内音频注入（测试/调试）

struct AudioFeed {          // kTypeAiAudioFeed 负载
    uint32_t               src;
    VoiceMeta              meta;
    std::vector<std::byte> pcm;
};

struct AsrRunDone {         // kTypeAsrRunDone 负载
    TaskId      task;
    uint32_t    seg_seq;
    int32_t     err;
    std::string text;
    float       confidence;
};

struct TtsRunDone {         // kTypeTtsRunDone 负载
    TaskId  task;
    int32_t err;
};

// ===== 任务账本（TaskId → 在飞任务） =====
struct TaskEntry {
    TaskId      id = 0;
    uint8_t     kind = 0;
    PipeId      events = kNoPipe;
    PeerId      peer = 0;         // 0 = 进程内本地；非 0 = 02 对端（事件走 notify 信封）
    uint32_t    tag = 0;          // ASR = AsrSpec.src；TTS = TtsSpec.route；LLM = 0
    TimerHandle th = 0;           // 04：LLM 首增量超时（出首增量即撤）
};

class TaskTable {
public:
    using entry_type = TaskEntry;
    using id_type = TaskId;

    TaskId add(uint8_t kind, PipeId events, uint32_t tag, PeerId peer = 0);
    TaskId add_with_id(TaskId hint, uint8_t kind, PipeId events, uint32_t tag,
                       PeerId peer = 0);   // hint 冲突返回 0
    std::optional<TaskEntry> find(TaskId) const;     // 只读快照（不持锁返回指针）
    std::optional<TaskEntry> take(TaskId);           // 找到即摘除（终态唯一化）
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
    std::atomic<uint64_t> next_id_{1};   // 0 保留为无效
    std::atomic<uint64_t> late_{0};      // 迟到/落空销账计数
};

// ===== 语音前端状态（每 ASR 流一份） =====
struct SpeechState {
    TaskId      task = 0;
    AsrSpec     spec{};
    PipeId      events = kNoPipe;   // 业务事件收件管道（登记时定，切句不查账本）
    PeerId      peer = 0;           // 0 = 本地；非 0 = 02 对端（事件走 notify 信封）
    uint32_t    next_seg = 0;       // 下一个整句序号
    uint64_t    expect_seq = 0;     // sequence 对账：跳号 = 丢块
    bool        in_speech = false;  // kSegVad 状态机；kSegUpstream 首拍即置位
    uint64_t    silence_ns = 0;     // 尾静音累计（kSegVad 的整句判定）
    uint64_t    silence_cut_ns = 300'000'000ull;   // 尾静音切句阈值（env 可调）
    int32_t     energy_threshold = 300;            // 有声判定阈值（env 可调）
    bool        began = false;       // 本句是否已投 SpeechBegin
    std::vector<uint8_t> seg_buf;   // 当前整句 PCM（归一化后）
    uint64_t    blocks = 0;         // 已消费音频块数（白盒观测）
    uint64_t    segments = 0;       // 已切出的整句数（白盒观测）
    uint64_t    lost = 0;           // 丢块次数（白盒观测）
};

struct WakeState {                  // 每唤醒流一份（常驻，不随会话开关）
    TaskId   task = 0;
    KwsSpec  spec{};
    PipeId   events = kNoPipe;
    PeerId   peer = 0;
    uint64_t cooldown_until_ns = 0;
    uint64_t blocks = 0;            // 白盒观测
    uint64_t hits = 0;              // 白盒观测
};

struct LlmParseState {              // 每 LLM 任务一份：流断句缓冲
    std::string acc;
    std::string done_tail;          // [DONE] 跨段扫描的未换行尾
    std::string usage;
    bool        done = false;
    uint64_t    deltas = 0;
};

// ===== 纯函数：查询 / 变换，无副作用，可直接单测 =====
constexpr AudioFormat kModelAudioFormat{16000, 1, 16, 0};   // 模型输入规格（归一化目标）
constexpr uint64_t    kVadSilenceCutNs = 300'000'000;        // 尾静音 300ms 判整句结束
constexpr size_t      kSegMaxPcmBytes  = 256'000;            // 整句缓冲上限（8s @ 16k mono 16bit）
constexpr int32_t     kVadEnergyThreshold = 300;             // 有声判定（int16 平均振幅）

std::expected<std::vector<uint8_t>, int32_t> normalize(std::span<const std::byte> pcm,
                                                      const VoiceMeta& meta,
                                                      const AudioFormat& target);
std::vector<uint8_t> enhance(std::span<const uint8_t> pcm);   // AEC/AGC/降噪桩位：一期恒等透传
std::string sanitize_tts_text(std::string_view text);        // 丢掉 TTS 模型不支持的符号（emoji 等）

bool     seg_is_voiced(std::span<const uint8_t> pcm16, int32_t threshold);
uint32_t vad_step(SpeechState& state, std::span<const uint8_t> pcm16, bool is_final);
bool     accept_sequence(SpeechState& state, uint64_t sequence);   // true = 连续；false = 跳号（已作废在攒整句）
    // 返回：0 无变化 / 1 语音开始 / 2 整句结束 / 3 整句超上限强制切句
struct SpeechInfo {             // 白盒观测
    TaskId   task;
    uint32_t next_seg;
    uint64_t expect_seq;
    bool     in_speech;
    size_t   buffered;
    uint64_t blocks;
    uint64_t segments;
    uint64_t lost;
};

struct WakeInfo {               // 白盒观测
    TaskId   task;
    uint64_t blocks;
    uint64_t hits;
};
std::optional<SpeechInfo> speech_info(Ai&, uint32_t src);     // 未登记 = nullopt
std::optional<WakeInfo> wake_info(Ai&, uint32_t src);         // 唤醒流白盒观测
size_t   stream_count(Ai&);
size_t   wake_count(Ai&);                                     // 在册唤醒流数
size_t   task_count(Ai&);                                     // 在飞任务数（白盒观测）
bool     has_llm_task(Ai&);                                   // 在飞 LLM 任务（白盒观测/测试泵）
std::string last_llm_body(Ai&);                               // 最近一次 LLM 请求体（白盒观测）
bool     is_net_peer_down(std::string_view body);             // hub 控制消息：{"op":"peer_down","role":"net"}
uint64_t late_drops(Ai&);                                     // 迟到/落空销账累计
uint64_t tts_write_drops(Ai&);                                // TTS 数据面写失败/无对端丢弃累计
uint64_t notify_drops(Ai&);                                   // 远程事件信封编码失败丢弃累计
uint64_t data_drops(Ai&);                                     // 入站块无流/头非法丢弃累计

std::expected<std::string, int32_t> encode_llm_request(const LlmRequest&, uint8_t dialect,
                                                       std::string_view model);
std::expected<std::vector<LlmDelta>, int32_t> decode_llm_chunk(LlmParseState&, std::string_view);
std::string decode_llm_usage(std::string_view payload);       // 从一条 SSE JSON 里摘 usage 对象
bool feed_done_scan(std::string& tail, std::string_view text); // SSE [DONE] 跨段扫描

std::vector<std::byte> pack_tts_block(uint32_t route, VoiceMeta, std::span<const std::byte> pcm);

// ===== 02 RPC：请求解析 / 响应编码 / 事件 notify 信封 =====
enum class RpcOp : uint8_t { kAsrOpen, kKwsOpen, kLlm, kTts, kCancel };

struct RpcCall {
    RpcOp       op = RpcOp::kCancel;
    AsrSpec     asr{};
    KwsSpec     kws{};
    LlmRequest  llm{};
    TtsSpec     tts{};
    std::string text;
    TaskId      task = 0;
    TaskId      hint = 0;          // 客户端指定任务号；0 = 服务端发号
    PipeId      events = kNoPipe;
    uint64_t    timeout_ns = 0;
};
std::expected<RpcCall, int32_t> parse_rpc_call(std::string_view request_body);
std::string encode_rpc_ok(TaskId task);
std::string encode_rpc_fail();

// 客户端半边：请求编码（纯函数）与响应解析。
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

// 客户端装配（Ai 资源体内部持有）：RPC 管道 + hub 对端 + 在飞请求表。
// 客户端自行发任务号（请求 hint），服务端回执只用于 502 / 失败事件，不阻塞调用线程。
struct OutstandingCall {
    TaskId task = 0;
    RpcOp  op = RpcOp::kCancel;
    PipeId events = kNoPipe;   // 该调用声明的事件管道（502 / 失败回执投这里）
};

struct ClientState {
    Dispatcher* d = nullptr;
    Ipc*        ipc = nullptr;
    PipeId      inbox = kNoPipe;       // connect 的 events 管道（响应/通知/数据都到这）
    PipeId      app_events = kNoPipe;  // 业务事件与数据块转投的管道
    std::atomic<PeerId> hub{0};
    std::atomic<bool>   live{true};
    std::atomic<TaskId> next_task{1ull << 63};   // 与服务端自增号段隔离

    std::mutex mu;
    std::map<RequestId, OutstandingCall> outstanding;
    std::map<RequestId, IpcMessageView>  early;   // 响应先于登记：留待调用线程补查
};

void on_client_event(ClientState&, const Event&);
void client_shutdown(ClientState&);
AiPtr make_client_ai(Dispatcher&, Timer&, Ipc&, std::unique_ptr<ClientState>);
ClientState* client_of(Ai&);      // 非 client 模式返回 nullptr

// 客户端门面落地：取本地任务号 → 发请求（不等待）→ 返回号；失败返回 0 / false。
TaskId client_next_task(Ai&);
bool   client_send(Ai&, RpcOp, TaskId task, PipeId events, std::string body,
                   uint64_t timeout_ns);
bool   client_cancel(Ai&, TaskId);

std::expected<std::string, int32_t> encode_event_envelope(const Event&);
std::expected<Event, int32_t> decode_event_envelope(std::string_view envelope_body);

// TTS 出口：模型原生 PCM → TtsSpec.fmt，再按 period_frames 重切块。
// 引擎只产原生格式；归一化与切块责任在 06，换引擎不漂移。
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

// ===== 白盒驱动口：音频帧投进 06 inbox（等价 02 数据面块） =====
void feed_audio(Ai&, uint32_t src, const VoiceMeta&, std::span<const std::byte> pcm);

}  // namespace ai
