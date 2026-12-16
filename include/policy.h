#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

using EventType = uint32_t;

enum ModuleId : uint32_t {
    kDisp = 0, kIpc = 100, kNet = 200, kTmr = 300, kDev = 400, kAi = 500, kBio = 600, kBiz = 1000,
};

enum class Qos { kBlock, kDropCount, kKeepLatest };

struct EventDef {
    EventType  id;
    ModuleId   owner;
    Qos        qos;
    constexpr operator EventType() const { return id; }
};

enum class OpKind {
    kIpcRequest,
    kTxIo,
    kEventIo,
    kNetConnect,
    kLlmRequest,
    kAsrTts,
    kTimerfdRead,
    kUringIo,
};

enum class TimeoutSrc { kNone, kCaller, kSpec };

enum class OpTimeoutAct {
    kNone,
    kSynthReply,
    kKillDevice,
    kBackoffNext,
    kCloseCase,
    kSelfHeal,
};

enum class OpLateAct { kNone, kDropCount };

struct OpPolicy {
    OpKind       kind;
    TimeoutSrc   timeout_src;
    uint64_t     timeout_ns;
    OpTimeoutAct on_timeout;
    OpLateAct    on_late;
};

enum class ErrSource {
    kKernelErrno, kBadFrame, kBadJson,
    kIpcOversize, kNetOversize, kIpcReject, kIpcVersion, kIpcBroken, kNetBroken,
    kAlsaXrun, kAlsaFatal, kPeriphOpFail, kPeriphDead,
    kAiTaskFail, kAiEngineDead,
};

enum class ErrLayer { kTransport, kProtocol, kState, kDevice, kTask };

enum class ErrAction {
    kTranslate,
    kDisconnect,
    kDropCount,
    kReply,
    kBrokenReport,
    kRecover,
    kKill,
    kFillStatus,
    kKillComponent,
};

struct ErrPolicy {
    ErrSource source;
    ErrLayer  layer;
    ErrAction action;
};

enum class DevMech { kStreamThread, kDeferRun, kResidentRead, kWatch };

enum class DevIo { kStreamSpec, kDeviceSpec };

struct DevicePolicy {
    uint8_t kind;
    DevMech mech;
    DevIo   io;
};

struct Backoff {
    uint32_t step;
    uint64_t interval_ns;
};

inline constexpr OpPolicy kOpTxIo{OpKind::kTxIo, TimeoutSrc::kSpec, 500'000'000,
                                  OpTimeoutAct::kKillDevice, OpLateAct::kDropCount};

inline constexpr OpPolicy kOpEventIo{OpKind::kEventIo, TimeoutSrc::kNone, 0,
                                     OpTimeoutAct::kNone, OpLateAct::kDropCount};

inline constexpr ErrPolicy kErrAlsaXrun{ErrSource::kAlsaXrun, ErrLayer::kDevice, ErrAction::kRecover};
inline constexpr ErrPolicy kErrAlsaFatal{ErrSource::kAlsaFatal, ErrLayer::kDevice, ErrAction::kKill};
inline constexpr ErrPolicy kErrPeriphOpFail{ErrSource::kPeriphOpFail, ErrLayer::kDevice, ErrAction::kFillStatus};
inline constexpr ErrPolicy kErrPeriphDead{ErrSource::kPeriphDead, ErrLayer::kDevice, ErrAction::kKill};

struct IdSegment {
    ModuleId owner;
    uint32_t lo, hi;
};

inline constexpr std::array kIdSegments{
    IdSegment{kDisp, 0,    100},
    IdSegment{kIpc,  100,  200},
    IdSegment{kNet,  200,  300},
    IdSegment{kTmr,  300,  400},
    IdSegment{kDev,  400,  500},
    IdSegment{kAi,   500,  600},
    IdSegment{kBio,  600,  700},
    IdSegment{kBiz,  1000, std::numeric_limits<uint32_t>::max()},
};

constexpr bool segments_disjoint() {
    for (std::size_t i = 0; i < kIdSegments.size(); ++i)
        for (std::size_t j = i + 1; j < kIdSegments.size(); ++j)
            if (kIdSegments[i].lo < kIdSegments[j].hi && kIdSegments[j].lo < kIdSegments[i].hi)
                return false;
    return true;
}
static_assert(segments_disjoint(), "policy: 号段互不重叠");

constexpr bool row_in_segment(const EventDef& r) {
    for (const auto& s : kIdSegments)
        if (s.owner == r.owner) return r.id >= s.lo && r.id < s.hi;
    return false;
}

template <std::size_t N>
constexpr bool rows_unique(const std::array<EventDef, N>& rows) {
    for (std::size_t i = 0; i < N; ++i)
        for (std::size_t j = i + 1; j < N; ++j)
            if (rows[i].id == rows[j].id) return false;
    return true;
}

template <std::size_t N>
constexpr bool rows_in_segments(const std::array<EventDef, N>& rows) {
    for (const auto& r : rows)
        if (!row_in_segment(r)) return false;
    return true;
}

inline constexpr std::size_t kOpKindCount = 8;

template <std::size_t N>
constexpr bool op_rows_complete(const std::array<OpPolicy, N>& rows) {
    if (N != kOpKindCount) return false;
    for (std::size_t k = 0; k < kOpKindCount; ++k) {
        std::size_t seen = 0;
        for (const auto& r : rows)
            if (static_cast<uint32_t>(r.kind) == k) ++seen;
        if (seen != 1) return false;
    }
    return true;
}
