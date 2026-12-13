#pragma once

// ===== net.h：03 网络域契约类型 + 门面（应用层唯一可见面） =====
// 落地偏移（相对 doc/modules/03-network.md，用法一致、形微调）：
//   · HTTP/1.1 客户端半边随本头一并立约（kHttpStream + send_http + 206/207 + NetErr，
//     见 doc/plans/plan-llm-http-boundary.md）：连接与传输帧归 03，报文语义（SSE/JSON）归 06；
//     TLS 归本地反代，本层只说明文、不引 OpenSSL。
//   · VoiceMeta 引自 media.h（共享语音契约唯一定义处），本模块只搬运不解释，不重复定义。
//   · 纯函数与 HTTP 连接状态机住 src/03-net/（P1 纯函数 + P2 状态机/RPC），
//     本头只出契约与门面声明；`inbox` 供 03 进程作 ipc::connect 的 events 参数。
// 详见 doc/modules/03-network.md。

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "disp.h"    // PipeId
#include "ipc.h"     // Ipc
#include "media.h"   // VoiceMeta
#include "policy.h"  // EventDef
#include "tmr.h"     // Timer

// 03 号段 200–299。客户端经 02 RPC 调门面（桩函数），入站事件经 02 投回声明的管道。
// 事件定义 = 策略行（policy.h，声明即注册）。
inline constexpr EventDef kTypeNetText       {200, kNet, Qos::kBlock};  // 文本流入站块（负载 = NetText）：出站连接按到达切段
inline constexpr EventDef kTypeNetMessage    {201, kNet, Qos::kBlock};  // 终端消息入站（负载 = NetMessage）：event/command，线格式已解好
inline constexpr EventDef kTypeNetUp         {202, kNet, Qos::kBlock};  // 连接建立（负载 = NetConnInfo）：终端 accept / 出站 connect 成功
inline constexpr EventDef kTypeNetDown       {203, kNet, Qos::kBlock};  // 连接断开（负载 = NetConnInfo，why = NetErr）：对端断 / 错误 / close，所有断连照发
inline constexpr EventDef kTypeNetReconnect  {204, kNet, Qos::kBlock};  // 内部：出站重连退避到期，只回 03 自己的 inbox——业务看不到它
inline constexpr EventDef kTypeNetConnectDone{205, kNet, Qos::kBlock};  // 内部：代跑 connect 完成回流，只回 03 自己的 inbox——业务看不到它
inline constexpr EventDef kTypeNetHttpHead   {206, kNet, Qos::kBlock};  // HTTP 响应头（负载 = HttpHead）：03 只报事实，不判 4xx/5xx 是错误
inline constexpr EventDef kTypeNetTextEnd    {207, kNet, Qos::kBlock};  // 文本流结束（负载 = NetTextEnd）：按帧完整 / 截断

using ConnId     = uint64_t;   // 连接编号：accept/connect 分配，重连复用（同 02 的 PeerId 语义），0 = 无效；
                               // 兼任 SourceId（03 域约定，域看 source）
using TerminalId = uint32_t;   // 终端编号 = 消息的 source/target 标识；每终端一条活连接，0 = 无效

constexpr uint8_t kTextStream = 1;   // 连接形：文本流，不拼报文（LLM 等）
constexpr uint8_t kFramed     = 2;   // 连接形：线格式，分帧收发（终端）
constexpr uint8_t kHttpStream = 3;   // 连接形：HTTP/1.1 客户端（明文，一期）

struct NetText {              // kTypeNetText 负载
    ConnId      conn;
    std::string chunk;        // 原始文本字节段：可能切在 UTF-8 中间；02 RPC 用 base64 承载，
                              // 06 按行/SSE 自己拼完整后再解析
};

// ===== 终端消息契约（voice 不入消息事件，走数据面） =====
struct MessageHeader {
    std::string source;       // 来源标识（终端 ID）
    std::string msg_type;     // "event" / "command"
    int64_t     timestamp;    // 毫秒时间戳
};
struct EventPayload   { std::string event_name; std::string payload_json; };
struct CommandPayload { std::string command;    std::string params_json; };
using MessageBody = std::variant<EventPayload, CommandPayload>;

struct NetMessage {           // kTypeNetMessage 负载：线格式已解好，业务只见语义
    TerminalId    from;
    MessageHeader header;
    MessageBody   body;
};

struct OutgoingMessage {      // 出站消息（send_message 参数）
    TerminalId    target;     // 线格式顶层 "target"，网络层据此投递
    MessageHeader header;
    MessageBody   body;
};

struct NetConnInfo {          // kTypeNetUp / kTypeNetDown 负载
    ConnId     conn;
    TerminalId terminal;      // 终端连接有效；出站连接 = 0
    int32_t    why;           // kTypeNetDown = NetErr（03 传输事实）；kTypeNetUp = 0
};

