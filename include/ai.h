#pragma once

// ===== ai.h：06 AI 域契约类型 + 门面（应用层唯一可见面） =====
// 落地偏移（相对 doc/modules/06-ai.md，用法一致、形微调）：
//   · create 增 AiDeps 注入形：LLM 经 03 客户端桩（AiDeps.net）走 kHttpStream；
//     06 直连 200/203/206/207 事件（P3 已退役 LlmTransport 三件套）。ASR/TTS 引擎同样经注入缝
//     （一期全 mock，真机 sherpa-onnx 壳后补）。
//   · AiDeps.net == nullptr 且 llm_endpoint.addr 非空 = 测试事件注入模式（不发送，测试直接往
//     AI inbox 投 kTypeNet*）；llm_endpoint.addr 空 = LLM 不可用（拒新单）。
//   · Ai 以 AIPtr（删除器住实现文件）返回：类不完整也能销毁（同 DispatcherPtr/StreamIoPtr）。
//   · 引擎接口（AsrEngine/TtsEngine）上移本文件：注入缝要求 mock 可见，真机壳仍住 ai.cc。
//   · serve(Ai&, PeerId) 启用 02 RPC：请求体 JSON 分派；远程任务事件经 ipc::notify
//     信封回程（信封格式见 doc/modules/06-ai.md）。inbox() 供 06 启动时作 connect
//     的 events 管道；serve 的 peer 是主进程对端（TTS 出块目标）。
// 详见 doc/modules/06-ai.md。

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "disp.h"
#include "ipc.h"
#include "media.h"
#include "net.h"
#include "policy.h"
#include "tmr.h"

// 06 号段 500–599：500–509 公共、510–549 语音前端 / ASR、550–579 LLM、580–599 TTS。
// 客户端（M2）经 02 RPC 调门面（桩函数），入站事件经 02 notify 投回声明的管道。
// 事件定义 = 策略行（policy.h，声明即注册）：满时策略随声明出生，不写分支。
inline constexpr EventDef kTypeAiError     {500, kAi, Qos::kBlock};     // 子组件错误（负载 = AiErrorInfo）
inline constexpr EventDef kTypeAiCancelDone{501, kAi, Qos::kBlock};     // 取消完成回执（负载 = TaskId）
inline constexpr EventDef kTypeAiOpenAck   {502, kAi, Qos::kBlock};     // 客户端桩：建流完成（asr_open / kws_open，负载 = TaskId）
inline constexpr EventDef kTypeAiDead      {503, kAi, Qos::kBlock};     // 引擎不可用（负载 = AiDeadInfo）

inline constexpr EventDef kTypeSpeechBegin {510, kAi, Qos::kBlock};     // 语音开始（负载 = SpeechSeg）
inline constexpr EventDef kTypeSpeechEnd   {511, kAi, Qos::kBlock};     // 整句边界（负载 = SpeechSeg）
inline constexpr EventDef kTypeAsrFinal    {512, kAi, Qos::kBlock};     // 识别最终文字（负载 = AsrResult）
inline constexpr EventDef kTypeAsrPartial  {513, kAi, Qos::kDropCount}; // 识别中间结果（负载 = AsrResult）：预留
inline constexpr EventDef kTypeAsrRunDone  {514, kAi, Qos::kBlock};     // 内部：ASR 代跑完成回流（只回 inbox）
inline constexpr EventDef kTypeWakeHit     {515, kAi, Qos::kBlock};     // 唤醒词命中（负载 = WakeHit）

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
constexpr uint8_t kTaskKws = 4;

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

struct KwsSpec {            // kws_open 参数：常驻唤醒流
    uint32_t    src;        // 唤醒流键：必须与 AsrSpec.src 区分（06 按 src 分流）
    AudioFormat fmt;        // 输入音频参数（06 归一化到模型规格）
    std::string keywords;   // 词表文件路径；空 = 用 keywords_buf
    std::string keywords_buf;   // 内联词表（sherpa 格式）；keywords 非空时忽略
    float       threshold = 0.25f;   // sherpa keywords_threshold
    float       score = 1.0f;        // sherpa keywords_score（boosting）
    uint32_t    cooldown_ms = 1500;  // 命中后的静默冷却
};

