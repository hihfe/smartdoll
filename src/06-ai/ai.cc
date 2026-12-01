// 06 AI 域实现：语音前端归一化/切句、LLM 报文组装与流解析、TTS 出块、任务账本与编排。
// 引擎全部经 ai.h 注入缝（一期 mock，真机 sherpa-onnx / 03 文本流后补）。
// 机械动作走 with（live / 分流表），业务住自由函数；类只做资源聚合体。
#include "ai_internal.h"

#include <algorithm>
#include <any>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <random>
#include <utility>

#include "with.h"

namespace ai {

void on_ai_event(Ai&, const Event&);   // inbox 消费者（类构造函数登记，定义在下方）

namespace {

constexpr int32_t error_code(int32_t code) { return code; }

int16_t read_i16(const uint8_t* p) {
    int16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

void append_i16(std::vector<uint8_t>& out, int16_t v) {
    const uint8_t bytes[2]{uint8_t(uint16_t(v) & 0xff), uint8_t(uint16_t(v) >> 8)};
    out.push_back(bytes[0]);
    out.push_back(bytes[1]);
}

std::string_view trim_view(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' ||
                          s.front() == '\n'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' ||
                          s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

bool is_json_envelope(std::string_view text) {
    text = trim_view(text);
    if (text == "{}" || text == "[]") return true;
    if (text.size() < 2) return false;
    const char first = text.front();
    const char last = text.back();
    if (!((first == '{' && last == '}') || (first == '[' && last == ']'))) return false;
    return text.find('"') != std::string_view::npos;
}

std::expected<std::string, int32_t> extract_json_string(std::string_view obj, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\"";
    const size_t at = obj.find(needle);
    if (at == std::string_view::npos) return std::unexpected(error_code(int32_t(AiErr::kBadStream)));
    size_t pos = obj.find(':', at + needle.size());
    if (pos == std::string_view::npos) return std::unexpected(error_code(int32_t(AiErr::kBadStream)));
    ++pos;
    while (pos < obj.size() && (obj[pos] == ' ' || obj[pos] == '\t')) ++pos;
    if (pos >= obj.size() || obj[pos] != '"')
        return std::unexpected(error_code(int32_t(AiErr::kBadStream)));
    ++pos;
    std::string out;
    while (pos < obj.size()) {
        const char c = obj[pos++];
        if (c == '"') return out;
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (pos >= obj.size()) break;
        const char esc = obj[pos++];
        switch (esc) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'u': {
                if (pos + 4 > obj.size())
                    return std::unexpected(error_code(int32_t(AiErr::kBadStream)));
                unsigned code = 0;
                for (int i = 0; i < 4; ++i) {
                    const char h = obj[pos++];
                    code <<= 4;
                    if (h >= '0' && h <= '9') code |= unsigned(h - '0');
                    else if (h >= 'a' && h <= 'f') code |= unsigned(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') code |= unsigned(h - 'A' + 10);
                    else return std::unexpected(error_code(int32_t(AiErr::kBadStream)));
                }
                if (code < 0x80) out.push_back(char(code));
                else if (code < 0x800) {
                    out.push_back(char(0xC0 | (code >> 6)));
                    out.push_back(char(0x80 | (code & 0x3F)));
                } else {
                    out.push_back(char(0xE0 | (code >> 12)));
                    out.push_back(char(0x80 | ((code >> 6) & 0x3F)));
                    out.push_back(char(0x80 | (code & 0x3F)));
                }
                break;
            }
            default: return std::unexpected(error_code(int32_t(AiErr::kBadStream)));
        }
    }
    return std::unexpected(error_code(int32_t(AiErr::kBadStream)));
}

}  // namespace

// ===== TaskTable =====

TaskId TaskTable::add(uint8_t kind, PipeId events, uint32_t tag, PeerId peer) {
    return add_with_id(0, kind, events, tag, peer);
}

TaskId TaskTable::add_with_id(TaskId hint, uint8_t kind, PipeId events, uint32_t tag,
                              PeerId peer) {
    TaskEntry entry;
    entry.id = hint != 0 ? hint : next_id_.fetch_add(1);
    entry.kind = kind;
    entry.events = events;
    entry.peer = peer;
    entry.tag = tag;
    std::lock_guard lk(mu_);
    if (hint != 0 && rows_.contains(hint)) return 0;   // 客户端 hint 冲突：拒单
    rows_.emplace(entry.id, entry);
    return entry.id;
}

std::optional<TaskEntry> TaskTable::find(TaskId id) const {
    std::lock_guard lk(mu_);
    const auto it = rows_.find(id);
    if (it == rows_.end()) return std::nullopt;
    return it->second;
}

std::optional<TaskEntry> TaskTable::take(TaskId id) {
    std::lock_guard lk(mu_);
    const auto it = rows_.find(id);
    if (it == rows_.end()) return std::nullopt;
    TaskEntry entry = it->second;
    rows_.erase(it);
    return entry;
}

bool TaskTable::has(TaskId id) const {
    std::lock_guard lk(mu_);
    return rows_.contains(id);
}

void TaskTable::set_timer(TaskId id, TimerHandle handle) {
    std::lock_guard lk(mu_);
    const auto it = rows_.find(id);
    if (it != rows_.end()) it->second.th = handle;
}

std::vector<TaskEntry> TaskTable::take_all() {
    std::lock_guard lk(mu_);
    std::vector<TaskEntry> out;
    out.reserve(rows_.size());
    for (auto& [_, entry] : rows_) out.push_back(entry);
    rows_.clear();
    return out;
}

std::vector<TaskEntry> TaskTable::take_kind(uint8_t kind) {
    std::lock_guard lk(mu_);
    std::vector<TaskEntry> out;
    for (auto it = rows_.begin(); it != rows_.end();) {
        if (it->second.kind == kind) {
            out.push_back(it->second);
            it = rows_.erase(it);
        } else {
            ++it;
        }
    }
    return out;
}

bool TaskTable::has_kind(uint8_t kind) const {
    std::lock_guard lk(mu_);
    for (const auto& [id, entry] : rows_)
        if (entry.kind == kind) return true;
    return false;
}

size_t TaskTable::size() const {
    std::lock_guard lk(mu_);
    return rows_.size();
}

uint64_t TaskTable::late_drops() const { return late_.load(std::memory_order_relaxed); }

void TaskTable::note_late() { late_.fetch_add(1, std::memory_order_relaxed); }

// ===== 纯函数：语音前端 =====

std::expected<std::vector<uint8_t>, int32_t> normalize(std::span<const std::byte> pcm,
                                                      const VoiceMeta& meta,
                                                      const AudioFormat& target) {
    if (meta.channels == 0 || meta.sample_rate == 0 || target.sample_rate == 0 ||
        target.channels == 0 || target.bits_per_sample == 0)
        return std::unexpected(error_code(int32_t(AiErr::kEngine)));
    if (meta.bits_per_sample != 8 && meta.bits_per_sample != 16)
        return std::unexpected(error_code(int32_t(AiErr::kEngine)));
    if (target.bits_per_sample != 8 && target.bits_per_sample != 16)
        return std::unexpected(error_code(int32_t(AiErr::kEngine)));

    const size_t src_bytes_per_sample = meta.bits_per_sample / 8;
    const size_t src_frame_bytes = src_bytes_per_sample * meta.channels;
    if (src_frame_bytes == 0) return std::unexpected(error_code(int32_t(AiErr::kEngine)));
    const size_t frames = pcm.size() / src_frame_bytes;

    std::vector<int16_t> mono;
    mono.reserve(frames);
    for (size_t i = 0; i < frames; ++i) {
        const uint8_t* frame = reinterpret_cast<const uint8_t*>(pcm.data()) + i * src_frame_bytes;
        int32_t sum = 0;
        for (uint16_t ch = 0; ch < meta.channels; ++ch) {
            if (meta.bits_per_sample == 16)
                sum += read_i16(frame + ch * 2);
            else
                sum += (int32_t(frame[ch]) - 128) * 256;
        }
        mono.push_back(int16_t(sum / meta.channels));
    }

    std::vector<int16_t> resampled;
    if (meta.sample_rate == target.sample_rate) {
        resampled = std::move(mono);
    } else {
        const size_t out_frames =
            size_t(uint64_t(frames) * target.sample_rate / meta.sample_rate);
        resampled.reserve(out_frames);
        for (size_t i = 0; i < out_frames; ++i) {
            const double pos = double(i) * meta.sample_rate / target.sample_rate;
            const size_t i0 = size_t(pos);
            const size_t i1 = std::min(i0 + 1, frames == 0 ? 0 : frames - 1);
            const double frac = pos - double(i0);
            const double value = double(mono[i0]) * (1.0 - frac) + double(mono[i1]) * frac;
            resampled.push_back(int16_t(std::clamp(value, -32768.0, 32767.0)));
        }
    }

    std::vector<uint8_t> out;
    out.reserve(resampled.size() * target.channels * (target.bits_per_sample / 8));
    for (int16_t sample : resampled) {
        for (uint16_t ch = 0; ch < target.channels; ++ch) {
            if (target.bits_per_sample == 16)
                append_i16(out, sample);
            else
                out.push_back(uint8_t((sample >> 8) + 128));
        }
    }
    return out;
}

std::vector<uint8_t> enhance(std::span<const uint8_t> pcm) {
    return std::vector<uint8_t>(pcm.begin(), pcm.end());   // AEC/AGC/降噪桩位：一期恒等
}

bool seg_is_voiced(std::span<const uint8_t> pcm16) {
    if (pcm16.size() < 2) return false;
    const size_t samples = pcm16.size() / 2;
    int64_t sum = 0;
    for (size_t i = 0; i < samples; ++i) {
        const int32_t value = read_i16(pcm16.data() + i * 2);
        sum += value < 0 ? -int64_t(value) : int64_t(value);
    }
    return sum / int64_t(samples) > kVadEnergyThreshold;
}

uint32_t vad_step(SpeechState& state, std::span<const uint8_t> pcm16, bool is_final) {
    const uint32_t rate = state.spec.fmt.sample_rate ? state.spec.fmt.sample_rate : 16000;
    const uint32_t channels = state.spec.fmt.channels ? state.spec.fmt.channels : 1;
    const uint64_t block_ns =
        uint64_t(pcm16.size() / (2 * channels)) * 1'000'000'000ull / rate;

    if (state.spec.seg_mode == kSegUpstream) {
        if (!pcm16.empty() && state.seg_buf.size() + pcm16.size() > kSegMaxPcmBytes)
            return 3;   // 本拍不入缓冲：编排层切句并报 kTooLong
        state.seg_buf.insert(state.seg_buf.end(), pcm16.begin(), pcm16.end());
        if (!state.in_speech) {
            state.in_speech = true;
            if (is_final) {
                state.in_speech = false;
                state.silence_ns = 0;
                return 2;
            }
            return 1;
        }
        if (is_final) {
            state.in_speech = false;
            state.silence_ns = 0;
            return 2;
        }
        return 0;
    }

    const bool voiced = seg_is_voiced(pcm16);
    if (!state.in_speech && !voiced) return 0;   // 句前静音不入缓冲
    if (!pcm16.empty() && state.seg_buf.size() + pcm16.size() > kSegMaxPcmBytes)
        return 3;
    state.seg_buf.insert(state.seg_buf.end(), pcm16.begin(), pcm16.end());
    if (!state.in_speech) {
        state.in_speech = true;
        state.silence_ns = 0;
        if (is_final) {
            state.in_speech = false;
            return 2;
        }
        return 1;
    }
    if (voiced) {
        state.silence_ns = 0;
        return 0;
    }
    state.silence_ns += block_ns;
    if (state.silence_ns >= kVadSilenceCutNs || is_final) {
        state.in_speech = false;
        state.silence_ns = 0;
        return 2;
    }
    return 0;
}

bool accept_sequence(SpeechState& state, uint64_t sequence) {
    if (sequence != state.expect_seq) {
        state.expect_seq = sequence + 1;
        state.seg_buf.clear();
        state.in_speech = false;
        state.silence_ns = 0;
        state.began = false;
        ++state.lost;
        return false;
    }
    state.expect_seq = sequence + 1;
    return true;
}

// ===== 纯函数：LLM 适配 =====

std::expected<std::string, int32_t> encode_llm_request(const LlmRequest& request, uint8_t dialect) {
    const std::string_view messages = trim_view(request.messages);
    const std::string_view options =
        request.options.empty() ? std::string_view("{}") : trim_view(request.options);
    if (!is_json_envelope(messages) || !is_json_envelope(options))
        return std::unexpected(error_code(int32_t(AiErr::kBadStream)));
    (void)dialect;   // 一期只有 OpenAI 形；多方言 = 新增一个纯函数分支（契约不变）
    std::string body;
    body.reserve(messages.size() + options.size() + 64);
    body += "{\"messages\":";
    body += messages;
    body += ",\"stream\":true,\"options\":";
    body += options;
    body += "}";
    return body;
}

std::string decode_llm_usage(std::string_view payload) {
    const size_t at = payload.find("\"usage\"");
    if (at == std::string_view::npos) return {};
    const size_t colon = payload.find(':', at);
    if (colon == std::string_view::npos) return {};
    size_t pos = colon + 1;
    while (pos < payload.size() && (payload[pos] == ' ' || payload[pos] == '\t')) ++pos;
    if (pos >= payload.size() || payload[pos] != '{') return {};
    const size_t begin = pos;
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (; pos < payload.size(); ++pos) {
        const char c = payload[pos];
        if (in_string) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') in_string = false;
            continue;
        }
        if (c == '"') in_string = true;
        else if (c == '{') ++depth;
        else if (c == '}') {
            if (--depth == 0) return std::string(payload.substr(begin, pos - begin + 1));
        }
    }
    return {};
}

std::expected<std::vector<LlmDelta>, int32_t> decode_llm_chunk(LlmParseState& state,
                                                              std::string_view chunk) {
    if (state.done) return std::vector<LlmDelta>{};
    state.acc.append(chunk);
    std::vector<LlmDelta> deltas;

    for (;;) {
        const size_t newline = state.acc.find('\n');
        if (newline == std::string::npos) break;
        std::string line = state.acc.substr(0, newline);
        state.acc.erase(0, newline + 1);
        std::string_view view = trim_view(line);
        if (view.empty() || view.front() == ':') continue;
        if (!view.starts_with("data:")) continue;   // SSE event/id 行不产增量
        view.remove_prefix(5);
        view = trim_view(view);
        if (view == "[DONE]") {
            state.done = true;
            state.acc.clear();
            break;
        }
        if (view.empty()) continue;
        if (!is_json_envelope(view))
            return std::unexpected(error_code(int32_t(AiErr::kBadStream)));
        if (const std::string usage = decode_llm_usage(view); !usage.empty())
            state.usage = usage;
        const size_t content_at = view.find("\"content\"");
        if (content_at == std::string_view::npos) continue;   // usage / finish 行：无增量
        auto text = extract_json_string(view, "content");
        if (!text) return std::unexpected(text.error());
        deltas.push_back(LlmDelta{0, std::move(*text), 0});
        ++state.deltas;
    }
    return deltas;
}

// ===== 纯函数：TTS 出块 / 事件构造 =====

std::vector<std::byte> pack_tts_block(uint32_t route, VoiceMeta meta,
                                      std::span<const std::byte> pcm) {
    VoiceBlockHeader header{};
    header.peer = route;
    header.meta = meta;
    header.pcm_len = uint32_t(pcm.size());
    std::vector<std::byte> block(sizeof(header) + pcm.size());
    std::memcpy(block.data(), &header, sizeof(header));
    if (!pcm.empty())
        std::memcpy(block.data() + sizeof(header), pcm.data(), pcm.size());
    return block;
}

std::expected<std::vector<std::byte>, int32_t> convert_pcm(std::span<const std::byte> pcm,
                                                           const AudioFormat& from,
                                                           const AudioFormat& to) {
    if (from.sample_rate == 0 || from.channels == 0 || from.bits_per_sample == 0 ||
        to.sample_rate == 0 || to.channels == 0 || to.bits_per_sample == 0)
        return std::unexpected(error_code(int32_t(AiErr::kEngine)));
    const VoiceMeta meta{from.sample_rate, from.channels, from.bits_per_sample, 0, 0};
    auto normalized = normalize(pcm, meta, to);
    if (!normalized) return std::unexpected(normalized.error());
    std::vector<std::byte> out(normalized->size());
    if (!out.empty()) std::memcpy(out.data(), normalized->data(), out.size());
    return out;
}

std::vector<std::vector<std::byte>> chunk_pcm(std::span<const std::byte> pcm,
                                              const AudioFormat& fmt) {
    std::vector<std::vector<std::byte>> blocks;
    if (pcm.empty()) return blocks;
    if ((fmt.bits_per_sample != 8 && fmt.bits_per_sample != 16) || fmt.channels == 0)
        return blocks;
    const size_t frame_bytes = size_t(fmt.bits_per_sample / 8) * fmt.channels;
    const size_t period_bytes = size_t(fmt.period_frames) * frame_bytes;
    if (period_bytes == 0 || period_bytes >= pcm.size()) {
        blocks.emplace_back(pcm.begin(), pcm.end());
        return blocks;
    }
    for (size_t offset = 0; offset < pcm.size(); offset += period_bytes) {
        const size_t len = std::min(period_bytes, pcm.size() - offset);
        blocks.emplace_back(pcm.begin() + offset, pcm.begin() + offset + len);
    }
    return blocks;
}

Event make_seg_event(TaskId task, uint32_t seg_seq, EventType type, PipeId pipe, uint64_t now_ns) {
    Event ev{};
    ev.type = type;
    ev.source = 0;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = SpeechSeg{task, seg_seq, now_ns};
    ev.def = type == kTypeSpeechBegin ? &kTypeSpeechBegin : &kTypeSpeechEnd;
    return ev;
}

Event to_event(const AsrResult& result, PipeId pipe, uint64_t now_ns) {
    Event ev{};
    ev.type = kTypeAsrFinal;
    ev.source = 0;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    AsrResult copy = result;
    copy.t_ns = now_ns;
    ev.payload = std::move(copy);
    ev.def = &kTypeAsrFinal;
    return ev;
}

Event make_cancel_event(TaskId task, PipeId pipe, uint64_t now_ns) {
    Event ev{};
    ev.type = kTypeAiCancelDone;
    ev.source = 0;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = task;
    ev.def = &kTypeAiCancelDone;
    return ev;
}

Event make_llm_done_event(TaskId task, int32_t status, std::string usage, PipeId pipe,
                          uint64_t now_ns) {
    Event ev{};
    ev.type = kTypeLlmDone;
    ev.source = 0;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = LlmDone{task, status, std::move(usage), now_ns};
    ev.def = &kTypeLlmDone;
    return ev;
}

Event make_ai_error_event(TaskId task, int32_t err, std::string what, PipeId pipe,
                          uint64_t now_ns) {
    Event ev{};
    ev.type = kTypeAiError;
    ev.source = 0;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = AiErrorInfo{task, err, std::move(what), now_ns};
    ev.def = &kTypeAiError;
    return ev;
}

namespace {

Event make_task_event(EventType type, const EventDef& def, TaskId task, PipeId pipe,
                      uint64_t now_ns) {
    Event ev{};
    ev.type = type;
    ev.source = 0;
    ev.pipe = pipe;
    ev.ts_ns = now_ns;
    ev.payload = task;
    ev.def = &def;
    return ev;
}

Event make_internal(EventType type, const EventDef& def, PipeId pipe, std::any payload) {
    Event ev{};
    ev.type = type;
    ev.source = 0;
    ev.pipe = pipe;
    ev.ts_ns = clock_ns();
    ev.payload = std::move(payload);
    ev.def = &def;
    return ev;
}

}  // namespace

// ===== 资源聚合体 =====

// 同引擎 FIFO 闸门：票号在提交点发放，线程按票号依次进引擎（防推理交错且保序）。
struct EngineGate {
    std::mutex mu;
    std::condition_variable cv;
    uint64_t next_ticket = 0;
    uint64_t serving = 0;

