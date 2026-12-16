#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "bio.h"
#include "disp.h"
#include "ipc.h"
#include "policy.h"
#include "tmr.h"

inline constexpr EventDef kTypeBionicSay       {1050, kBiz, Qos::kBlock};
inline constexpr EventDef kTypeBionicMode      {1051, kBiz, Qos::kBlock};
inline constexpr EventDef kTypeBionicModeTimer {1052, kBiz, Qos::kBlock};

constexpr uint8_t kModeAwake   = 1;
constexpr uint8_t kModeSleep   = 2;
constexpr uint8_t kModeQuiet   = 3;
constexpr uint8_t kModeScared  = 4;
constexpr uint8_t kModeComfort = 5;

constexpr uint8_t kSayScared   = 1;
constexpr uint8_t kSayHappy    = 2;
constexpr uint8_t kSayRelieved = 3;

struct BionicSay {
    uint8_t     reason;
    std::string text;
    uint64_t    t_ns;
};

struct BionicMode {
    uint8_t  mode;
    uint64_t t_ns;
};

struct BionicModeTimer {
    uint8_t  mode;
    uint64_t t_ns;
};

constexpr uint8_t kTrigTouch     = 1;
constexpr uint8_t kTrigDlgState  = 2;
constexpr uint8_t kTrigDlgCue    = 3;
constexpr uint8_t kTrigModeTimer = 4;

namespace bio { using ::SvcReq; }

enum ActKind : uint8_t {
    kActBioConfigure = 1,
    kActBioTrigger   = 2,
    kActSay          = 3,
    kActEnterMode    = 4,
};

struct Action {
    uint8_t      kind = 0;
    bio::SvcReq  bio{};
    uint8_t      mode = 0;
    uint8_t      reason = 0;
};

struct Trigger {
    uint8_t  source = 0;
    uint32_t match = 0;
    uint8_t  kind = 0;
    uint32_t mode_mask = 0;
};

struct BehaviorRow {
    Trigger             when{};
    std::vector<Action> then;
};

struct ModeExit {
    uint32_t ttl_ms = 0;
    uint8_t  next_mode = 0;
};

struct ModeRow {
    uint8_t                 mode = 0;
    std::vector<Action>     enter;
    std::optional<ModeExit> exit;
};

namespace bionic {

class Bionic;
struct BionicDeleter { void operator()(Bionic*) const; };
using BionicPtr = std::unique_ptr<Bionic, BionicDeleter>;

BionicPtr create(Bio&, Dispatcher&, Timer&, Ipc&, PipeId inbox = kNoPipe);
void      stop(Bionic&);
void      enter_mode(Bionic&, uint8_t mode);
PipeId    inbox(Bionic&);
void      bind_hub(Bionic&, PeerId hub);

}
