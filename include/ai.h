#pragma once

// ===== ai.h：06 AI 域契约类型 + 门面（应用层唯一可见面） =====
// 落地偏移（相对 doc/modules/06-ai.md，用法一致、形微调）：
//   · create 增 AiDeps 注入形：03 Net 尚未落地，LLM 文本流先经 LlmTransport 注入缝；
//     ASR/TTS 引擎同样经注入缝（一期全 mock，真机 sherpa-onnx 壳后补）。03 落地后把
//     LlmTransport 换成 net 桩，契约与号段不动。
//   · Ai 以 AIPtr（删除器住实现文件）返回：类不完整也能销毁（同 DispatcherPtr/StreamIoPtr）。
//   · 引擎接口（AsrEngine/TtsEngine）上移本文件：注入缝要求 mock 可见，真机壳仍住 ai.cc。
//   · serve() 暂为空实现：02 尚无"登记 RPC 处理器"门面，待 02 补 handler 注册后接线。
// 详见 doc/modules/06-ai.md。

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "disp.h"
#include "ipc.h"
#include "media.h"
#include "policy.h"
#include "tmr.h"

// 06 号段 500–599：500–509 公共、510–549 语音前端 / ASR、550–579 LLM、580–599 TTS。
// 客户端（M2）经 02 RPC 调门面（桩函数），入站事件经 02 notify 投回声明的管道。
// 事件定义 = 策略行（policy.h，声明即注册）：满时策略随声明出生，不写分支。
inline constexpr EventDef kTypeAiError     {500, kAi, Qos::kBlock};     // 子组件错误（负载 = AiErrorInfo）
inline constexpr EventDef kTypeAiCancelDone{501, kAi, Qos::kBlock};     // 取消完成回执（负载 = TaskId）
inline constexpr EventDef kTypeAiDead      {503, kAi, Qos::kBlock};     // 引擎不可用（负载 = AiDeadInfo）

inline constexpr EventDef kTypeSpeechBegin {510, kAi, Qos::kBlock};     // 语音开始（负载 = SpeechSeg）
inline constexpr EventDef kTypeSpeechEnd   {511, kAi, Qos::kBlock};     // 整句边界（负载 = SpeechSeg）
inline constexpr EventDef kTypeAsrFinal    {512, kAi, Qos::kBlock};     // 识别最终文字（负载 = AsrResult）
inline constexpr EventDef kTypeAsrPartial  {513, kAi, Qos::kDropCount}; // 识别中间结果（负载 = AsrResult）：预留
inline constexpr EventDef kTypeAsrRunDone  {514, kAi, Qos::kBlock};     // 内部：ASR 代跑完成回流（只回 inbox）

inline constexpr EventDef kTypeLlmDelta    {550, kAi, Qos::kBlock};     // LLM 流式增量（负载 = LlmDelta）
inline constexpr EventDef kTypeLlmDone     {551, kAi, Qos::kBlock};     // LLM 回包结束（负载 = LlmDone）
inline constexpr EventDef kTypeLlmFstTimer {552, kAi, Qos::kBlock};     // 内部：首增量超时（只回 inbox）

inline constexpr EventDef kTypeTtsBegin    {580, kAi, Qos::kBlock};     // 合成开始（负载 = TaskId）
inline constexpr EventDef kTypeTtsDone     {581, kAi, Qos::kBlock};     // 合成完成（负载 = TaskId）
inline constexpr EventDef kTypeTtsRunDone  {582, kAi, Qos::kBlock};     // 内部：TTS 代跑完成回流（只回 inbox）

using TaskId = uint64_t;   // 任务号：asr_open/llm_request/synthesize 返回，cancel 用；0 = 无效

constexpr uint8_t kTaskAsr = 1;   // TaskEntry.kind
constexpr uint8_t kTaskLlm = 2;
constexpr uint8_t kTaskTts = 3;

constexpr uint8_t kSegUpstream = 1;   // AsrSpec.seg_mode：信上游 is_final（终端语音）
constexpr uint8_t kSegVad      = 2;   // AsrSpec.seg_mode：VAD 自切（本地麦克风）

// 错误码：任务级原因（LlmDone.status / AiErrorInfo.err），独立常量空间——不占 EventType 号段。
enum class AiErr : int32_t {
    kOk        = 0,
    kTimeout   = -1,   // 首增量超时 / 任务超时
    kBroken    = -2,   // LLM 连接断开（03 kTypeNetDown 波及）
    kRejected  = -3,   // 对端拒绝（错误报文 / 非成功状态）
    kBadStream = -4,   // 报文解析失败（断句 / JSON）
    kEngine    = -5,   // 推理失败 / 引擎不可用
    kCancelled = -6,   // 被 cancel
    kTooLong   = -7,   // 整句超缓冲上限，强制切句
    kLost      = -8,   // 入流丢块（sequence 跳号），整句作废
};

struct AsrSpec {            // asr_open 参数
    uint32_t    src;        // 音频来源标识 = 块头 peer：06 只当流键用
    AudioFormat fmt;        // 输入音频参数
    uint8_t     seg_mode;   // kSegUpstream / kSegVad
    std::string lang;       // 语种（选模型），空 = 默认
};

