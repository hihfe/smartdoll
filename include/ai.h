#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "disp.h"
#include "ipc.h"
#include "media.h"
#include "net.h"
#include "policy.h"
#include "tmr.h"

inline constexpr EventDef kTypeAiError     {500, kAi, Qos::kBlock};
inline constexpr EventDef kTypeAiCancelDone{501, kAi, Qos::kBlock};
inline constexpr EventDef kTypeAiOpenAck   {502, kAi, Qos::kBlock};
inline constexpr EventDef kTypeAiDead      {503, kAi, Qos::kBlock};

inline constexpr EventDef kTypeSpeechBegin {510, kAi, Qos::kBlock};
inline constexpr EventDef kTypeSpeechEnd   {511, kAi, Qos::kBlock};
inline constexpr EventDef kTypeAsrFinal    {512, kAi, Qos::kBlock};
inline constexpr EventDef kTypeAsrPartial  {513, kAi, Qos::kDropCount};
inline constexpr EventDef kTypeAsrRunDone  {514, kAi, Qos::kBlock};
inline constexpr EventDef kTypeWakeHit     {515, kAi, Qos::kBlock};

inline constexpr EventDef kTypeLlmDelta    {550, kAi, Qos::kBlock};
inline constexpr EventDef kTypeLlmDone     {551, kAi, Qos::kBlock};
inline constexpr EventDef kTypeLlmFstTimer {552, kAi, Qos::kBlock};

inline constexpr EventDef kTypeTtsBegin    {580, kAi, Qos::kBlock};
inline constexpr EventDef kTypeTtsDone     {581, kAi, Qos::kBlock};
inline constexpr EventDef kTypeTtsRunDone  {582, kAi, Qos::kBlock};

using TaskId = uint64_t;

constexpr uint8_t kTaskAsr = 1;
constexpr uint8_t kTaskLlm = 2;
constexpr uint8_t kTaskTts = 3;
constexpr uint8_t kTaskKws = 4;

constexpr uint8_t kSegUpstream = 1;
constexpr uint8_t kSegVad      = 2;

enum class AiErr : int32_t {
    kOk        = 0,
    kTimeout   = -1,
    kBroken    = -2,
    kRejected  = -3,
    kBadStream = -4,
    kEngine    = -5,
    kCancelled = -6,
    kTooLong   = -7,
    kLost      = -8,
};

struct AsrSpec {
    uint32_t    src;
    AudioFormat fmt;
    uint8_t     seg_mode;
    std::string lang;
};

struct SpeechSeg {
    TaskId   task;
    uint32_t seg_seq;
    uint64_t t_ns;
};

struct KwsSpec {
    uint32_t    src;
    AudioFormat fmt;
    std::string keywords;
    std::string keywords_buf;
    float       threshold = 0.25f;
    float       score = 1.0f;
    uint32_t    cooldown_ms = 1500;
};

struct WakeHit {
    std::string keyword;
    float       score = 0.0f;
    uint64_t    t_ns = 0;
};

struct AsrResult {
    TaskId      task;
    uint32_t    seg_seq;
    std::string text;
    float       confidence;
    uint64_t    t_ns;
};

struct LlmRequest {
    std::string messages;
    std::string options;
};

struct LlmDelta {
    TaskId      task;
    std::string text;
    uint64_t    t_ns;
};

struct LlmDone {
    TaskId      task;
    int32_t     status;
    std::string usage;
    uint64_t    t_ns;
};

struct TtsSpec {
    uint32_t    route;
    AudioFormat fmt;
    std::string voice;
};

struct AiErrorInfo {
    TaskId      task;
    int32_t     err;
    std::string what;
    uint64_t    t_ns;
};

struct AiDeadInfo {
    int32_t     why;
    std::string component;
    uint64_t    t_ns;
};

struct AsrDecoded {
    std::string text;
    float       confidence = 0.0f;
};

class AsrEngine {
public:
    virtual ~AsrEngine() = default;

