#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "policy.h"
#include "txio.h"

inline constexpr EventDef kTypeSvcState   {600, kBio, Qos::kBlock};
inline constexpr EventDef kTypeSvcError   {601, kBio, Qos::kBlock};
inline constexpr EventDef kTypeSvcDone    {602, kBio, Qos::kBlock};

inline constexpr EventDef kTypeTouch      {610, kBio, Qos::kBlock};

inline constexpr EventDef kTypeBreathTick {640, kBio, Qos::kDropCount};

inline constexpr EventDef kTypeTempReport {670, kBio, Qos::kBlock};
inline constexpr EventDef kTypeHeartTick  {690, kBio, Qos::kDropCount};

using SvcId = uint32_t;

constexpr uint8_t kSvcTouch  = 1;
constexpr uint8_t kSvcBreath = 2;
constexpr uint8_t kSvcTemp   = 3;
constexpr uint8_t kSvcMotion = 4;
constexpr uint8_t kSvcHeart  = 5;

constexpr uint8_t kSvcDown     = 0;
constexpr uint8_t kSvcUp       = 1;
constexpr uint8_t kSvcDegraded = 2;

constexpr uint8_t kTouchDown = 1;
constexpr uint8_t kTouchUp   = 2;

struct SvcReq {
    SvcId       svc;
    std::string verb;
    std::string args;
    uint64_t    seq;
};

struct SvcResult {
    SvcId    svc;
    uint64_t seq;
    int32_t  status;
    uint64_t t_ns;
};

enum class SvcErr : int32_t {
    kOk          = 0,
    kNoSuchVerb  = -1,
    kNoSuchAsset = -2,
    kBadArgs     = -3,
    kBusy        = -4,
    kDead        = -5,
    kCancelled   = -6,
};

struct SvcStateInfo {
    SvcId    svc;
    uint8_t  state;
    int32_t  why;
    uint64_t t_ns;
};

struct SvcErrorInfo {
    SvcId       svc;
    int32_t     err;
    std::string what;
    uint64_t    t_ns;
};

struct TouchPoint {
    uint32_t part;
    uint32_t code;
    uint8_t  kind;
    uint64_t t_ns;
};

struct TempReport {
    SvcId  svc;
    double celsius;
    double target;
    bool   heating;
    uint64_t t_ns;
};

struct BioDevices {
    DeviceId touch  = 0;
    DeviceId breath = 0;
    DeviceId temp   = 0;
    DeviceId heater = 0;
    DeviceId motion = 0;
    DeviceId heart  = 0;
};

namespace bio { class Bio; }
using Bio = bio::Bio;

struct BioDeleter {
    void operator()(Bio*) const;
};
using BioPtr = std::unique_ptr<Bio, BioDeleter>;

namespace bio {

BioPtr create(Dispatcher&, Timer&, Ipc&);
BioPtr create(Dispatcher&, Timer&, Ipc&, TxnIo&);
void   bind(Bio&, const BioDevices&);
void   serve(Bio&);
void   stop(Bio&);

bool start(Bio&, SvcId, PipeId events);

bool stop(Bio&, SvcId);
bool configure(Bio&, const SvcReq&);

bool trigger(Bio&, const SvcReq&);
}