    uint64_t take() {
        std::lock_guard lk(mu);
        return next_ticket++;
    }
    void acquire(uint64_t ticket) {
        std::unique_lock lk(mu);
        cv.wait(lk, [this, ticket] { return ticket == serving; });
    }
    void release() {
        {
            std::lock_guard lk(mu);
            ++serving;
        }
        cv.notify_all();
    }
};

void deliver(Ai&, PeerId target_peer, PipeId event_pipe, const Event&);   // 本地事件 / 远程 notify

class Ai {
public:
    Ai(Dispatcher& dispatcher, Timer& timer_, Ipc& ipc_, AiDeps deps_)
        : inbox(disp::open_pipe(dispatcher, [this](const Event& ev) { on_ai_event(*this, ev); })),
          d(dispatcher), timer(timer_), ipc(ipc_), deps(std::move(deps_)) {
        if (deps.llm) llm_conn = deps.llm->open(inbox);
    }

    Ai(Dispatcher& dispatcher, Timer& timer_, Ipc& ipc_, std::unique_ptr<ClientState> state)
        : d(dispatcher), timer(timer_), ipc(ipc_), client(std::move(state)) {
        client->d = &d;
        client->ipc = &ipc;
        inbox = disp::open_pipe(d, [this](const Event& ev) { on_client_event(*client, ev); });
        client->inbox = inbox;
    }