    virtual std::expected<AsrDecoded, int32_t> decode(std::span<const std::byte> pcm,
                                                      const AudioFormat& fmt) = 0;
};

struct KwsHit {
    std::string keyword;
    float       score = 0.0f;
};

class KwsEngine {
public:
    virtual ~KwsEngine() = default;

    virtual std::expected<std::optional<KwsHit>, int32_t> accept(std::span<const std::byte> pcm,
                                                                 const AudioFormat& fmt) = 0;
    virtual void reset() = 0;
};

struct TtsBlock {
    std::vector<std::byte> pcm;
    bool                   is_final = false;
};

using TtsBlockSink = std::function<bool(TtsBlock&&)>;

class TtsEngine {
public:
    virtual ~TtsEngine() = default;

    virtual AudioFormat format() const = 0;

    virtual std::expected<void, int32_t> synthesize(std::string_view text, const TtsSpec& spec,
                                                    const TtsBlockSink& emit) = 0;
};

struct LlmEndpoint {
    std::string addr;
    std::string path;
    std::string api_key;
    std::string model;
    uint32_t    timeout_ms = 20000;
};

struct AiDeps {
    std::shared_ptr<AsrEngine> asr;
    std::shared_ptr<TtsEngine> tts;
    std::shared_ptr<KwsEngine> kws;
    PeerId                     data_peer = 0;
    uint8_t                    dialect = 0;
    Net*                       net = nullptr;
    LlmEndpoint                llm_endpoint;
};

struct SherpaAsrConfig {
    std::string model_type;
    std::string model;
    std::string encoder;
    std::string decoder;
    std::string joiner;
    std::string tokens;
    std::string language;
    std::string provider = "cpu";
    int32_t     num_threads = 1;
    bool        debug = false;
};

struct SherpaTtsConfig {
    std::string model_type = "vits";
    std::string model;
    std::string acoustic_model;
    std::string vocoder;
    std::string tokens;
    std::string data_dir;
    std::string lexicon;
    std::string dict_dir;
    std::string provider = "cpu";
    int32_t     speaker_id = 0;
    float       speed = 1.0f;
    float       noise_scale = 0.667f;
    float       length_scale = 1.0f;
    int32_t     num_threads = 1;
    bool        debug = false;
};

struct SherpaKwsConfig {
    std::string encoder;
    std::string decoder;
    std::string joiner;
    std::string tokens;
    std::string model_type = "zipformer2";
    std::string keywords_file;
    std::string keywords_buf;
    float       keywords_score = 1.0f;
    float       keywords_threshold = 0.25f;
    int32_t     max_active_paths = 4;
    int32_t     num_trailing_blanks = 1;
    std::string provider = "cpu";
    int32_t     num_threads = 1;
    bool        debug = false;
};

namespace ai {

class Ai;

struct AiDeleter {
    void operator()(Ai*) const;
};
using AiPtr = std::unique_ptr<Ai, AiDeleter>;

AiPtr create(Dispatcher&, Timer&, Ipc&, AiDeps);
PipeId inbox(Ai&);
void  serve(Ai&, PeerId);
void  stop(Ai&);

AiPtr open_client(Dispatcher&, Timer&, Ipc&, PipeId app_events);
void  bind_hub(Ai&, PeerId hub);
bool  is_client(Ai&);

std::expected<std::shared_ptr<AsrEngine>, int32_t> make_sherpa_asr(const SherpaAsrConfig&);
std::expected<std::shared_ptr<TtsEngine>, int32_t> make_sherpa_tts(const SherpaTtsConfig&);
std::expected<std::shared_ptr<KwsEngine>, int32_t> make_sherpa_kws(const SherpaKwsConfig&);

TaskId asr_open(Ai&, const AsrSpec&, PipeId events);
TaskId kws_open(Ai&, const KwsSpec&, PipeId events);
TaskId llm_request(Ai&, const LlmRequest&, PipeId events, uint64_t timeout_ns);
TaskId synthesize(Ai&, const TtsSpec&, std::string_view text, PipeId events);
bool   cancel(Ai&, TaskId);

}
