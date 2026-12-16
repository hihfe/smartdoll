#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>

#include "disp.h"
#include "tmr.h"
#include "with.h"

using RequestId = uint64_t;
using PeerId =
    uint32_t;
using RingId = uint32_t;

inline constexpr EventDef kTypeIpcRequest{100, kIpc,
                                          Qos::kBlock};
inline constexpr EventDef kTypeIpcResponse{
    101, kIpc, Qos::kBlock};
inline constexpr EventDef kTypeIpcNotify{
    102, kIpc, Qos::kBlock};
inline constexpr EventDef kTypeIpcDataReady{
    103, kIpc, Qos::kBlock};
inline constexpr EventDef kTypeIpcBroken{
    104, kIpc, Qos::kBlock};
inline constexpr EventDef kTypeIpcTimeout{
    105, kIpc, Qos::kBlock};

inline constexpr EventDef kTypeIpcDataLost{
    106, kIpc, Qos::kBlock};
inline constexpr EventDef kTypeIpcReconnect{
    107, kIpc, Qos::kBlock};

inline constexpr uint32_t kMaxPayload =
    1u << 20;

inline constexpr uint32_t kIpcMagic =
    0x444f4c4c;
inline constexpr uint16_t kIpcVersion = 1;

struct IpcHeader {
  uint32_t magic;
  uint16_t version;
  uint16_t type;

  uint64_t request_id;
  uint32_t payload_len;
  int32_t error_code;
  uint64_t seq;
};
static_assert(sizeof(IpcHeader) == 32);

struct IpcMessage {
  IpcHeader head;
  std::string
      body;
};

enum class IpcError : int32_t {
  kOk = 0,
  kBadMagic = 1,
  kUnsupported = 2,
  kRejected = 3,
  kTimeout = 4,
  kBusy = 5,
  kBroken = 6,
  kTooLarge = 7,
};

inline constexpr OpPolicy kOpIpcRequest{
    OpKind::kIpcRequest, TimeoutSrc::kCaller, 0, OpTimeoutAct::kSynthReply,
    OpLateAct::kDropCount};

struct IpcMessageView {
  PeerId from;
  IpcHeader head;
  std::string body;
};

struct IpcTimeoutPayload {
  RequestId id;
};

struct IpcBrokenPayload {
  PeerId peer;
  int32_t why;
};

struct IpcLostPayload {
  RingId ring;
  uint64_t from, to;
};

struct IpcReconnectPayload {
  PeerId peer;
};

struct DataBlockView {
  const void *data;
  size_t len;
  RingId ring;
  PeerId from;
  uint64_t seq;
  size_t pos;
};

class Ipc;

struct IpcDeleter {
  void operator()(Ipc *) const;
};
using IpcPtr = std::unique_ptr<Ipc, IpcDeleter>;

namespace ipc {
IpcPtr create(Dispatcher &, Timer &);
void listen(
    Ipc &, const std::string &path,
    PipeId events);
PeerId
connect(Ipc &, const std::string &path,
        PipeId events);

bool adopt_data_rings(Ipc &, PeerId hub, int tx_memfd, int tx_efd, int rx_memfd,
                      int rx_efd);
RequestId request(Ipc &, PeerId to, IpcMessage, PipeId reply,
                  uint64_t timeout_ns);
void respond(Ipc &, PeerId to, RequestId, IpcMessage,
             int32_t err);
void notify(Ipc &, PeerId to, IpcMessage);
bool write_data(Ipc &, PeerId to,
                std::span<const std::byte>);
void release(Ipc &, DataBlockView &);
std::optional<DataBlockView> take_data(
    Ipc &, PeerId to,
    uint64_t timeout_ns);

void stop(Ipc &);

Aspect block(Ipc &,
             DataBlockView &);

}
