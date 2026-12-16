#pragma once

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

inline constexpr EventDef kTypeDlgState     {1000, kBiz, Qos::kBlock};
inline constexpr EventDef kTypeDlgTurnEnd   {1001, kBiz, Qos::kBlock};
inline constexpr EventDef kTypeDlgSentence  {1002, kBiz, Qos::kDropCount};
inline constexpr EventDef kTypeDlgCue       {1003, kBiz, Qos::kBlock};
inline constexpr EventDef kTypeDlgIdleTimer {1010, kBiz, Qos::kBlock};
inline constexpr EventDef kTypeDlgWatchTimer{1011, kBiz, Qos::kBlock};

using SessionId = uint64_t;

constexpr uint8_t kDlgIdle      = 0;
constexpr uint8_t kDlgListening = 1;
constexpr uint8_t kDlgThinking  = 2;
constexpr uint8_t kDlgSpeaking  = 3;

constexpr uint8_t kRouteTerminal = 1;
constexpr uint8_t kRouteLocal    = 2;

struct Route {
    uint8_t     kind = kRouteLocal;
    uint32_t    terminal = 0;
    uint32_t    mic = 0;
    uint32_t    spk = 0;
    AudioFormat fmt{16000, 1, 16, 320};
};

struct DialogSpec {
    std::string persona;
    std::string system;
    uint32_t    max_history = 8;
    uint64_t    llm_first_ns = 20'000'000'000ull;
    uint64_t    idle_ns = 60'000'000'000ull;
    uint64_t    watch_ns = 5'000'000'000ull;
    uint32_t    sentence_max = 60;
    bool        barge_in = true;

    uint32_t    wake_src = 0;
    std::string wake_keywords;
    std::string wake_keywords_buf;
    float       wake_threshold = 0.25f;
    float       wake_score = 1.0f;
    uint32_t    wake_cooldown_ms = 1500;
    Route       wake_route;
};

enum class DlgErr : int32_t {
    kOk          = 0,
    kInterrupted = -1,
    kAsrFail     = -2,
    kLlmFail     = -3,
    kTtsFail     = -4,
    kRouteDown   = -5,
    kBroken      = -6,
};

struct Turn {
    SessionId   session = 0;
    uint32_t    turn_seq = 0;
    std::string heard;
    std::string reply;
    int32_t     status = 0;
    uint64_t    t_ns = 0;
};

struct Sentence {
    SessionId   session = 0;
    TaskId      llm = 0;
    std::string text;
    bool        last = false;
};

struct DlgStateInfo {
    SessionId session = 0;
    uint8_t   state = kDlgIdle;
    uint32_t  turn_seq = 0;
    uint64_t  t_ns = 0;
};

constexpr uint8_t kCueCommand = 1;
constexpr uint8_t kCueKeyword = 2;
constexpr uint8_t kCueTone    = 3;

struct DlgCue {
    SessionId   session = 0;
    uint8_t     kind = kCueKeyword;
    std::string phrase;
    uint64_t    t_ns = 0;
};

namespace dlg {

class Dialog;

struct DialogDeleter {
    void operator()(Dialog*) const;
};
using DialogPtr = std::unique_ptr<Dialog, DialogDeleter>;

DialogPtr create(Dispatcher&, Timer&, Ipc&, const DialogSpec&, PipeId events);
DialogPtr create(Dispatcher&, Timer&, Ipc&, ai::Ai&, const DialogSpec&, PipeId events);
void      bind_ai(Dialog&, ai::Ai&);
void      bind_hub(Dialog&, PeerId);
PipeId    inbox(Dialog&);

SessionId begin(Dialog&, const Route&);
bool      start_wake(Dialog&);
void      end(Dialog&, SessionId, int32_t why);
void      stop(Dialog&);

}
