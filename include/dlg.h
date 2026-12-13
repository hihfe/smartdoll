#pragma once

// ===== dlg.h：biz-dialog 契约类型 + 门面（应用层唯一可见面） =====
// 对话域：四步流水线编排、会话上下文、增量拼句、打断与会话节奏、选路与换封。
// 转换归 06，字节/连接归 03，声卡归 05，机制归 01/02/04；本模块不碰 PCM 内容。
// 号段 1000 起（kBiz）：1000–1049 对话分支、1050–1099 仿生行为。
//
// v1 落地偏移（相对 doc/modules/biz-dialog.md，用法一致、形微调）：
//   · 不收 Net&：03 尚未落地，只走本地路（Route.kRouteLocal）；终端路预留。
//   · create 双形态：client 模式下 dlg 先建 inbox，再用 dlg::inbox 作 ai::open_client 的
//     app_events，最后 bind_ai；进程内 06 用 create(…, Ai&, …) 语法糖。
//   · 音频入站/出站经 hub 角色头（include/relay.h）：入站首字节 = 源角色，出站首字节 = 目标角色。
//   · 观察事件（1000/1001/1002）投 create 时声明的 events 管道；06 任务事件与数据面块
//     统一进 inbox（与 doc 一致）。
#include <cstdint>
#include <deque>
#include <memory>
#include <string>

#include "ai.h"
#include "disp.h"
#include "ipc.h"
#include "media.h"
#include "policy.h"
#include "tmr.h"

// ===== kBiz 号段：1000–1049 对话分支 =====
inline constexpr EventDef kTypeDlgState     {1000, kBiz, Qos::kBlock};     // 会话状态迁移（DlgStateInfo）
inline constexpr EventDef kTypeDlgTurnEnd   {1001, kBiz, Qos::kBlock};     // 一轮归档（Turn）
inline constexpr EventDef kTypeDlgSentence  {1002, kBiz, Qos::kDropCount}; // 拼句产物（Sentence）：观测用，可丢
inline constexpr EventDef kTypeDlgCue       {1003, kBiz, Qos::kBlock};     // 语义线索（DlgCue）：预留
inline constexpr EventDef kTypeDlgIdleTimer {1010, kBiz, Qos::kBlock};     // 04 模板：会话空闲超时（SessionId）
inline constexpr EventDef kTypeDlgWatchTimer{1011, kBiz, Qos::kBlock};     // 04 模板：流水线看门狗（SessionId）

using SessionId = uint64_t;   // 会话号：begin() 发号，单调不复用；0 = 无效

constexpr uint8_t kDlgIdle      = 0;   // 待机：无会话
constexpr uint8_t kDlgListening = 1;   // 倾听：ASR 流开，等整句
constexpr uint8_t kDlgThinking  = 2;   // 思考：LLM 在飞（含拼句等待）
constexpr uint8_t kDlgSpeaking  = 3;   // 说话：TTS 在合成/在播（说话期兼听 barge-in）

constexpr uint8_t kRouteTerminal = 1;  // 语音双路：走终端（03，预留）
constexpr uint8_t kRouteLocal    = 2;  // 语音双路：走本地声卡（05）

struct Route {              // 会话选路（选路归 M2）
    uint8_t     kind = kRouteLocal;
    uint32_t    terminal = 0;   // kRouteTerminal：TerminalId
    uint32_t    mic = 0;        // kRouteLocal：采集流键
    uint32_t    spk = 0;        // kRouteLocal：播放流键
    AudioFormat fmt{16000, 1, 16, 320};
};

struct DialogSpec {         // 会话业务参数：策略值出处（改值不改代码）
    std::string persona;        // 人设（拼进 system prompt）
    std::string system;         // system prompt 模板，空 = 只用人设
    uint32_t    max_history = 8;   // 多轮记忆保留轮数
    uint64_t    llm_first_ns = 20'000'000'000ull;   // LLM 首增量上限
    uint64_t    idle_ns = 60'000'000'000ull;        // 空闲回待机（1010）
    uint64_t    watch_ns = 5'000'000'000ull;        // 送 TTS 后等首块（1011）
    uint32_t    sentence_max = 60;                  // 拼句长度上限（超长强切）
    bool        barge_in = true;                    // 说话期是否接受 barge-in（回声/半双工时关）