struct NetVoiceBlock {        // 02 数据面块格式（终端语音，双向共用）：块 = 定长 POD 头 + 裸 PCM
    TerminalId peer;          // 哪个终端
    VoiceMeta  meta;          // 采样参数 + 序号 + 整句标志
    uint32_t   pcm_len;
    // uint8_t pcm[pcm_len];  // 紧随其后：DataBlockView.data 指向块首，零拷贝消费，用完 ipc::release
};

// ===== HTTP 客户端契约（一期明文；连接与传输帧归 03，报文语义归 06） =====
struct HttpHeader     { std::string name; std::string value; };

struct HttpRequestSpec {
    std::string             method;   // "POST"
    std::string             path;     // "/v1/chat/completions"
    std::vector<HttpHeader> headers;  // Content-Type / Accept / Authorization（06 填）
    std::string             body;     // 06 组装好的 JSON
};

struct HttpHead {                     // kTypeNetHttpHead 负载
    ConnId                  conn;
    int32_t                 status;   // 200 / 401 / 500 …：03 只报事实，判定归 06
    std::vector<HttpHeader> headers;  // content-type / retry-after / x-request-id …
};

struct NetTextEnd {                   // kTypeNetTextEnd 负载
    ConnId  conn;
    int32_t why;            // 0 = 按帧完整结束（NetErr::kOk）；非 0 = NetErr（截断/读错）
    uint64_t bytes;         // 体字节数，观测用
};

// ===== 传输错误码（203/207 的 why；03 的事实码，不依赖 AiErr）=====
enum class NetErr : int32_t {
    kOk        = 0,
    kBroken    = -1,
    kTimeout   = -2,   // 读空闲超时（03 不设总时长；业务超时归 06）
    kBadStream = -3,
    kTooLarge  = -4,   // 头/chunk/体超限
    kClosed    = -5,
};

class Net;                    // 资源聚合体（定义在实现文件）：应用层只见名字，用指针/引用持有

struct NetDeleter {           // 删除器住实现文件（同 DispatcherPtr/IpcPtr：类不完整也能销毁）
    void operator()(Net*) const;
};
using NetPtr = std::unique_ptr<Net, NetDeleter>;

// ===== 门面：自由函数操作集，资源引用作第一参数 =====
// 同一契约两个半边：03 进程内 = create 本体；客户端进程 = open_client 桩（02 对端 + 事件分派）。
namespace net {

// ---- 03 进程内（网络进程启动时装配） ----
NetPtr create(Dispatcher&, Timer&, Ipc&);                  // 资源出生（RAII）
PipeId inbox(Net&);                                       // 03 收件管道：启动时作 ipc::connect 的 events 参数
void listen(Net&, uint16_t port, PipeId events);          // 终端侧：accept 分配 ConnId、首挂读申请单
void serve(Net&);                                         // 登记 RPC 处理器：客户端门面的对端半边
void stop(Net&);                                          // 资源死：未决请求 kBroken 回填 → 关连接，之后门面调用一律拒绝（`live`）
void set_mock(Net&, std::string reply);                   // 03 --mock：不建 TCP，send_http 回脚本 SSE（调试/e2e）

// ---- 客户端桩（06 等进程内装配；门面经 02 到 03，事件经 notify 回程） ----
NetPtr open_client(Dispatcher&, Timer&, Ipc&);                 // 资源出生：客户端半边（无监听）
void   set_client_events(Net&, PipeId events);                 // 业务事件管道（06 传 ai::inbox）
void   bind_hub(Net&, PeerId hub);                             // 02 对端（hub；03 在其后按 op 路由）
bool   is_client(Net&);
void   on_client_event(Net&, const Event&);                    // 06 把 kTypeIpcNotify/kTypeIpcBroken 转给桩
void   fail_all(Net&, int32_t why);                           // hub 报 net 进程死亡：所有连接以 why 结案

// ---- 客户端（任意进程，桩函数内部经 02 到 03；事件经 02 投回声明的管道） ----
ConnId connect(Net&, const std::string& addr, uint8_t shape, PipeId events, uint64_t timeout_ns);
bool   send_text(Net&, ConnId, std::string_view);                            // 文本流出站：追加写，不拼报文
bool   send_http(Net&, ConnId, const HttpRequestSpec&);                       // HTTP 出站：本地入队即返；Up 前允许挂一个 pending
bool   close_conn(Net&, ConnId);                                             // 主动关闭并停止自动重连
bool   send_message(Net&, const OutgoingMessage&);                           // 终端消息出站：装帧按 target 投递
bool   send_voice(Net&, TerminalId, VoiceMeta, std::span<const std::byte>);  // 语音出站：NetVoiceBlock 上 02 数据面
}