    ~Ai() {
        shutdown();
        wait_runs();
        deps.asr.reset();   // 代跑归零后才拆引擎：在飞任务不再可能解引用
        deps.tts.reset();
        if (inbox != kNoPipe) disp::close_pipe(d, inbox);
    }

    bool stopped() const { return !live.load(std::memory_order_acquire); }

    void shutdown() {
        if (!live.exchange(false, std::memory_order_acq_rel)) return;
        if (client) {
            client_shutdown(*client);
            return;
        }
        rpc_ready.store(false, std::memory_order_release);
        const uint64_t now = clock_ns();
        for (TaskEntry& entry : tasks.take_all()) {
            if (entry.th) tmr::cancel(timer, entry.th);
            if (entry.kind == kTaskLlm)
                deliver(*this, entry.peer, entry.events,
                        make_llm_done_event(entry.id, int32_t(AiErr::kBroken), "", entry.events,
                                            now));
            else
                deliver(*this, entry.peer, entry.events,
                        make_ai_error_event(entry.id, int32_t(AiErr::kBroken), "stopped",
                                            entry.events, now));
        }
        if (deps.llm && llm_conn) deps.llm->close(llm_conn);
        llm_conn = 0;
        {
            std::lock_guard lk(streams_mu);
            streams.clear();
        }
        {
            std::lock_guard lk(llm_mu);
            llm_parses.clear();
        }
    }

