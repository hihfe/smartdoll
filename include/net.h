#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "disp.h"
#include "ipc.h"
#include "media.h"
#include "policy.h"
#include "tmr.h"

inline constexpr EventDef kTypeNetText       {200, kNet, Qos::kBlock};
inline constexpr EventDef kTypeNetMessage    {201, kNet, Qos::kBlock};
inline constexpr EventDef kTypeNetUp         {202, kNet, Qos::kBlock};
inline constexpr EventDef kTypeNetDown       {203, kNet, Qos::kBlock};
inline constexpr EventDef kTypeNetReconnect  {204, kNet, Qos::kBlock};
inline constexpr EventDef kTypeNetConnectDone{205, kNet, Qos::kBlock};
inline constexpr EventDef kTypeNetHttpHead   {206, kNet, Qos::kBlock};
inline constexpr EventDef kTypeNetTextEnd    {207, kNet, Qos::kBlock};

using ConnId     = uint64_t;

using TerminalId = uint32_t;

constexpr uint8_t kTextStream = 1;
constexpr uint8_t kFramed     = 2;
constexpr uint8_t kHttpStream = 3;

struct NetText {
    ConnId      conn;
    std::string chunk;

};

struct MessageHeader {
    std::string source;
    std::string msg_type;
    int64_t     timestamp;
};
struct EventPayload   { std::string event_name; std::string payload_json; };
struct CommandPayload { std::string command;    std::string params_json; };
using MessageBody = std::variant<EventPayload, CommandPayload>;

struct NetMessage {
    TerminalId    from;
    MessageHeader header;
    MessageBody   body;
};

struct OutgoingMessage {
    TerminalId    target;
    MessageHeader header;
    MessageBody   body;
};

struct NetConnInfo {
    ConnId     conn;
    TerminalId terminal;
    int32_t    why;
};

struct NetVoiceBlock {
    TerminalId peer;
    VoiceMeta  meta;
    uint32_t   pcm_len;

};

struct HttpHeader     { std::string name; std::string value; };

struct HttpRequestSpec {
    std::string             method;
    std::string             path;
    std::vector<HttpHeader> headers;
    std::string             body;
};

struct HttpHead {
    ConnId                  conn;
    int32_t                 status;
    std::vector<HttpHeader> headers;
};

struct NetTextEnd {
    ConnId  conn;
    int32_t why;
    uint64_t bytes;
};

enum class NetErr : int32_t {
    kOk        = 0,
    kBroken    = -1,
    kTimeout   = -2,
    kBadStream = -3,
    kTooLarge  = -4,
    kClosed    = -5,
};

class Net;

struct NetDeleter {
    void operator()(Net*) const;
};
using NetPtr = std::unique_ptr<Net, NetDeleter>;

namespace net {

NetPtr create(Dispatcher&, Timer&, Ipc&);
PipeId inbox(Net&);
void listen(Net&, uint16_t port, PipeId events);
void serve(Net&);
void stop(Net&);
void set_mock(Net&, std::string reply);

NetPtr open_client(Dispatcher&, Timer&, Ipc&);
void   set_client_events(Net&, PipeId events);
void   bind_hub(Net&, PeerId hub);
bool   is_client(Net&);
void   on_client_event(Net&, const Event&);
void   fail_all(Net&, int32_t why);

ConnId connect(Net&, const std::string& addr, uint8_t shape, PipeId events, uint64_t timeout_ns);
bool   send_text(Net&, ConnId, std::string_view);
bool   send_http(Net&, ConnId, const HttpRequestSpec&);
bool   close_conn(Net&, ConnId);
bool   send_message(Net&, const OutgoingMessage&);
bool   send_voice(Net&, TerminalId, VoiceMeta, std::span<const std::byte>);
}
