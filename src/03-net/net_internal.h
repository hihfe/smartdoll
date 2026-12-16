#pragma once

// ===== net_internal.h：03 网络域内脏头（白盒，tests 可见） =====
// 纯函数 + 连接状态机 + 02 RPC 编排的声明；应用层只 include net.h。
// 归属：连接与 HTTP 传输帧（DNS/socket/connect/读写/状态行/头/chunked/体边界/
// keep-alive/读空闲超时）归 03；请求体 JSON、SSE、[DONE] 归 06。
// 连接状态机与 02 RPC 的落地见 doc/plans/plan-llm-http-boundary.md P2。

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "disp.h"
#include "http_internal.h"
#include "ipc.h"
#include "net.h"
#include "tmr.h"

namespace net {

constexpr size_t   kReadChunk          = 4096;              // 每次 socket 读粒度
constexpr uint64_t kMaxHttpBodyBytes   = 64ull << 20;       // 体上限（防坏流巨量）
constexpr uint64_t kDefaultReadIdleNs  = 30'000'000'000ull; // 读空闲超时缺省 30s
constexpr uint64_t kDefaultConnectNs   = 5'000'000'000ull;  // connect 超时缺省 5s

// ===== 内部事件负载（只回 03 自己的 inbox，业务看不到） =====

struct NetConnectDonePayload {   // kTypeNetConnectDone 负载：代跑 connect 回流
    ConnId conn = 0;
    int    fd = -1;              // 成功 = 非阻塞 fd；失败 = -1
    int32_t err = 0;             // NetErr
};

enum class NetTimerKind : uint8_t { kReconnect = 0, kReadIdle = 1 };

struct NetReconnectPayload {     // kTypeNetReconnect 负载：退避到期 / 读空闲超时
    ConnId       conn = 0;
    NetTimerKind kind = NetTimerKind::kReconnect;
};

// ===== 每连接状态 =====

struct PendingHttp {             // Up 前允许挂一个 pending 请求
    HttpRequestSpec spec;
    std::string     encoded;
};

struct HttpReadState {           // HTTP 响应分帧状态（每连接一份）
    std::string                     head_buf;
    std::optional<HttpResponseHead> head;
    ChunkState                      chunk;
    BodyForm                        form = BodyForm::kEof;
    uint64_t                        received = 0;
    bool                            head_done = false;
};

// ===== 终端线格式（12B 大端帧头 + JSON + 裸 PCM） =====
constexpr size_t kMaxFrameJsonBytes  = 1u << 20;    // 单帧 JSON 上限
constexpr size_t kMaxFrameAudioBytes = 16u << 20;   // 单帧 PCM 上限

struct FrameHeader {
    uint32_t total_len = 0;   // = 12 + json_len + audio_len
    uint32_t json_len = 0;
    uint32_t audio_len = 0;
};

struct Frame {
    FrameHeader          head{};
    std::string          json;
    std::vector<std::byte> audio;
};

bool check_frame_header(const FrameHeader&);
std::expected<Frame, NetErr> decode_frame(std::span<const std::byte>);
std::vector<std::byte> encode_frame(const Frame&);
std::expected<NetMessage, NetErr> decode_message_json(std::string_view json,
                                                      TerminalId fallback = 0);
std::string encode_message_json(const OutgoingMessage&);
std::string encode_voice_json(TerminalId, const VoiceMeta&);
std::expected<VoiceMeta, NetErr> decode_voice_json(std::string_view json, TerminalId& terminal);

enum class ConnState : uint8_t {
    kConnecting,   // 代跑 connect 中 / 等退避
    kIdle,         // 已 Up，无在飞请求
    kRequestSent,  // 请求已入写队列，等响应头
    kReadingHead,  // 请求已写出，等响应头
    kReadingBody,  // 响应头已到，读体
    kClosed,       // close_conn 或不可恢复错误
};

struct ConnRecord {
    ConnId      id = 0;
    ConnId      server_conn = 0;    // 客户端桩：服务端 ConnId（事件映射回本地 id）
    uint8_t     shape = kHttpStream;
    TerminalId  terminal = 0;
    PipeId      events = kNoPipe;   // 入站事件收件管道（注册时声明）
    PeerId      rpc_peer = 0;       // 0 = 本进程调用；非 0 = 02 对端（notify 信封回程）
    int         fd = -1;
    bool        up = false;
    bool        dead = false;
    bool        closed = false;
    ConnState   state = ConnState::kConnecting;
    std::string addr;
    std::string host_header;        // "host:port"
    uint64_t    timeout_ns = kDefaultReadIdleNs;

    HttpReadState http;
    bool          in_flight = false;
    bool          keep_alive = true;
    uint64_t      body_bytes = 0;
    std::optional<PendingHttp> pending;
    std::string   frame_acc;      // 终端线格式：粘包/半包累积

    std::string              write_buf;
    size_t                   write_offset = 0;   // 部分写：下一次从该偏移续写
    bool                     writing = false;
    std::deque<std::string>  wq;

    bool        connect_in_progress = false;
    TimerHandle connect_th = 0;     // 退避定时器
    TimerHandle read_th = 0;        // 读空闲超时
    uint32_t    backoff_step = 0;

    OpCtx read_op{};
    std::array<std::byte, kReadChunk> read_buf{};
};

struct ConnectTaskState {        // 代跑任务的生命周期不依赖 Net（stop 后可安全收尾）
    Dispatcher* d = nullptr;
    std::atomic<bool> cancelled{false};
    std::mutex mu;
    std::condition_variable cv;
    int outstanding = 0;
};

enum class ClientRpcKind : uint8_t { kConnect, kSendHttp, kSendText, kSendMessage, kClose };
struct ClientRpc {               // 客户端桩：在飞 02 请求 → 本地连接
    ClientRpcKind kind = ClientRpcKind::kConnect;
    ConnId        local = 0;
};

struct ClientWaiter {            // send_message 客户端同步等回执（远端查无终端要回 false）
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
};

// 客户端桩发送（调用方持 Net::mu）
RequestId client_request_locked(Net&, ClientRpcKind, ConnId, std::string, uint64_t);

}  // namespace net