struct SpeechSeg {          // kTypeSpeechBegin / kTypeSpeechEnd 负载
    TaskId   task;
    uint32_t seg_seq;       // 整句序号（任务内从 0 递增）
    uint64_t t_ns;          // 边界时刻（CLOCK_MONOTONIC）
};

struct AsrResult {          // kTypeAsrFinal / kTypeAsrPartial 负载
    TaskId      task;
    uint32_t    seg_seq;
    std::string text;       // UTF-8 文字
    float       confidence; // 0 = 模型不提供
    uint64_t    t_ns;
};

struct LlmRequest {         // llm_request 参数：方言无关的请求语义
    std::string messages;   // 会话内容 JSON（M2 组装）
    std::string options;    // 采样参数 JSON
};

struct LlmDelta {           // kTypeLlmDelta 负载
    TaskId      task;
    std::string text;
    uint64_t    t_ns;
};

struct LlmDone {            // kTypeLlmDone 负载
    TaskId      task;
    int32_t     status;     // AiErr：0 = 正常结束；负 = 失败原因
    std::string usage;      // 用量 JSON（可空）
    uint64_t    t_ns;
};

struct TtsSpec {            // synthesize 参数
    uint32_t    route;      // 出块路由标签（块头 peer），06 不解释
    AudioFormat fmt;        // 期望输出参数；period_frames = 出块粒度
    std::string voice;      // 音色名，空 = 默认
};

struct AiErrorInfo {        // kTypeAiError 负载
    TaskId      task;       // 0 = 与任务无关（引擎级）
    int32_t     err;        // AiErr
    std::string what;       // 简述（日志用）
    uint64_t    t_ns;
};

struct AiDeadInfo {         // kTypeAiDead 负载
    int32_t     why;        // 死因
    std::string component;  // "asr" / "tts" / "llm"
    uint64_t    t_ns;
};

// ===== 引擎注入缝：真机 = sherpa-onnx / 03 文本流，测试 = mock =====

struct AsrDecoded {
    std::string text;
    float       confidence = 0.0f;
};

class AsrEngine {
public:
    virtual ~AsrEngine() = default;
    // 整句 PCM → 文字；失败返 AiErr。
    virtual std::expected<AsrDecoded, int32_t> decode(std::span<const std::byte> pcm,
                                                      const AudioFormat& fmt) = 0;
};

struct TtsBlock {
    std::vector<std::byte> pcm;
    bool                   is_final = false;
};

// 出块回调：返回 false = 调用方已取消/失败，合成应尽快停止。
using TtsBlockSink = std::function<bool(TtsBlock&&)>;

class TtsEngine {
public:
    virtual ~TtsEngine() = default;
    // 合成一个文本单元，逐块产出（period 粒度）；失败返 AiErr。
    virtual std::expected<void, int32_t> synthesize(std::string_view text, const TtsSpec& spec,
                                                    const TtsBlockSink& emit) = 0;
};

// LLM 文本流注入缝（03 未落地前的 mock 形）：
// open 登记 06 收件管道，send_text 发报文，close 关连接。
// 真机切换为 03 客户端桩后本接口退役。
class LlmTransport {
public:
    virtual ~LlmTransport() = default;
    virtual uint64_t open(PipeId events) = 0;
    virtual bool     send_text(uint64_t conn, std::string_view body) = 0;
    virtual void     close(uint64_t conn) = 0;
};

struct AiDeps {
    std::shared_ptr<AsrEngine> asr;          // 空 = ASR 分件置死（拒新单）
    std::shared_ptr<TtsEngine> tts;          // 空 = TTS 分件置死
    LlmTransport*              llm = nullptr; // 空 = LLM 分件置死
    PeerId                     data_peer = 0; // TTS PCM 出块的 02 对端（06 子进程唯一对端）
    uint8_t                    dialect = 0;   // LLM 方言（0 = OpenAI 形）
};

// ===== 门面：自由函数操作集，资源引用作第一参数 =====
namespace ai {

class Ai;                   // 资源聚合体（定义在实现文件）：应用层只见名字，用指针/引用持有

struct AiDeleter {          // 删除器住实现文件（同 DispatcherPtr）
    void operator()(Ai*) const;
};
using AiPtr = std::unique_ptr<Ai, AiDeleter>;

// ---- 06 进程内（AI 进程启动时装配） ----
AiPtr create(Dispatcher&, Timer&, Ipc&, AiDeps);   // 资源出生（RAII）+ 引擎注入
void  serve(Ai&);            // 登记 RPC 处理器（02 handler 门面待补，当前空实现）
void  stop(Ai&);             // 在飞任务 kBroken 结案 → 拆引擎；之后门面调用一律拒绝

// ---- 客户端（M2 对话进程；当前直接驱动进程内本体，02 RPC 桩后补） ----
TaskId asr_open(Ai&, const AsrSpec&, PipeId events);
TaskId llm_request(Ai&, const LlmRequest&, PipeId events, uint64_t timeout_ns);
TaskId synthesize(Ai&, const TtsSpec&, std::string_view text, PipeId events);
bool   cancel(Ai&, TaskId);

}  // namespace ai