    // 唤醒词（策略值）：wake_src = 0 关闭；开启后空闲麦克风转 06 KWS。
    uint32_t    wake_src = 0;                       // 唤醒流键（须区别于 asr_src）
    std::string wake_keywords;                      // 词表文件路径
    std::string wake_keywords_buf;                  // 内联词表（优先）
    float       wake_threshold = 0.25f;
    float       wake_score = 1.0f;
    uint32_t    wake_cooldown_ms = 1500;
    Route       wake_route;                         // 唤醒后开会话的默认路
};

enum class DlgErr : int32_t {   // 一轮业务结局（Turn.status）
    kOk          = 0,
    kInterrupted = -1,   // barge-in / 命令
    kAsrFail     = -2,   // 识别失败
    kLlmFail     = -3,   // LLM 失败/超时/断连（说兜底话后归档）
    kTtsFail     = -4,   // 合成失败
    kRouteDown   = -5,   // 语音路不可用
    kBroken      = -6,   // 资源停机时在飞轮次
};

struct Turn {               // 一轮档案（kTypeDlgTurnEnd 负载）
    SessionId   session = 0;
    uint32_t    turn_seq = 0;
    std::string heard;
    std::string reply;
    int32_t     status = 0;
    uint64_t    t_ns = 0;
};

struct Sentence {           // kTypeDlgSentence 负载：送 TTS 的文本单元
    SessionId   session = 0;
    TaskId      llm = 0;
    std::string text;
    bool        last = false;
};

struct DlgStateInfo {       // kTypeDlgState 负载
    SessionId session = 0;
    uint8_t   state = kDlgIdle;
    uint32_t  turn_seq = 0;
    uint64_t  t_ns = 0;
};

constexpr uint8_t kCueCommand = 1;   // DlgCue.kind：语音命令
constexpr uint8_t kCueKeyword = 2;   // 关键词命中
constexpr uint8_t kCueTone    = 3;   // 语气/情绪线索

struct DlgCue {             // kTypeDlgCue 负载（预留）
    SessionId   session = 0;
    uint8_t     kind = kCueKeyword;
    std::string phrase;
    uint64_t    t_ns = 0;
};

// ===== 门面：自由函数操作集，资源引用作第一参数 =====
namespace dlg {

class Dialog;               // 资源聚合体（定义在实现文件）

struct DialogDeleter {      // 删除器住实现文件（类不完整也能销毁）
    void operator()(Dialog*) const;
};
using DialogPtr = std::unique_ptr<Dialog, DialogDeleter>;

DialogPtr create(Dispatcher&, Timer&, Ipc&, const DialogSpec&, PipeId events);
DialogPtr create(Dispatcher&, Timer&, Ipc&, ai::Ai&, const DialogSpec&, PipeId events);  // 语法糖：create + bind_ai
void      bind_ai(Dialog&, ai::Ai&);       // 装配 06 门面（client 或进程内本体）
void      bind_hub(Dialog&, PeerId);   // 绑定 hub 对端（数据面上/下行写环用）
PipeId    inbox(Dialog&);              // 对话管道：client 模式作 ai::open_client 的 app_events

SessionId begin(Dialog&, const Route&);          // 开会话：asr_open + 挂空闲 + 投 kListening
bool      start_wake(Dialog&);                   // 开唤醒流：kws_open；失败 = 唤醒不可用
void      end(Dialog&, SessionId, int32_t why);  // 结束会话：cancel 在飞 + 归档 + 投 kIdle
void      stop(Dialog&);                         // 资源死：归档在飞 + cancel + 撤模板；之后门面拒绝

}  // namespace dlg