// ===== 资源聚合体（定义在实现文件；应用层只见前向声明） =====
// 与 Dispatcher / Ipc / Timer 同形：类在全局命名空间，门面自由函数在 net 命名空间。

class Net {
public:
    Net(Dispatcher& dispatcher, Timer& timer_endpoint, Ipc& ipc_endpoint);
    ~Net();

    bool stopped() const { return !running.load(std::memory_order_acquire); }

    Dispatcher& d;
    Timer&      timer;
    Ipc&        ipc;
    PipeId      inbox = kNoPipe;
    std::atomic<bool> running{true};
    std::atomic<bool> rpc_ready{false};

    std::mutex mu;                  // 护 conns / 每连接状态（inbox 单线程 + 门面任意线程）
    std::unordered_map<ConnId, std::unique_ptr<net::ConnRecord>> conns;
    ConnId next_conn = 1;
    std::vector<Backoff> backoff;   // 退避行（数据，不写分支）

    std::shared_ptr<net::ConnectTaskState> tasks;

    // ---- 终端侧（kFramed） ----
    int         listen_fd = -1;
    int         listen_stop_fd = -1;
    PipeId      listen_events = kNoPipe;
    std::thread acceptor;
    std::unordered_map<TerminalId, ConnId> terminal_conns;

    // ---- 客户端桩 / mock ----
    bool        client = false;
    bool        mock = false;
    std::string mock_reply;
    PeerId      hub = 0;
    PipeId      client_events = kNoPipe;
    std::unordered_map<RequestId, net::ClientRpc> client_rpcs;
    std::unordered_map<RequestId, std::shared_ptr<net::ClientWaiter>> client_waiters;
    std::unordered_map<RequestId, IpcMessageView> client_early_responses;   // 响应先于登记
    std::unordered_map<ConnId, std::vector<Event>> client_early;   // 服务端 ConnId → 先到的 notify
};

namespace net {

// ===== 编排函数：带副作用，动词用命令式 =====

void on_net_event(Net&, const Event&);
void on_connect_done(Net&, const Event&);
void on_read_done(Net&, const Event&);
void on_write_done(Net&, const Event&);
void on_broken(Net&, const Event&);
void on_reconnect(Net&, const Event&);
void on_net_rpc_request(Net&, const Event&);

ConnId connect_impl(Net&, const std::string& addr, uint8_t shape, PipeId events,
                    uint64_t timeout_ns, PeerId rpc_peer);

enum class SendOutcome : uint8_t { kOk, kBroken, kBusy, kRejected };

// ===== 终端侧编排（terminal.cc） =====
void stop_listen(Net&);
void teardown_terminal_locked(Net&, ConnRecord&, int32_t why);   // 注销归属 + 报 down + 关 fd（不重连）
void on_terminal_read_locked(Net&, ConnRecord&, std::string_view);
void on_voice_data(Net&, const Event&);
SendOutcome send_message_outcome(Net&, const OutgoingMessage&);
SendOutcome send_voice_outcome(Net&, TerminalId, VoiceMeta, std::span<const std::byte>);

// ===== 02 RPC 纯函数（rpc.cc） =====

struct NetRpcCall {
    enum class Op : uint8_t { kConnect, kSendText, kSendHttp, kSendMessage, kClose }
        op = Op::kConnect;
    std::string      addr;
    uint8_t          shape = kHttpStream;
    PipeId           events = kNoPipe;
    uint64_t         timeout_ns = 0;
    ConnId           conn = 0;
    std::string      text;
    HttpRequestSpec  spec;
    OutgoingMessage  message;
};

// 门面发送结果：bool 门面只关心 kOk；RPC 对端据此映射 IpcError（不一律 kBusy）。
SendOutcome send_text_outcome(Net&, ConnId, std::string_view);
SendOutcome send_http_outcome(Net&, ConnId, const HttpRequestSpec&);

std::expected<NetRpcCall, int32_t> parse_net_rpc_call(std::string_view body);
std::string encode_net_rpc_request(const NetRpcCall&);
std::string encode_net_rpc_ok_conn(ConnId);
std::string encode_net_rpc_ok();
std::string encode_net_rpc_fail();
struct NetRpcResponse { bool ok = false; ConnId conn = 0; };
std::expected<NetRpcResponse, int32_t> parse_net_rpc_response(std::string_view body);
std::expected<std::string, int32_t> encode_net_event_envelope(const Event&, PipeId);
std::expected<Event, int32_t> decode_net_event_envelope(std::string_view body);

// 文本流块可能切在 UTF-8 中间；JSON 信封用 base64 承载原始字节。
std::string base64_encode(std::string_view bytes);
std::expected<std::string, int32_t> base64_decode(std::string_view text);

// ===== 客户端桩编排（net.cc） =====
void on_client_rpc_event(Net&, const Event&);   // 02 response（桩自己的 inbox）
void client_fail_all(Net&, int32_t why);

// ===== 白盒观测口（测试用；正常路径走门面） =====

void   set_backoff_rows(Net&, std::span<const Backoff>);
size_t conn_count(Net&);
bool   conn_up(Net&, ConnId);
int    conn_fd(Net&, ConnId);
bool   conn_in_flight(Net&, ConnId);

}  // namespace net
