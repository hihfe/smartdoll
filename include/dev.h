#pragma once

#include <cstdint>
#include <string>

#include "media.h"
#include "policy.h"

inline constexpr EventDef kTypeDeviceDead  {403, kDev, Qos::kBlock};
inline constexpr EventDef kTypeAudioPlayed {411, kDev, Qos::kDropCount};
inline constexpr EventDef kTypeStreamXrun  {412, kDev, Qos::kDropCount};
inline constexpr EventDef kTypeSensorSample{450, kDev, Qos::kDropCount};
inline constexpr EventDef kTypeActuatorDone{451, kDev, Qos::kBlock};
inline constexpr EventDef kTypeDeviceEvent {452, kDev, Qos::kBlock};
inline constexpr EventDef kTypeTxTimer     {453, kDev, Qos::kBlock};

using DeviceId = uint32_t;
using IoId     = uint64_t;

constexpr uint8_t kStream      = 1;
constexpr uint8_t kTransaction = 2;
constexpr uint8_t kEvent       = 3;

inline constexpr DevicePolicy kDeviceStream{kStream, DevMech::kStreamThread, DevIo::kStreamSpec};
inline constexpr DevicePolicy kDeviceTransaction{kTransaction, DevMech::kDeferRun, DevIo::kDeviceSpec};
inline constexpr DevicePolicy kDeviceEventWatch{kEvent, DevMech::kWatch, DevIo::kDeviceSpec};

constexpr uint8_t kCapture  = 1;
constexpr uint8_t kPlayback = 2;

struct StreamSpec {
    uint8_t     dir;
    std::string pcm;
    AudioFormat fmt;
};

struct StreamBlockAck {
    DeviceId dev;
    uint64_t seq;
    uint64_t t_ns;
};

struct StreamHealth {
    DeviceId dev;
    uint64_t xruns;
    uint64_t t_ns;
};

constexpr uint8_t kI2c  = 1;
constexpr uint8_t kSpi  = 2;
constexpr uint8_t kGpio = 3;

struct DeviceSpec {
    uint8_t     kind;
    uint8_t     bus;
    std::string path;
    uint32_t    addr;
    uint32_t    watchdog_ns;
};

struct SensorSample {
    DeviceId dev;
    uint32_t channel;
    double   value;
    uint64_t t_ns;
};

struct ActuatorCommand {
    DeviceId dev;
    uint32_t action;
    double   arg;
    uint64_t deadline_ns;
};

struct ActuatorResult {
    DeviceId dev;
    uint32_t action;
    int32_t  status;
};

struct DeviceEventInfo {
    DeviceId dev;
    uint32_t code;
    uint64_t t_ns;
};

struct DeviceDeadInfo {
    DeviceId dev;
    int32_t  why;
    uint64_t stall_ns;
};