    void begin_run() {
        std::lock_guard lk(pool_mu);
        ++pool_runs;
    }

    void end_run() {
        std::lock_guard lk(pool_mu);
        --pool_runs;
        pool_cv.notify_all();
    }
    void wait_runs() {
        std::unique_lock lk(pool_mu);
        pool_cv.wait_for(lk, std::chrono::seconds(2), [this] { return pool_runs == 0; });
    }

    void erase_stream_by_task(TaskId task) {
        std::lock_guard lk(streams_mu);
        for (auto it = streams.begin(); it != streams.end();) {
            if (it->second.task == task) it = streams.erase(it);
            else ++it;
        }
    }

    void erase_parse(TaskId task) {
        std::lock_guard lk(llm_mu);
        llm_parses.erase(task);
    }

    PipeId      inbox = kNoPipe;
    Dispatcher& d;
    Timer&      timer;
    Ipc&        ipc;
    AiDeps      deps;
    std::unique_ptr<ClientState> client;   // 非空 = 客户端半边
    std::atomic<bool> live{true};
    std::atomic<bool> rpc_ready{false};
    TaskTable   tasks;

    std::mutex streams_mu;
    std::map<uint32_t, SpeechState> streams;

    std::mutex llm_mu;
    std::map<TaskId, LlmParseState> llm_parses;