struct WakeHit {            // kTypeWakeHit 负载
    std::string keyword;    // 命中的唤醒词（sherpa 回显）
    float       score = 0.0f;
    uint64_t    t_ns = 0;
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
    AudioFormat fmt;        // 期望输出参数；06 负责反向归一化并按 period_frames 重切块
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

struct KwsHit {
    std::string keyword;
    float       score = 0.0f;
};

class KwsEngine {
public:
    virtual ~KwsEngine() = default;
    // 喂一拍 16k/mono/16bit PCM：命中返回关键词，未命中返回 nullopt，失败返 AiErr。
    virtual std::expected<std::optional<KwsHit>, int32_t> accept(std::span<const std::byte> pcm,
                                                                 const AudioFormat& fmt) = 0;
    virtual void reset() = 0;   // 命中后清解码状态，避免同一句重复触发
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
    // 模型原生输出规格：06 据此把 PCM 反向归一化到 TtsSpec.fmt（period 字段不参与转换）。
    virtual AudioFormat format() const = 0;
    // 合成一个文本单元，逐块产出（模型原生粒度即可）；失败返 AiErr。
    // 06 在出口统一做格式归一化与 period_frames 重切块，引擎不必关心终端 fmt。
    virtual std::expected<void, int32_t> synthesize(std::string_view text, const TtsSpec& spec,
                                                    const TtsBlockSink& emit) = 0;
};

// ===== LLM 端点（06 请求语义 + 03 装配面；model 是方言字段，归 06 的 encode_llm_request 注入） =====
struct LlmEndpoint {
    std::string addr;        // "host:port"（03 connect 用，无 scheme）
    std::string path;        // "/v1/chat/completions"
    std::string api_key;     // Bearer key；空 = 不发 Authorization（反代已注入时用）
    std::string model;       // 请求体 model 字段
    uint32_t    timeout_ms = 20000;   // 03 读空闲超时兜底；首增量业务超时仍归 llm_request 的 timeout_ns
};

struct AiDeps {
    std::shared_ptr<AsrEngine> asr;          // 空 = ASR 分件置死（拒新单）
    std::shared_ptr<TtsEngine> tts;          // 空 = TTS 分件置死
    std::shared_ptr<KwsEngine> kws;          // 空 = 唤醒关闭（kws_open 拒单）
    PeerId                     data_peer = 0; // TTS PCM 出块的 02 对端（06 子进程唯一对端）
    uint8_t                    dialect = 0;   // LLM 方言（0 = OpenAI 形）
    Net*                       net = nullptr; // 03 客户端桩：空 = 测试事件注入模式（addr 非空时）
    LlmEndpoint                llm_endpoint;  // LLM 端点；addr 空 = LLM 不可用
};

// ===== sherpa-onnx 真机引擎装配参数（装配处使用；未编译进 sherpa 时工厂返回 kEngine） =====
struct SherpaAsrConfig {
    std::string model_type;   // transducer / paraformer / sense_voice / whisper / nemo_ctc
    std::string model;        // 单模型族（paraformer / sense_voice / nemo_ctc）
    std::string encoder;      // transducer / whisper
    std::string decoder;      // transducer / whisper
    std::string joiner;       // transducer
    std::string tokens;       // 词表
    std::string language;     // whisper / sense_voice，空 = 默认
    std::string provider = "cpu";
    int32_t     num_threads = 1;
    bool        debug = false;
};

struct SherpaTtsConfig {
    std::string model_type = "vits";  // vits / matcha
    std::string model;        // VITS onnx
    std::string acoustic_model; // Matcha acoustic onnx
    std::string vocoder;      // Matcha vocoder onnx
    std::string tokens;       // 词表
    std::string data_dir;     // espeak-ng-data
    std::string lexicon;      // 可选词典
    std::string dict_dir;     // 可选 jieba 词典
    std::string provider = "cpu";
    int32_t     speaker_id = 0;
    float       speed = 1.0f;
    float       noise_scale = 0.667f;
    float       length_scale = 1.0f;
    int32_t     num_threads = 1;
    bool        debug = false;
};

struct SherpaKwsConfig {
    std::string encoder;      // transducer encoder onnx
    std::string decoder;      // transducer decoder onnx
    std::string joiner;       // transducer joiner onnx
    std::string tokens;       // 词表
    std::string model_type = "zipformer2";
    std::string keywords_file;   // 词表文件
    std::string keywords_buf;    // 内联词表（非空优先于 keywords_file）
    float       keywords_score = 1.0f;
    float       keywords_threshold = 0.25f;
    int32_t     max_active_paths = 4;
    int32_t     num_trailing_blanks = 1;
    std::string provider = "cpu";
    int32_t     num_threads = 1;
    bool        debug = false;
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
PipeId inbox(Ai&);           // 06 收件管道：06 启动时作 ipc::connect 的 events 参数
void  serve(Ai&, PeerId);    // 启用 02 RPC（请求分派 + 事件 notify 回程）；peer = 主进程对端
void  stop(Ai&);             // 在飞任务 kBroken 结案 → 拒新单；引擎随资源体析构（等代跑归零）释放

// ---- 客户端半边（M2 对话进程；异步桩，内部经 02 请求/响应） ----
// 装配顺序：open_client(…, app_events) → ipc::connect(path, ai::inbox(ai)) → bind_hub(ai, peer)。
// app_events 收 06 任务事件（510/511/512/515/550/551/580/581/500/501/502/503）与数据面块；
// inbox(ai) 是客户端内部 RPC 管道（响应异步销账，不占业务线程）。
// 客户端自行发任务号（请求带 hint），门面立即返回；asr_open 的建流完成以 502 回执为准。
AiPtr open_client(Dispatcher&, Timer&, Ipc&, PipeId app_events);
void  bind_hub(Ai&, PeerId hub);   // connect 之后绑定 hub 对端；绑定前调用一律返回 0
bool  is_client(Ai&);              // true = 客户端桩（asr_open 以 502 回执表示建流完成）

// ---- 引擎装配：真机 = sherpa-onnx（未编译或装载失败返回 kEngine） ----
std::expected<std::shared_ptr<AsrEngine>, int32_t> make_sherpa_asr(const SherpaAsrConfig&);
std::expected<std::shared_ptr<TtsEngine>, int32_t> make_sherpa_tts(const SherpaTtsConfig&);
std::expected<std::shared_ptr<KwsEngine>, int32_t> make_sherpa_kws(const SherpaKwsConfig&);

// ---- 客户端（M2 对话进程）：同一签名，client 模式下编成 02 请求并限时等待响应 ----
TaskId asr_open(Ai&, const AsrSpec&, PipeId events);
TaskId kws_open(Ai&, const KwsSpec&, PipeId events);
TaskId llm_request(Ai&, const LlmRequest&, PipeId events, uint64_t timeout_ns);
TaskId synthesize(Ai&, const TtsSpec&, std::string_view text, PipeId events);
bool   cancel(Ai&, TaskId);

}  // namespace ai
