#pragma once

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

constexpr size_t   kReadChunk          = 4096;
constexpr uint64_t kMaxHttpBodyBytes   = 64ull << 20;
constexpr uint64_t kDefaultReadIdleNs  = 30'000'000'000ull;
constexpr uint64_t kDefaultConnectNs   = 5'000'000'000ull;

struct NetConnectDonePayload {
    ConnId conn = 0;
    int    fd = -1;
    int32_t err = 0;
};

enum class NetTimerKind : uint8_t { kReconnect = 0, kReadIdle = 1 };

struct NetReconnectPayload {
    ConnId       conn = 0;
    NetTimerKind kind = NetTimerKind::kReconnect;
};

struct PendingHttp {
    HttpRequestSpec spec;
    std::string     encoded;
};

struct HttpReadState {
    std::string                     head_buf;
    std::optional<HttpResponseHead> head;
    ChunkState                      chunk;
    BodyForm                        form = BodyForm::kEof;
    uint64_t                        received = 0;
    bool                            head_done = false;
};

constexpr size_t kMaxFrameJsonBytes  = 1u << 20;
constexpr size_t kMaxFrameAudioBytes = 16u << 20;

struct FrameHeader {
    uint32_t total_len = 0;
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
    kConnecting,
    kIdle,
    kRequestSent,
    kReadingHead,
    kReadingBody,
    kClosed,
};

constexpr size_t kWriteQueueHighWater = 1024;

struct QueuedWrite {
    std::string data;
    Qos         qos = Qos::kBlock;
};

struct ConnRecord {
    ConnId      id = 0;
    ConnId      server_conn = 0;
    uint8_t     shape = kHttpStream;
    TerminalId  terminal = 0;
    PipeId      events = kNoPipe;
    PeerId      rpc_peer = 0;
    int         fd = -1;
    bool        up = false;
    bool        dead = false;
    bool        closed = false;
    ConnState   state = ConnState::kConnecting;
    std::string addr;
    std::string host_header;
    uint64_t    timeout_ns = kDefaultReadIdleNs;

    HttpReadState http;
    bool          in_flight = false;
    bool          keep_alive = true;
    uint64_t      body_bytes = 0;
    std::optional<PendingHttp> pending;
    std::string   frame_acc;

    std::string              write_buf;
    size_t                   write_offset = 0;
    bool                     writing = false;
    std::deque<QueuedWrite>  wq;
    size_t                   wq_limit = kWriteQueueHighWater;
    size_t                   write_drops = 0;

    bool        connect_in_progress = false;
    TimerHandle connect_th = 0;
    TimerHandle read_th = 0;
    uint32_t    backoff_step = 0;

    OpCtx read_op{};
    std::array<std::byte, kReadChunk> read_buf{};
};

struct ConnectTaskState {
    Dispatcher* d = nullptr;
    std::atomic<bool> cancelled{false};
    std::mutex mu;
    std::condition_variable cv;
    int outstanding = 0;
};

enum class ClientRpcKind : uint8_t { kConnect, kSendHttp, kSendText, kSendMessage, kClose };
struct ClientRpc {
    ClientRpcKind kind = ClientRpcKind::kConnect;
    ConnId        local = 0;
};

struct ClientWaiter {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
};

RequestId client_request_locked(Net&, ClientRpcKind, ConnId, std::string, uint64_t);

}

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

    std::mutex mu;
    std::unordered_map<ConnId, std::unique_ptr<net::ConnRecord>> conns;
    ConnId next_conn = 1;
    std::vector<Backoff> backoff;

    std::shared_ptr<net::ConnectTaskState> tasks;

    int         listen_fd = -1;
    int         listen_stop_fd = -1;
    PipeId      listen_events = kNoPipe;
    std::thread acceptor;
    std::unordered_map<TerminalId, ConnId> terminal_conns;

    bool        client = false;
    bool        mock = false;
    std::string mock_reply;
    PeerId      hub = 0;
    PipeId      client_events = kNoPipe;
    std::unordered_map<RequestId, net::ClientRpc> client_rpcs;
    std::unordered_map<RequestId, std::shared_ptr<net::ClientWaiter>> client_waiters;
    std::unordered_map<RequestId, IpcMessageView> client_early_responses;
    std::unordered_map<ConnId, std::vector<Event>> client_early;
};

namespace net {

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

void stop_listen(Net&);
void teardown_terminal_locked(Net&, ConnRecord&, int32_t why);
void on_terminal_read_locked(Net&, ConnRecord&, std::string_view);
void on_voice_data(Net&, const Event&);
SendOutcome send_message_outcome(Net&, const OutgoingMessage&);
SendOutcome send_voice_outcome(Net&, TerminalId, VoiceMeta, std::span<const std::byte>);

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

std::string base64_encode(std::string_view bytes);
std::expected<std::string, int32_t> base64_decode(std::string_view text);

void on_client_rpc_event(Net&, const Event&);
void client_fail_all(Net&, int32_t why);

void   set_backoff_rows(Net&, std::span<const Backoff>);
size_t conn_count(Net&);
bool   conn_up(Net&, ConnId);
int    conn_fd(Net&, ConnId);
bool   conn_in_flight(Net&, ConnId);

bool enqueue_write(Net&, ConnRecord&, std::string, Qos);
void start_next_write(Net&, ConnRecord&);

size_t terminal_write_queue(Net&, TerminalId);
size_t terminal_write_drops(Net&, TerminalId);
std::vector<uint32_t> terminal_queued_voice_sequences(Net&, TerminalId);
void set_terminal_write_limit(Net&, TerminalId, size_t);

}