    std::mutex asr_mu;      // 同引擎串行（防推理交错）
    std::mutex tts_mu;
    EngineGate asr_gate;
    EngineGate tts_gate;
    uint64_t   llm_conn = 0;
    std::atomic<uint64_t> write_drops{0};
    std::atomic<uint64_t> notify_encode_drops{0};
    std::atomic<uint64_t> data_drops{0};
    std::mutex pool_mu;
    std::condition_variable pool_cv;
    int pool_runs = 0;
};

void AiDeleter::operator()(Ai* p) const { delete p; }

ClientState* client_of(Ai& ai) { return ai.client.get(); }

AiPtr make_client_ai(Dispatcher& d, Timer& t, Ipc& ipc, std::unique_ptr<ClientState> state) {
    return AiPtr(new Ai(d, t, ipc, std::move(state)));
}

void deliver(Ai& ai, PeerId target_peer, PipeId event_pipe, const Event& ev) {
    if (target_peer == 0) {
        disp::post(ai.d, ev);
        return;
    }
    Event out = ev;
    out.pipe = event_pipe;
    const auto body = encode_event_envelope(out);
    if (!body) {
        ai.notify_encode_drops.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    IpcMessage message{};
    message.body = *body;
    ipc::notify(ai.ipc, target_peer, std::move(message));
}

namespace {

namespace {

struct GateGuard {
    EngineGate* gate = nullptr;
    GateGuard(EngineGate* target, uint64_t ticket) : gate(target) {
        if (gate) gate->acquire(ticket);
    }
    ~GateGuard() {
        if (gate) gate->release();
    }
};

}  // namespace

void run_asr(Ai& ai, TaskId task, uint32_t seg_seq, uint64_t ticket,
             std::vector<uint8_t> pcm, AudioFormat fmt) {
    GateGuard guard{ai.deps.asr ? &ai.asr_gate : nullptr, ticket};
    if (!ai.tasks.has(task)) return;   // 排队期间被取消：不再白烧一次推理
    AsrRunDone done{task, seg_seq, 0, {}, 0.0f};
    if (!ai.deps.asr) {
        done.err = int32_t(AiErr::kEngine);
    } else {
        auto decoded = ai.deps.asr->decode(
            std::span<const std::byte>(reinterpret_cast<const std::byte*>(pcm.data()), pcm.size()),
            fmt);
        if (!decoded) {
            done.err = decoded.error();
        } else {
            done.text = std::move(decoded->text);
            done.confidence = decoded->confidence;
        }
    }
    disp::post(ai.d, make_internal(kTypeAsrRunDone, kTypeAsrRunDone, ai.inbox, done));
}

void write_tts_chunks(Ai& ai, const TtsSpec& spec, const AudioFormat& native_format,
                      const TtsBlock& block, uint32_t& next_sequence, int32_t& error) {
    auto converted = convert_pcm(block.pcm, native_format, spec.fmt);
    if (!converted) {
        error = converted.error();
        return;
    }
    const auto chunks = chunk_pcm(*converted, spec.fmt);
    for (size_t i = 0; i < chunks.size(); ++i) {
        VoiceMeta meta{};
        meta.sample_rate = spec.fmt.sample_rate;
        meta.channels = spec.fmt.channels;
        meta.bits_per_sample = spec.fmt.bits_per_sample;
        meta.sequence = next_sequence++;
        meta.is_final = (block.is_final && i + 1 == chunks.size()) ? 1 : 0;
        std::vector<std::byte> packed = pack_tts_block(spec.route, meta, chunks[i]);
        if (ai.deps.data_peer == 0 || !ipc::write_data(ai.ipc, ai.deps.data_peer, packed))
            ai.write_drops.fetch_add(1, std::memory_order_relaxed);
    }
}

void run_tts(Ai& ai, TaskId task, uint64_t ticket, std::string text, TtsSpec spec) {
    GateGuard guard{ai.deps.tts ? &ai.tts_gate : nullptr, ticket};
    if (!ai.tasks.has(task)) return;   // 排队期间被取消：不再白烧一次合成
    int32_t error = 0;
    if (!ai.deps.tts) {
        error = int32_t(AiErr::kEngine);
    } else {
        const AudioFormat native_format = ai.deps.tts->format();
        uint32_t next_sequence = 0;
        auto emit = [&](TtsBlock&& block) -> bool {
            if (!ai.tasks.has(task)) return false;
            write_tts_chunks(ai, spec, native_format, block, next_sequence, error);
            return error == 0 && ai.tasks.has(task);
        };
        auto result = ai.deps.tts->synthesize(text, spec, emit);
        if (error == 0 && !result) error = result.error();
    }
    disp::post(ai.d, make_internal(kTypeTtsRunDone, kTypeTtsRunDone, ai.inbox,
                                   TtsRunDone{task, error}));
}

void submit_asr_segment(Ai& ai, TaskId task, uint32_t seg_seq, std::vector<uint8_t> pcm,
                        AudioFormat fmt) {
    const uint64_t ticket = ai.asr_gate.take();
    ai.begin_run();
    disp::submit(ai.d, Task{[&ai, task, seg_seq, ticket, pcm = std::move(pcm),
                             fmt]() mutable {
                                run_asr(ai, task, seg_seq, ticket, std::move(pcm), fmt);
                                ai.end_run();
                            }});
}

void cut_segment(Ai& ai, SpeechState& state, uint64_t now_ns) {
    if (!state.began)
        deliver(ai, state.peer, state.events,
                make_seg_event(state.task, state.next_seg, kTypeSpeechBegin, state.events,
                               now_ns));
    deliver(ai, state.peer, state.events,
            make_seg_event(state.task, state.next_seg, kTypeSpeechEnd, state.events, now_ns));
    state.began = false;
    const uint32_t seg_seq = state.next_seg++;
    ++state.segments;
    std::vector<uint8_t> pcm = std::move(state.seg_buf);
    state.seg_buf.clear();
    state.in_speech = false;
    if (!pcm.empty())
        submit_asr_segment(ai, state.task, seg_seq, std::move(pcm), kModelAudioFormat);
}

bool try_consume_audio(Ai& ai, uint32_t src, const VoiceMeta& meta,
                       std::span<const std::byte> pcm) {
    const uint64_t now = clock_ns();

    std::lock_guard lk(ai.streams_mu);
    const auto it = ai.streams.find(src);
    if (it == ai.streams.end()) return false;
    SpeechState& state = it->second;
    ++state.blocks;

    if (!accept_sequence(state, meta.sequence)) {
        deliver(ai, state.peer, state.events,
                make_ai_error_event(state.task, int32_t(AiErr::kLost), "input sequence lost",
                                    state.events, now));
        return true;
    }

    auto normalized = normalize(pcm, meta, kModelAudioFormat);
    if (!normalized) {
        deliver(ai, state.peer, state.events,
                make_ai_error_event(state.task, normalized.error(), "normalize failed",
                                    state.events, now));
        state.seg_buf.clear();
        return true;
    }
    const std::vector<uint8_t> enhanced = enhance(*normalized);
    const uint32_t transition = vad_step(state, enhanced, meta.is_final != 0);
    if (transition == 1) {
        deliver(ai, state.peer, state.events,
                make_seg_event(state.task, state.next_seg, kTypeSpeechBegin, state.events,
                               now));
        state.began = true;
    }
    if (transition == 3)
        deliver(ai, state.peer, state.events,
                make_ai_error_event(state.task, int32_t(AiErr::kTooLong), "segment overflow",
                                    state.events, now));
    if (transition == 2 || transition == 3) cut_segment(ai, state, now);
    return true;
}

void on_audio_feed(Ai& ai, const Event& ev) {
    const auto& feed = std::any_cast<const AudioFeed&>(ev.payload);
    try_consume_audio(ai, feed.src, feed.meta, feed.pcm);
}

struct VoiceFrame {
    uint32_t src;
    VoiceMeta meta;
    std::span<const std::byte> pcm;
};

std::expected<VoiceFrame, int32_t> parse_voice_block(const DataBlockView& view) {
    const size_t header_size = sizeof(VoiceBlockHeader);
    if (view.len < header_size) return std::unexpected(int32_t(AiErr::kBadStream));
    VoiceBlockHeader header{};
    std::memcpy(&header, view.data, header_size);
    const size_t payload_len = view.len - header_size;
    if (header.pcm_len != payload_len || payload_len == 0)
        return std::unexpected(int32_t(AiErr::kBadStream));
    const auto* pcm = static_cast<const std::byte*>(view.data) + header_size;
    return VoiceFrame{header.peer, header.meta,
                      std::span<const std::byte>(pcm, payload_len)};
}

void on_ipc_data(Ai& ai, const Event& ev) {
    const auto& view = std::any_cast<const DataBlockView&>(ev.payload);
    DataBlockView copy = view;
    bool consumed = false;
    if (const auto frame = parse_voice_block(copy))
        consumed = try_consume_audio(ai, frame->src, frame->meta, frame->pcm);
    if (!consumed) ai.data_drops.fetch_add(1, std::memory_order_relaxed);
    ipc::release(ai.ipc, copy);
}

void on_ipc_data_lost(Ai& ai) {
    const uint64_t now = clock_ns();
    std::lock_guard lk(ai.streams_mu);
    for (auto& [src, state] : ai.streams) {
        (void)src;
        if (state.seg_buf.empty() && !state.in_speech) continue;
        state.seg_buf.clear();
        state.in_speech = false;
        state.silence_ns = 0;
        state.began = false;
        ++state.lost;
        deliver(ai, state.peer, state.events,
                make_ai_error_event(state.task, int32_t(AiErr::kLost), "data plane lost",
                                    state.events, now));
    }
}

void on_asr_run_done(Ai& ai, const Event& ev) {
    const auto& done = std::any_cast<const AsrRunDone&>(ev.payload);
    const auto entry = ai.tasks.find(done.task);
    if (!entry) {
        ai.tasks.note_late();
        return;
    }
    if (done.err != 0) {
        ai.tasks.take(done.task);
        ai.erase_stream_by_task(done.task);
        deliver(ai, entry->peer, entry->events,
                make_ai_error_event(done.task, done.err, "asr failed", entry->events,
                                    clock_ns()));
        return;
    }
    AsrResult result{done.task, done.seg_seq, done.text, done.confidence, clock_ns()};
    deliver(ai, entry->peer, entry->events, to_event(result, entry->events, result.t_ns));
}

void on_tts_run_done(Ai& ai, const Event& ev) {
    const auto& done = std::any_cast<const TtsRunDone&>(ev.payload);
    const auto entry = ai.tasks.take(done.task);
    if (!entry) {
        ai.tasks.note_late();
        return;
    }
    if (done.err != 0) {
        deliver(ai, entry->peer, entry->events,
                make_ai_error_event(done.task, done.err, "tts failed", entry->events,
                                    clock_ns()));
        return;
    }
    deliver(ai, entry->peer, entry->events,
            make_task_event(kTypeTtsDone, kTypeTtsDone, done.task, entry->events, clock_ns()));
}

struct LlmChunk {
    std::vector<LlmDelta> deltas;
    std::string           usage;
    bool                  done = false;
    int32_t               err = 0;
};

std::optional<TaskEntry> find_active_llm_task(Ai& ai) {
    std::lock_guard lk(ai.llm_mu);
    for (const auto& [id, state] : ai.llm_parses) {
        (void)state;
        if (auto entry = ai.tasks.find(id)) return entry;
    }
    return std::nullopt;
}

LlmChunk parse_llm_chunk(Ai& ai, TaskId task, std::string_view text) {
    LlmChunk chunk;
    std::lock_guard lk(ai.llm_mu);
    LlmParseState& state = ai.llm_parses[task];
    auto parsed = decode_llm_chunk(state, text);
    if (!parsed) {
        chunk.err = parsed.error();
        return chunk;
    }
    chunk.deltas = std::move(*parsed);
    chunk.done = state.done;
    chunk.usage = state.usage;
    return chunk;
}

void emit_llm_deltas(Ai& ai, const TaskEntry& entry, const std::vector<LlmDelta>& deltas) {
    for (const LlmDelta& source : deltas) {
        const uint64_t now = clock_ns();
        LlmDelta delta = source;
        delta.task = entry.id;
        delta.t_ns = now;
        deliver(ai, entry.peer, entry.events,
                Event{kTypeLlmDelta, 0, entry.events, now, std::move(delta), &kTypeLlmDelta});
    }
}

void finish_llm_task(Ai& ai, TaskId task, int32_t status, std::string usage) {
    const auto taken = ai.tasks.take(task);
    ai.erase_parse(task);
    if (!taken) {
        ai.tasks.note_late();
        return;
    }
    if (taken->th) tmr::cancel(ai.timer, taken->th);
    deliver(ai, taken->peer, taken->events,
            make_llm_done_event(task, status, std::move(usage), taken->events, clock_ns()));
}

void on_llm_text(Ai& ai, const Event& ev) {
    const auto& text = std::any_cast<const LlmText&>(ev.payload);
    const auto entry = find_active_llm_task(ai);
    if (!entry) {
        ai.tasks.note_late();
        return;
    }

    const LlmChunk chunk = parse_llm_chunk(ai, entry->id, text.text);
    if (chunk.err != 0) {
        finish_llm_task(ai, entry->id, chunk.err, "");
        return;
    }

    if (!chunk.deltas.empty() && entry->th) {
        tmr::cancel(ai.timer, entry->th);
        ai.tasks.set_timer(entry->id, 0);
    }
    emit_llm_deltas(ai, *entry, chunk.deltas);
    if (chunk.done)
        finish_llm_task(ai, entry->id, int32_t(AiErr::kOk), chunk.usage);
}

void on_llm_down(Ai& ai) {
    for (TaskEntry& entry : ai.tasks.take_kind(kTaskLlm)) {
        if (entry.th) tmr::cancel(ai.timer, entry.th);
        ai.erase_parse(entry.id);
        deliver(ai, entry.peer, entry.events,
                make_llm_done_event(entry.id, int32_t(AiErr::kBroken), "", entry.events,
                                    clock_ns()));
    }
}

void on_llm_fst_timer(Ai& ai, TaskId task) {
    const auto entry = ai.tasks.take(task);
    if (!entry) {
        ai.tasks.note_late();
        return;
    }
    ai.erase_parse(task);
    deliver(ai, entry->peer, entry->events,
            make_llm_done_event(task, int32_t(AiErr::kTimeout), "", entry->events, clock_ns()));
}

void start_failure(Ai& ai, PeerId peer, PipeId pipe, TaskId task, int32_t err,
                   const char* what) {
    if (peer != 0) return;   // RPC 调用方由响应 ok=false 统一回错，避免双报
    deliver(ai, 0, pipe, make_ai_error_event(task, err, what, pipe, clock_ns()));
}

TaskId start_asr(Ai& ai, const AsrSpec& spec, PipeId event_pipe, PeerId remote_peer,
                 TaskId hint = 0) {
    return with(live(ai), [&]() -> TaskId {
        if (!ai.deps.asr) {
            start_failure(ai, remote_peer, event_pipe, hint, int32_t(AiErr::kEngine),
                          "asr unavailable");
            return 0;
        }
        const TaskId task = ai.tasks.add_with_id(hint, kTaskAsr, event_pipe, spec.src,
                                                 remote_peer);
        if (task == 0) {           // hint 冲突：不登记流
            start_failure(ai, remote_peer, event_pipe, hint, int32_t(AiErr::kRejected),
                          "task hint busy");
            return 0;
        }
        bool inserted = false;
        {
            std::lock_guard lk(ai.streams_mu);
            if (!ai.streams.contains(spec.src)) {
                SpeechState state;
                state.task = task;
                state.spec = spec;
                state.events = event_pipe;
                state.peer = remote_peer;
                inserted = ai.streams.emplace(spec.src, std::move(state)).second;
            }
        }
        if (!inserted) {          // 并发同 src：后来者回滚账本，保持一 src 一单
            ai.tasks.take(task);
            start_failure(ai, remote_peer, event_pipe, task, int32_t(AiErr::kRejected),
                          "src busy");
            return 0;
        }
        return task;
    });
}

TaskId start_llm(Ai& ai, const LlmRequest& request, PipeId event_pipe, PeerId remote_peer,
                 uint64_t timeout_ns, TaskId hint = 0) {
    return with(live(ai), [&]() -> TaskId {
        if (!ai.deps.llm || ai.llm_conn == 0) {
            start_failure(ai, remote_peer, event_pipe, hint, int32_t(AiErr::kEngine),
                          "llm unavailable");
            return 0;
        }
        // 单发约束：一期只允许一个在飞 LLM；后来者拒绝，先到者不受影响。
        if (ai.tasks.has_kind(kTaskLlm)) {
            start_failure(ai, remote_peer, event_pipe, hint, int32_t(AiErr::kRejected),
                          "llm busy");
            return 0;
        }
        auto encoded = encode_llm_request(request, ai.deps.dialect);
        if (!encoded) {
            start_failure(ai, remote_peer, event_pipe, hint, encoded.error(), "encode failed");
            return 0;
        }
        const TaskId task = ai.tasks.add_with_id(hint, kTaskLlm, event_pipe, 0, remote_peer);
        if (task == 0) {
            start_failure(ai, remote_peer, event_pipe, hint, int32_t(AiErr::kRejected),
                          "task hint busy");
            return 0;
        }
        {
            std::lock_guard lk(ai.llm_mu);
            ai.llm_parses[task] = LlmParseState{};
        }
        // 先挂超时再发：mock/快速对端可能在 send_text 内就回流首增量。
        if (timeout_ns != 0) {
            const TimerHandle handle = tmr::after(
                ai.timer, timeout_ns,
                Event{kTypeLlmFstTimer, 0, ai.inbox, clock_ns(), task, &kTypeLlmFstTimer});
            ai.tasks.set_timer(task, handle);
        }
        if (!ai.deps.llm->send_text(ai.llm_conn, *encoded)) {
            if (const auto entry = ai.tasks.take(task); entry && entry->th)
                tmr::cancel(ai.timer, entry->th);
            ai.erase_parse(task);
            start_failure(ai, remote_peer, event_pipe, task, int32_t(AiErr::kBroken),
                          "send failed");
            return 0;
        }
        return task;
    });
}

TaskId start_tts(Ai& ai, const TtsSpec& spec, std::string_view text, PipeId event_pipe,
                 PeerId remote_peer, TaskId hint = 0) {
    return with(live(ai), [&]() -> TaskId {
        if (!ai.deps.tts) {
            start_failure(ai, remote_peer, event_pipe, hint, int32_t(AiErr::kEngine),
                          "tts unavailable");
            return 0;
        }
        const TaskId task = ai.tasks.add_with_id(hint, kTaskTts, event_pipe, spec.route,
                                                 remote_peer);
        if (task == 0) {
            start_failure(ai, remote_peer, event_pipe, hint, int32_t(AiErr::kRejected),
                          "task hint busy");
            return 0;
        }
        deliver(ai, remote_peer, event_pipe,
                make_task_event(kTypeTtsBegin, kTypeTtsBegin, task, event_pipe, clock_ns()));
        std::string unit(text);
        const uint64_t ticket = ai.tts_gate.take();
        ai.begin_run();
        disp::submit(ai.d, Task{[&ai, task, ticket, unit = std::move(unit), spec]() mutable {
                                    run_tts(ai, task, ticket, std::move(unit), spec);
                                    ai.end_run();
                                }});
        return task;
    });
}

void respond_rpc(Ai& ai, const IpcMessageView& request, std::string response_body) {
    IpcMessage response{};
    response.body = std::move(response_body);
    ipc::respond(ai.ipc, request.from, request.head.request_id, std::move(response), 0);
}

struct RpcOutcome {
    bool succeeded = false;
    TaskId task = 0;
};

RpcOutcome dispatch_rpc_call(Ai& ai, const RpcCall& call, PeerId requester) {
    switch (call.op) {
        case RpcOp::kAsrOpen: {
            const TaskId task = start_asr(ai, call.asr, call.events, requester, call.hint);
            return {task != 0, task};
        }
        case RpcOp::kLlm: {
            const TaskId task =
                start_llm(ai, call.llm, call.events, requester, call.timeout_ns, call.hint);
            return {task != 0, task};
        }
        case RpcOp::kTts: {
            const TaskId task =
                start_tts(ai, call.tts, call.text, call.events, requester, call.hint);
            return {task != 0, task};
        }
        case RpcOp::kCancel:
            return {cancel(ai, call.task), 0};
    }
    return {};
}

void on_rpc(Ai& ai, const Event& ev) {
    const auto& request = std::any_cast<const IpcMessageView&>(ev.payload);
    if (!ai.rpc_ready.load(std::memory_order_acquire)) {
        respond_rpc(ai, request, encode_rpc_fail());
        return;
    }
    const auto call = parse_rpc_call(request.body);
    if (!call) {
        respond_rpc(ai, request, encode_rpc_fail());
        return;
    }
    const RpcOutcome outcome = dispatch_rpc_call(ai, *call, request.from);
    respond_rpc(ai, request,
                outcome.succeeded ? encode_rpc_ok(outcome.task) : encode_rpc_fail());
}

}  // namespace

void on_ai_event(Ai& ai, const Event& ev) {
    with(ev, {
        {kTypeIpcRequest,   [&](const Event& e) { on_rpc(ai, e); }},
        {kTypeIpcDataReady, [&](const Event& e) { on_ipc_data(ai, e); }},
        {kTypeIpcDataLost,  [&](const Event&) { on_ipc_data_lost(ai); }},
        {kTypeAiAudioFeed,  [&](const Event& e) { on_audio_feed(ai, e); }},
        {kTypeAsrRunDone,   [&](const Event& e) { on_asr_run_done(ai, e); }},
        {kTypeTtsRunDone,   [&](const Event& e) { on_tts_run_done(ai, e); }},
        {kTypeAiLlmText,    [&](const Event& e) { on_llm_text(ai, e); }},
        {kTypeAiLlmDown,    [&](const Event&) { on_llm_down(ai); }},
        {kTypeLlmFstTimer,  [&](const Event& e) {
             on_llm_fst_timer(ai, std::any_cast<TaskId>(e.payload));
         }},
    });
}

// ===== 门面 =====

AiPtr create(Dispatcher& d, Timer& t, Ipc& ipc, AiDeps deps) {
    return AiPtr(new Ai(d, t, ipc, std::move(deps)));
}

void serve(Ai& ai, PeerId peer) {
    if (peer != 0) ai.deps.data_peer = peer;
    ai.rpc_ready.store(true, std::memory_order_release);
}

void stop(Ai& ai) { ai.shutdown(); }

AiPtr open_client(Dispatcher& d, Timer& t, Ipc& ipc, PipeId app_events) {
    auto state = std::make_unique<ClientState>();
    state->app_events = app_events;
    // 客户端任务号在服务端自增号段之外，再掺一个随机前缀避免多客户端撞号。
    const uint64_t prefix = uint64_t(std::random_device{}()) << 16;
    state->next_task.store((1ull << 63) | prefix | 1ull, std::memory_order_relaxed);
    return make_client_ai(d, t, ipc, std::move(state));
}

void bind_hub(Ai& ai, PeerId hub) {
    if (ClientState* c = client_of(ai)) c->hub.store(hub, std::memory_order_release);
}

bool is_client(Ai& ai) { return client_of(ai) != nullptr; }

TaskId asr_open(Ai& ai, const AsrSpec& spec, PipeId events) {
    if (client_of(ai)) {
        const TaskId task = client_next_task(ai);
        if (task == 0) return 0;
        return client_send(ai, RpcOp::kAsrOpen, task, events,
                           encode_asr_open_request(spec, events, task), 30'000'000'000ull)
                   ? task
                   : 0;
    }
    return start_asr(ai, spec, events, 0);
}

TaskId llm_request(Ai& ai, const LlmRequest& request, PipeId events, uint64_t timeout_ns) {
    if (client_of(ai)) {
        const TaskId task = client_next_task(ai);
        if (task == 0) return 0;
        return client_send(ai, RpcOp::kLlm, task, events,
                           encode_llm_request_call(request, events, timeout_ns, task),
                           timeout_ns ? timeout_ns + 2'000'000'000ull : 30'000'000'000ull)
                   ? task
                   : 0;
    }
    return start_llm(ai, request, events, 0, timeout_ns);
}

TaskId synthesize(Ai& ai, const TtsSpec& spec, std::string_view text, PipeId events) {
    if (client_of(ai)) {
        const TaskId task = client_next_task(ai);
        if (task == 0) return 0;
        return client_send(ai, RpcOp::kTts, task, events,
                           encode_tts_request(spec, text, events, task), 30'000'000'000ull)
                   ? task
                   : 0;
    }
    return start_tts(ai, spec, text, events, 0);
}

bool cancel(Ai& ai, TaskId task) {
    if (client_of(ai)) return client_cancel(ai, task);
    return with(live(ai), [&]() -> bool {
        const auto entry = ai.tasks.take(task);
        if (!entry) return false;
        if (entry->th) tmr::cancel(ai.timer, entry->th);
        if (entry->kind == kTaskAsr) ai.erase_stream_by_task(task);
        if (entry->kind == kTaskLlm) ai.erase_parse(task);
        deliver(ai, entry->peer, entry->events,
                make_cancel_event(task, entry->events, clock_ns()));
        return true;
    });
}

// ===== 白盒观测口 =====

std::optional<SpeechInfo> speech_info(Ai& ai, uint32_t src) {
    std::lock_guard lk(ai.streams_mu);
    const auto it = ai.streams.find(src);
    if (it == ai.streams.end()) return std::nullopt;
    const SpeechState& s = it->second;
    return SpeechInfo{s.task, s.next_seg, s.expect_seq, s.in_speech, s.seg_buf.size(),
                      s.blocks, s.segments, s.lost};
}

size_t stream_count(Ai& ai) {
    std::lock_guard lk(ai.streams_mu);
    return ai.streams.size();
}

size_t task_count(Ai& ai) { return ai.tasks.size(); }

uint64_t late_drops(Ai& ai) { return ai.tasks.late_drops(); }

uint64_t tts_write_drops(Ai& ai) { return ai.write_drops.load(std::memory_order_relaxed); }

uint64_t notify_drops(Ai& ai) {
    return ai.notify_encode_drops.load(std::memory_order_relaxed);
}

uint64_t data_drops(Ai& ai) { return ai.data_drops.load(std::memory_order_relaxed); }

PipeId inbox(Ai& ai) { return ai.inbox; }

void feed_audio(Ai& ai, uint32_t src, const VoiceMeta& meta, std::span<const std::byte> pcm) {
    AudioFeed feed;
    feed.src = src;
    feed.meta = meta;
    feed.pcm.assign(pcm.begin(), pcm.end());
    disp::post(ai.d, make_internal(kTypeAiAudioFeed, kTypeAiAudioFeed, ai.inbox,
                                   std::move(feed)));
}

}  // namespace ai
