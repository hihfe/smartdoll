// ===== dlg.cc：biz-dialog 实现 =====
// 资源聚合体 Dialog + 内脏自由函数：纯函数（拼句/拼 messages）与编排（状态机、换封、打断）。
// 所有会话状态在对话管道消费线程内串行裁决（门面 begin/end 用同一把锁排队）。
// 数据面换封：入站带 hub 角色标签（relay.h），出站由对话进程打目标角色标签；
// 无标签的入站块按负载形状兜底识别（进程内测试用）。
#include "dlg_internal.h"
#include "log.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "relay.h"
#include "trace.h"
#include "with.h"

namespace dlg {

namespace {

using json = nlohmann::json;

constexpr std::string_view kFallbackSay = "我有点没听清，再说一次好吗？";

// ===== 一轮的计时点（ASR→LLM→TTS→播放） =====
struct TurnTiming {
    uint32_t turn = 0;
    uint64_t speech_begin = 0;
    uint64_t speech_end = 0;
    uint64_t asr_final = 0;
    uint64_t llm_first = 0;
    uint64_t llm_done = 0;
    uint64_t tts_req = 0;
    uint64_t tts_begin = 0;
    uint64_t tts_pcm = 0;
    uint64_t tts_done = 0;
    bool     has_llm_first = false;
    bool     has_tts_req = false;
    bool     has_tts_begin = false;
    bool     has_tts_pcm = false;
};

// ===== 会话档案（纯数据，不带方法） =====
struct DialogSession {
    SessionId   id = 0;
    DialogSpec  spec;
    Route       route;
    uint8_t     state = kDlgIdle;
    uint32_t    turn_seq = 0;
    TaskId      asr = 0;
    TaskId      llm = 0;
    uint32_t    asr_src = 0;
    bool        asr_ready = false;
    std::set<TaskId> tts;
    SentenceState sentence;
    std::string heard;
    std::string reply;
    std::deque<Turn> history;
    TimerHandle idle = 0;
    TimerHandle watch = 0;
    uint32_t    mic_seq = 0;
    bool        turn_active = false;
    bool        llm_done = false;
    uint64_t    asr_guard_until = 0;   // TTS 结束后的回声保护窗
    TurnTiming  timing;
};

DialogSession* find_by_id(Dialog&, SessionId);
DialogSession* find_by_task(Dialog&, TaskId);
void end_internal(Dialog&, SessionId, int32_t);
SessionId begin_locked(Dialog&, const Route&);   // 调用方已持 g.mu

}  // namespace

// ===== 纯函数 =====

size_t codepoints(std::string_view text) {
    size_t count = 0;
    for (unsigned char c : text)
        if ((c & 0xC0) != 0x80) ++count;
    return count;
}

namespace {

bool is_sentence_end(char c) {
    switch (c) {
        case L'\n': return true;
        case '.': case '!': case '?': case ';': return true;
        default: return false;
    }
}

bool is_cjk_sentence_end(std::string_view text, size_t at) {
    const auto* p = reinterpret_cast<const unsigned char*>(text.data() + at);
    // 。= E3 80 82 / ！= EF BC 81 / ？= EF BC 9F / ；= EF BC 9B
    if (p[0] == 0xE3 && at + 2 < text.size() && p[1] == 0x80 && p[2] == 0x82) return true;
    if (p[0] == 0xEF && at + 2 < text.size() && p[1] == 0xBC &&
        (p[2] == 0x81 || p[2] == 0x9F || p[2] == 0x9B))
        return true;
    return false;
}

size_t cut_at_codepoints(std::string_view text, size_t limit) {
    size_t seen = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xC0) == 0x80) continue;
        if (seen == limit) return i;
        ++seen;
    }
    return text.size();
}

}  // namespace

std::optional<std::string> next_sentence(SentenceState& state, std::string_view delta,
                                         uint32_t max_chars) {
    state.acc.append(delta);
    if (state.acc.empty()) return std::nullopt;
    for (size_t i = 0; i < state.acc.size(); ++i) {
        const bool ascii = is_sentence_end(state.acc[i]);
        const bool cjk = is_cjk_sentence_end(state.acc, i);
        if (!ascii && !cjk) continue;
        const size_t end = cjk ? i + 3 : i + 1;
        std::string sentence = state.acc.substr(0, end);
        state.acc.erase(0, end);
        return sentence;
    }
    if (max_chars != 0 && codepoints(state.acc) >= max_chars) {
        const size_t cut = cut_at_codepoints(state.acc, max_chars);
        std::string sentence = state.acc.substr(0, cut);
        state.acc.erase(0, cut);
        return sentence;
    }
    return std::nullopt;
}

std::optional<std::string> flush_sentence(SentenceState& state) {
    if (state.acc.empty()) return std::nullopt;
    std::string tail = std::move(state.acc);
    state.acc.clear();
    return tail;
}

std::string build_messages(const DialogSpec& spec, const std::deque<Turn>& history,
                           std::string_view heard) {
    json messages = json::array();
    if (!spec.system.empty()) {
        messages.push_back({{"role", "system"}, {"content", spec.system}});
    } else if (!spec.persona.empty()) {
        messages.push_back({{"role", "system"}, {"content", "你是" + spec.persona + "。"}});
    }
    for (const Turn& turn : history) {
        if (!turn.heard.empty())
            messages.push_back({{"role", "user"}, {"content", turn.heard}});
        if (!turn.reply.empty())
            messages.push_back({{"role", "assistant"}, {"content", turn.reply}});
    }
    messages.push_back({{"role", "user"}, {"content", std::string(heard)}});
    return messages.dump();
}

// ===== 资源聚合体（声明；方法体在编排函数之后，纯数据成员先立） =====

class Dialog {
public:
    Dialog(Dispatcher&, Timer&, Ipc&, DialogSpec, PipeId);
    ~Dialog();

    void shutdown();
    void on_event(const Event&);
    std::map<SessionId, DialogSession>& table() { return sessions; }

    PipeId      inbox = kNoPipe;
    PipeId      events = kNoPipe;
    Dispatcher& d;
    Timer&      timer;
    Ipc&        ipc;
    ai::Ai*     ai = nullptr;
    PeerId      hub = 0;
    bool        tag_out = true;
    DialogSpec  spec;
    std::map<SessionId, DialogSession> sessions;
    SessionId   next_id = 1;
    TaskId      kws = 0;          // 常驻唤醒流任务（0 = 未开）
    bool        kws_ready = false;
    uint32_t    wake_seq = 0;     // 唤醒流块序号（KWS 不校验，仅占位）
    std::atomic<bool> live{true};
    std::mutex  mu;
    std::atomic<uint64_t> drops{0};
    std::atomic<uint64_t> forwarded{0};
    std::atomic<uint64_t> device_xruns{0};
    std::atomic<uint64_t> playback_acks{0};
};

namespace {

DialogSession* find_by_id(Dialog& g, SessionId id) {
    auto it = g.table().find(id);
    return it == g.table().end() ? nullptr : &it->second;
}

DialogSession* find_by_task(Dialog& g, TaskId task) {
    if (task == 0) return nullptr;
    for (auto& [id, s] : g.table()) {
        (void)id;
        if (s.asr == task || s.llm == task || s.tts.contains(task)) return &s;
    }
    return nullptr;
}

}  // namespace

// ===== 事件构造 / 投递 =====

namespace {

template <class T>
Event make_event(const EventDef& def, PipeId pipe, T payload) {
    Event ev{};
    ev.type = def;
    ev.source = 0;
    ev.pipe = pipe;
    ev.ts_ns = clock_ns();
    ev.payload = std::move(payload);
    ev.def = &def;
    return ev;
}

void emit(Dialog& g, Event ev) { disp::post(g.d, std::move(ev)); }

void emit_state(Dialog& g, const DialogSession& s) {
    emit(g, make_event(kTypeDlgState, g.events,
                       DlgStateInfo{s.id, s.state, s.turn_seq, clock_ns()}));
}

void emit_turn(Dialog& g, const Turn& turn) {
    emit(g, make_event(kTypeDlgTurnEnd, g.events, turn));
}

void emit_sentence(Dialog& g, const Sentence& sentence) {
    emit(g, make_event(kTypeDlgSentence, g.events, sentence));
}

void cancel_task(Dialog& g, TaskId& task) {
    if (task == 0 || g.ai == nullptr) return;
    ai::cancel(*g.ai, task);
    task = 0;
}

void disarm(Dialog& g, TimerHandle& handle) {
    if (handle != 0) tmr::cancel(g.timer, handle);
    handle = 0;
}

void arm_idle(Dialog& g, DialogSession& s) {
    disarm(g, s.idle);
    if (s.spec.idle_ns == 0) return;
    s.idle = tmr::after(g.timer, s.spec.idle_ns,
                        Event{kTypeDlgIdleTimer, 0, g.inbox, clock_ns(), s.id,
                              &kTypeDlgIdleTimer});
}

void arm_watch(Dialog& g, DialogSession& s) {
    disarm(g, s.watch);
    if (s.spec.watch_ns == 0) return;
    s.watch = tmr::after(g.timer, s.spec.watch_ns,
                         Event{kTypeDlgWatchTimer, 0, g.inbox, clock_ns(), s.id,
                               &kTypeDlgWatchTimer});
}

void set_state(Dialog& g, DialogSession& s, uint8_t state) {
    if (s.state == state) return;
    s.state = state;
    emit_state(g, s);
}

void archive_turn(Dialog& g, DialogSession& s, int32_t status) {
    if (!s.turn_active) return;
    Turn turn{};
    turn.session = s.id;
    turn.turn_seq = s.turn_seq++;
    turn.heard = s.heard;
    turn.reply = s.reply;
    turn.status = status;
    turn.t_ns = clock_ns();
    doll::log::markf("dlg", "turn_archived", "turn=%u status=%d heard=%zu reply=%zu",
                     turn.turn_seq, int(status), turn.heard.size(), turn.reply.size());
    if (doll::trace::enabled()) {
        const uint64_t now = doll::trace::now_ns();
        const uint64_t since = s.timing.asr_final ? s.timing.asr_final : s.timing.speech_begin;
        doll::trace::markf("dlg", "turn_archived", now, since,
                           "turn=%u status=%d heard=%zu reply=%zu", turn.turn_seq, status,
                           turn.heard.size(), turn.reply.size());
    }
    emit_turn(g, turn);
    if (!turn.heard.empty() || !turn.reply.empty()) {
        s.history.push_back(turn);
        while (s.history.size() > s.spec.max_history) s.history.pop_front();
    }
    s.turn_active = false;
    s.llm_done = false;
    s.heard.clear();
    s.reply.clear();
    s.sentence.acc.clear();
}

void to_listening(Dialog& g, DialogSession& s) {
    s.llm = 0;
    s.llm_done = false;
    set_state(g, s, kDlgListening);
    arm_idle(g, s);
}

bool write_to_hub(Dialog& g, std::span<const std::byte> payload) {
    if (g.hub == 0) {
        g.drops.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!ipc::write_data(g.ipc, g.hub, payload)) {
        g.drops.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    g.forwarded.fetch_add(1, std::memory_order_relaxed);
    return true;
}

std::vector<std::byte> tag_payload(Dialog& g, uint8_t role,
                                   std::span<const std::byte> payload) {
    if (!g.tag_out) return std::vector<std::byte>(payload.begin(), payload.end());
    return relay::tagged(role, payload);
}

// 上行：裸 PCM → [role=ai] + VoiceBlockHeader + PCM
std::vector<std::byte> asr_block(Dialog& g, DialogSession& s,
                                 std::span<const std::byte> pcm) {
    VoiceBlockHeader header{};
    header.peer = s.asr_src ? s.asr_src : 1;
    header.meta.sample_rate = s.route.fmt.sample_rate;
    header.meta.channels = s.route.fmt.channels;
    header.meta.bits_per_sample = s.route.fmt.bits_per_sample;
    header.meta.sequence = s.mic_seq;
    header.meta.is_final = 0;
    header.pcm_len = uint32_t(pcm.size());
    std::vector<std::byte> body(sizeof(header) + pcm.size());
    std::memcpy(body.data(), &header, sizeof header);
    if (!pcm.empty()) std::memcpy(body.data() + sizeof(header), pcm.data(), pcm.size());
    return tag_payload(g, relay::kRoleAi, body);
}

// 上行：空闲麦克风 → 唤醒流（src = wake_src，与 asr_src 分流）。
std::vector<std::byte> wake_block(Dialog& g, std::span<const std::byte> pcm) {
    VoiceBlockHeader header{};
    header.peer = g.spec.wake_src;
    header.meta.sample_rate = g.spec.wake_route.fmt.sample_rate;
    header.meta.channels = g.spec.wake_route.fmt.channels;
    header.meta.bits_per_sample = g.spec.wake_route.fmt.bits_per_sample;
    header.meta.sequence = g.wake_seq;
    header.meta.is_final = 0;
    header.pcm_len = uint32_t(pcm.size());
    std::vector<std::byte> body(sizeof(header) + pcm.size());
    std::memcpy(body.data(), &header, sizeof header);
    if (!pcm.empty()) std::memcpy(body.data() + sizeof(header), pcm.data(), pcm.size());
    return tag_payload(g, relay::kRoleAi, body);
}

bool looks_like_voice(std::span<const std::byte> payload) {
    if (payload.size() < sizeof(VoiceBlockHeader)) return false;
    VoiceBlockHeader header{};
    std::memcpy(&header, payload.data(), sizeof header);
    if (header.pcm_len != payload.size() - sizeof(header)) return false;
    return header.meta.sample_rate >= 8000 && header.meta.sample_rate <= 48000 &&
           (header.meta.channels == 1 || header.meta.channels == 2) &&
           (header.meta.bits_per_sample == 8 || header.meta.bits_per_sample == 16);
}

void speak_fallback(Dialog& g, DialogSession& s);

bool speak(Dialog& g, DialogSession& s, std::string sentence, bool last) {
    if (g.ai == nullptr || sentence.empty()) return false;
    if (!s.timing.has_tts_req) {
        s.timing.has_tts_req = true;
        s.timing.tts_req = doll::trace::now_ns();
        const uint64_t since =
            s.timing.llm_first ? s.timing.llm_first : s.timing.asr_final;
        doll::trace::markf("dlg", "tts_request", s.timing.tts_req, since,
                           "turn=%u chars=%zu", s.timing.turn, codepoints(sentence));
    }
    emit_sentence(g, Sentence{s.id, s.llm, sentence, last});
    TtsSpec spec{};
    spec.route = s.route.kind == kRouteTerminal ? s.route.terminal
                                                : (s.route.spk ? s.route.spk : 1);
    spec.fmt = s.route.fmt;
    if (spec.fmt.period_frames == 0) spec.fmt.period_frames = 1600;
    const TaskId task = ai::synthesize(*g.ai, spec, sentence, g.inbox);
    if (task == 0) return false;
    s.tts.insert(task);
    set_state(g, s, kDlgSpeaking);
    arm_watch(g, s);
    return true;
}

void speak_fallback(Dialog& g, DialogSession& s) {
    (void)speak(g, s, std::string(kFallbackSay), true);
}

void tts_failure(Dialog& g, DialogSession& s, TaskId failed) {
    s.tts.erase(failed);
    for (TaskId task : s.tts) cancel_task(g, task);
    s.tts.clear();
    disarm(g, s.watch);
    cancel_task(g, s.llm);
    archive_turn(g, s, int32_t(DlgErr::kTtsFail));
    to_listening(g, s);
}

void begin_turn(Dialog& g, DialogSession& s, std::string heard) {
    s.heard = std::move(heard);
    s.timing.turn = s.turn_seq;
    s.timing.asr_final = doll::trace::now_ns();
    if (doll::trace::enabled()) {
        const uint64_t since =
            s.timing.speech_end ? s.timing.speech_end : s.timing.speech_begin;
        doll::trace::markf("dlg", "asr_final", s.timing.asr_final, since,
                           "turn=%u heard=%zu", s.timing.turn, s.heard.size());
    }
    s.reply.clear();
    s.sentence.acc.clear();
    s.turn_active = true;
    s.llm_done = false;
    disarm(g, s.idle);
    set_state(g, s, kDlgThinking);

    const std::string messages = build_messages(s.spec, s.history, s.heard);
    const TaskId task = ai::llm_request(*g.ai, LlmRequest{messages, "{}"}, g.inbox,
                                        s.spec.llm_first_ns);
    if (task == 0) {
        speak_fallback(g, s);
        archive_turn(g, s, int32_t(DlgErr::kLlmFail));
        if (s.tts.empty()) to_listening(g, s);
        else { s.llm_done = true; set_state(g, s, kDlgSpeaking); }
        return;
    }
    s.llm = task;
}

void barge_in(Dialog& g, DialogSession& s) {
    if (!s.spec.barge_in) return;
    if (s.state != kDlgThinking && s.state != kDlgSpeaking) return;
    archive_turn(g, s, int32_t(DlgErr::kInterrupted));
    cancel_task(g, s.llm);
    for (TaskId task : s.tts) cancel_task(g, task);
    s.tts.clear();
    disarm(g, s.watch);
    to_listening(g, s);
}

// ===== 编排：收件分流 =====

void on_data_block(Dialog& g, const Event& ev) {
    auto view = std::any_cast<DataBlockView>(ev.payload);
    const std::span<const std::byte> raw(static_cast<const std::byte*>(view.data), view.len);
    uint8_t role = 0;
    std::span<const std::byte> payload = raw;
    const bool tagged = relay::split(role, payload);
    if (!tagged) payload = raw;

    const bool ai_block = tagged ? role == relay::kRoleAi : looks_like_voice(payload);
    if (ai_block && payload.size() >= sizeof(VoiceBlockHeader)) {
        VoiceBlockHeader header{};
        std::memcpy(&header, payload.data(), sizeof header);
        const size_t expected = sizeof(header) + header.pcm_len;
        if (expected == payload.size()) {
            // v1 本地路单扬声器：多会话共享 05 播放；按 route.spk 分流留待多设备阶段。
            const auto pcm = payload.subspan(sizeof(header));
            if (doll::trace::enabled()) {
                for (auto& [id, session] : g.sessions) {
                    (void)id;
                    if (!session.timing.has_tts_begin || session.timing.has_tts_pcm) continue;
                    session.timing.has_tts_pcm = true;
                    session.timing.tts_pcm = doll::trace::now_ns();
                    const double asr_to_pcm =
                        session.timing.asr_final
                            ? double(session.timing.tts_pcm - session.timing.asr_final) / 1e6
                            : -1.0;
                    doll::trace::markf("dlg", "tts_first_pcm", session.timing.tts_pcm,
                                       session.timing.tts_begin,
                                       "turn=%u bytes=%zu asr_to_pcm=%.1fms",
                                       session.timing.turn, pcm.size(), asr_to_pcm);
                    break;
                }
            }
            const auto out = tag_payload(g, relay::kRoleStio, pcm);
            write_to_hub(g, out);
        }
    } else {
        // 空闲（无会话）且唤醒已开：麦克风转 KWS；有会话：转 ASR（未建流则丢弃）。
        if (g.sessions.empty() && g.kws != 0) {
            const auto out = wake_block(g, payload);
            if (write_to_hub(g, out)) ++g.wake_seq;
        } else {
            for (auto& [id, session] : g.sessions) {
                (void)id;
                if (!session.asr_ready || session.asr == 0) continue;
                const auto out = asr_block(g, session, payload);
                if (write_to_hub(g, out)) ++session.mic_seq;   // 写成功才推进 seq，丢拍不造跳号
            }
        }
    }
    ipc::release(g.ipc, view);
}

void on_asr_open_ack(Dialog& g, const Event& ev) {
    const TaskId task = std::any_cast<TaskId>(ev.payload);
    if (task == g.kws) {
        g.kws_ready = true;
        return;
    }
    DialogSession* s = find_by_task(g, task);
    if (s != nullptr && s->asr == task) {
        s->asr_ready = true;
        // 建流完成才起空闲钟：真机模型加载慢（可达分钟级）不应被判空闲超时。
        arm_idle(g, *s);
    }
}

void on_wake_hit(Dialog& g, const Event& ev) {
    const auto& hit = std::any_cast<const WakeHit&>(ev.payload);
    if (!g.kws_ready || !g.sessions.empty()) return;   // 会话内不再唤醒
    const SessionId id = begin_locked(g, g.spec.wake_route);
    if (id != 0 && doll::trace::enabled())
        doll::trace::markf("dlg", "wake_hit", doll::trace::now_ns(), hit.t_ns,
                           "keyword=%s score=%.3f", hit.keyword.c_str(), hit.score);
}

void on_asr_final(Dialog& g, const Event& ev) {
    const auto& result = std::any_cast<const AsrResult&>(ev.payload);
    DialogSession* s = find_by_task(g, result.task);
    if (s == nullptr || s->asr != result.task) return;
    if (clock_ns() < s->asr_guard_until) return;
    if (result.text.empty()) return;
    if (s->state == kDlgSpeaking || s->state == kDlgThinking) {
        if (!s->spec.barge_in) return;
        barge_in(g, *s);
    }
    begin_turn(g, *s, result.text);
}

void on_llm_delta(Dialog& g, const Event& ev) {
    const auto& delta = std::any_cast<const LlmDelta&>(ev.payload);
    DialogSession* s = find_by_task(g, delta.task);
    if (s == nullptr || s->llm != delta.task) return;
    if (!s->timing.has_llm_first) {
        s->timing.has_llm_first = true;
        s->timing.llm_first = doll::trace::now_ns();
        doll::trace::markf("dlg", "llm_first", s->timing.llm_first, s->timing.asr_final,
                           "turn=%u", s->timing.turn);
    }
    s->reply += delta.text;
    auto sentence = next_sentence(s->sentence, delta.text, s->spec.sentence_max);
    while (sentence) {
        if (!speak(g, *s, std::move(*sentence), false)) {
            tts_failure(g, *s, 0);
            return;
        }
        sentence = next_sentence(s->sentence, {}, s->spec.sentence_max);
    }
}

void on_llm_done(Dialog& g, const Event& ev) {
    const auto& done = std::any_cast<const LlmDone&>(ev.payload);
    DialogSession* s = find_by_task(g, done.task);
    if (s == nullptr || s->llm != done.task) return;
    s->llm = 0;
    s->llm_done = true;
    s->timing.llm_done = doll::trace::now_ns();
    if (doll::trace::enabled()) {
        const uint64_t since =
            s->timing.has_llm_first ? s->timing.llm_first : s->timing.asr_final;
        doll::trace::markf("dlg", "llm_done", s->timing.llm_done, since,
                           "turn=%u reply=%zu", s->timing.turn, s->reply.size());
    }

    if (auto tail = flush_sentence(s->sentence)) {
        if (!speak(g, *s, std::move(*tail), true)) {
            tts_failure(g, *s, 0);
            return;
        }
    }

    const int32_t status = done.status == int32_t(AiErr::kOk) ? int32_t(DlgErr::kOk)
                                                             : int32_t(DlgErr::kLlmFail);
    if (status != int32_t(DlgErr::kOk) && s->reply.empty()) speak_fallback(g, *s);
    archive_turn(g, *s, status);
    if (s->tts.empty()) to_listening(g, *s);
    else set_state(g, *s, kDlgSpeaking);
}

void on_tts_begin(Dialog& g, const Event& ev) {
    DialogSession* s = find_by_task(g, std::any_cast<TaskId>(ev.payload));
    if (s == nullptr) return;
    if (!s->timing.has_tts_begin) {
        s->timing.has_tts_begin = true;
        s->timing.tts_begin = doll::trace::now_ns();
        doll::trace::markf("dlg", "tts_begin", s->timing.tts_begin, s->timing.tts_req,
                           "turn=%u", s->timing.turn);
    }
    disarm(g, s->watch);
    set_state(g, *s, kDlgSpeaking);
}

void on_tts_done(Dialog& g, const Event& ev) {
    const TaskId task = std::any_cast<TaskId>(ev.payload);
    DialogSession* s = find_by_task(g, task);
    if (s == nullptr) return;
    s->tts.erase(task);
    if (!s->tts.empty()) return;
    s->timing.tts_done = doll::trace::now_ns();
    s->asr_guard_until = s->spec.barge_in ? 0 : clock_ns() + 500'000'000ull;
    if (doll::trace::enabled()) {
        const uint64_t since =
            s->timing.has_tts_pcm ? s->timing.tts_pcm : s->timing.tts_begin;
        const uint64_t speech =
            s->timing.speech_end ? s->timing.speech_end : s->timing.speech_begin;
        const double asr_to_audio =
            s->timing.asr_final ? double(s->timing.tts_done - s->timing.asr_final) / 1e6 : -1.0;
        const double speech_to_audio =
            speech ? double(s->timing.tts_done - speech) / 1e6 : -1.0;
        doll::trace::markf("dlg", "tts_done", s->timing.tts_done, since,
                           "turn=%u asr_to_audio=%.1fms speech_to_audio=%.1fms",
                           s->timing.turn, asr_to_audio, speech_to_audio);
    }
    if (s->llm != 0) set_state(g, *s, kDlgThinking);
    else to_listening(g, *s);
}

void on_ai_error(Dialog& g, const Event& ev) {
    const auto& error = std::any_cast<const AiErrorInfo&>(ev.payload);
    if (error.task == 0) return;   // 建单失败：门面返回 0 的路径已处置
    if (g.kws != 0 && error.task == g.kws) {   // 唤醒流故障：关唤醒，保留显式会话能力
        g.kws = 0;
        g.kws_ready = false;
        doll::log::markf("dlg", "wake_disabled", "task=%llu err=%d",
                         (unsigned long long)error.task, int(error.err));
        return;
    }
    for (auto& [id, s] : g.sessions) {
        (void)id;
        if (s.asr == error.task) {
            archive_turn(g, s, int32_t(DlgErr::kAsrFail));
            to_listening(g, s);
            return;
        }
        if (s.llm == error.task) {
            s.llm = 0;
            s.llm_done = true;
            if (s.reply.empty()) speak_fallback(g, s);
            archive_turn(g, s, int32_t(DlgErr::kLlmFail));
            if (s.tts.empty()) to_listening(g, s);
            else set_state(g, s, kDlgSpeaking);
            return;
        }
        if (s.tts.contains(error.task)) {
            tts_failure(g, s, error.task);
            return;
        }
    }
}

void on_speech_begin(Dialog& g, const Event& ev) {
    const auto& seg = std::any_cast<const SpeechSeg&>(ev.payload);
    DialogSession* s = find_by_task(g, seg.task);
    if (s == nullptr) return;
    if (clock_ns() < s->asr_guard_until) return;
    if (s->state == kDlgThinking || s->state == kDlgSpeaking) {
        if (!s->spec.barge_in) return;
        barge_in(g, *s);
    } else {
        disarm(g, s->idle);
    }
    s->timing = TurnTiming{};
    s->timing.turn = s->turn_seq;
    s->timing.speech_begin = doll::trace::now_ns();
    doll::trace::markf("dlg", "speech_begin", s->timing.speech_begin, 0, "turn=%u",
                       s->timing.turn);
}

void on_speech_end(Dialog& g, const Event& ev) {
    const auto& seg = std::any_cast<const SpeechSeg&>(ev.payload);
    DialogSession* s = find_by_task(g, seg.task);
    if (s == nullptr) return;
    s->timing.speech_end = doll::trace::now_ns();
    doll::trace::markf("dlg", "speech_end", s->timing.speech_end, s->timing.speech_begin,
                       "turn=%u", s->timing.turn);
    if (s->state == kDlgListening) arm_idle(g, *s);
}

void on_idle(Dialog& g, SessionId id) {
    if (!g.sessions.contains(id)) return;
    end_internal(g, id, int32_t(DlgErr::kOk));
}

void on_watch(Dialog& g, SessionId id) {
    auto it = g.sessions.find(id);
    if (it == g.sessions.end()) return;
    DialogSession& s = it->second;
    if (s.state != kDlgSpeaking || s.tts.empty()) return;
    for (TaskId task : s.tts) cancel_task(g, task);
    s.tts.clear();
    cancel_task(g, s.llm);
    archive_turn(g, s, int32_t(DlgErr::kTtsFail));
    to_listening(g, s);
}

void on_peer_down(Dialog& g);

void on_control_notify(Dialog& g, const Event& ev) {
    const auto& view = std::any_cast<const IpcMessageView&>(ev.payload);
    const json parsed = json::parse(view.body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return;
    const auto op = parsed.find("op");
    if (op == parsed.end() || !op->is_string()) return;
    const std::string name = op->get<std::string>();
    if (name == "peer_down") {
        on_peer_down(g);
        return;
    }
    if (name == "device_event") {
        const auto kind = parsed.find("ev");
        if (kind == parsed.end() || !kind->is_number_integer()) return;
        if (kind->get<int>() == 411) g.playback_acks.fetch_add(1, std::memory_order_relaxed);
        else if (kind->get<int>() == 412) g.device_xruns.fetch_add(1, std::memory_order_relaxed);
    }
}

void on_peer_down(Dialog& g) {
    for (auto& [id, s] : g.sessions) {
        (void)id;
        archive_turn(g, s, int32_t(DlgErr::kRouteDown));
        cancel_task(g, s.asr);
        cancel_task(g, s.llm);
        for (TaskId task : s.tts) cancel_task(g, task);
        s.tts.clear();
        disarm(g, s.idle);
        disarm(g, s.watch);
        s.state = kDlgIdle;
        emit_state(g, s);
    }
    g.sessions.clear();
}

}  // namespace

Dialog::Dialog(Dispatcher& dispatcher, Timer& timer_, Ipc& ipc_, DialogSpec spec_, PipeId events_)
    : events(events_), d(dispatcher), timer(timer_), ipc(ipc_), spec(std::move(spec_)) {
    inbox = disp::open_pipe(d, [this](const Event& ev) { on_event(ev); });
}

Dialog::~Dialog() {
    shutdown();
    if (inbox != kNoPipe) disp::close_pipe(d, inbox);
}

void Dialog::shutdown() {
    if (!live.exchange(false, std::memory_order_acq_rel)) return;
    std::lock_guard lk(mu);
    cancel_task(*this, kws);
    kws_ready = false;
    for (auto& [id, s] : sessions) {
        (void)id;
        if (s.turn_active) archive_turn(*this, s, int32_t(DlgErr::kBroken));
        cancel_task(*this, s.asr);
        cancel_task(*this, s.llm);
        for (TaskId task : s.tts) cancel_task(*this, task);
        s.tts.clear();
        disarm(*this, s.idle);
        disarm(*this, s.watch);
    }
    sessions.clear();
}

void Dialog::on_event(const Event& ev) {
    std::lock_guard lk(mu);
    if (!live.load(std::memory_order_acquire)) return;
    with(ev, {
        {kTypeIpcDataReady,       [&](const Event& e) { on_data_block(*this, e); }},
        {kTypeIpcNotify,          [&](const Event& e) { on_control_notify(*this, e); }},
        {kTypeIpcBroken,          [&](const Event&) { on_peer_down(*this); }},
        {kTypeSpeechBegin,        [&](const Event& e) { on_speech_begin(*this, e); }},
        {kTypeSpeechEnd,          [&](const Event& e) { on_speech_end(*this, e); }},
        {kTypeAiOpenAck,          [&](const Event& e) { on_asr_open_ack(*this, e); }},
        {kTypeWakeHit,            [&](const Event& e) { on_wake_hit(*this, e); }},
        {kTypeAsrFinal,           [&](const Event& e) { on_asr_final(*this, e); }},
        {kTypeLlmDelta,           [&](const Event& e) { on_llm_delta(*this, e); }},
        {kTypeLlmDone,            [&](const Event& e) { on_llm_done(*this, e); }},
        {kTypeTtsBegin,           [&](const Event& e) { on_tts_begin(*this, e); }},
        {kTypeTtsDone,            [&](const Event& e) { on_tts_done(*this, e); }},
        {kTypeAiError,            [&](const Event& e) { on_ai_error(*this, e); }},
        {kTypeAiDead,             [&](const Event&) { on_peer_down(*this); }},
        {kTypeAiCancelDone,       [&](const Event&) {}},
        {kTypeDlgIdleTimer,       [&](const Event& e) {
             on_idle(*this, std::any_cast<SessionId>(e.payload));
         }},
        {kTypeDlgWatchTimer,      [&](const Event& e) {
             on_watch(*this, std::any_cast<SessionId>(e.payload));
         }},
    });
}

namespace {

void end_internal(Dialog& g, SessionId id, int32_t why) {
    DialogSession* s = find_by_id(g, id);
    if (s == nullptr) return;
    archive_turn(g, *s, why);
    cancel_task(g, s->asr);
    cancel_task(g, s->llm);
    for (TaskId task : s->tts) cancel_task(g, task);
    s->tts.clear();
    disarm(g, s->idle);
    disarm(g, s->watch);
    s->state = kDlgIdle;
    emit_state(g, *s);
    g.table().erase(id);
}

}  // namespace

void DialogDeleter::operator()(Dialog* p) const { delete p; }

// ===== 门面 =====

DialogPtr create(Dispatcher& d, Timer& t, Ipc& ipc, const DialogSpec& spec, PipeId events) {
    DialogSpec normalized = spec;
    if (normalized.llm_first_ns == 0) normalized.llm_first_ns = 20'000'000'000ull;
    if (normalized.idle_ns == 0) normalized.idle_ns = 60'000'000'000ull;
    if (normalized.watch_ns == 0) normalized.watch_ns = 5'000'000'000ull;
    if (normalized.sentence_max == 0) normalized.sentence_max = 60;
    if (normalized.max_history == 0) normalized.max_history = 8;
    return DialogPtr(new Dialog(d, t, ipc, std::move(normalized), events));
}

DialogPtr create(Dispatcher& d, Timer& t, Ipc& ipc, ai::Ai& ai, const DialogSpec& spec,
                 PipeId events) {
    DialogPtr dialog = create(d, t, ipc, spec, events);
    bind_ai(*dialog, ai);
    return dialog;
}

void bind_ai(Dialog& g, ai::Ai& ai) { g.ai = &ai; }

void bind_hub(Dialog& g, PeerId hub) { g.hub = hub; }

PipeId inbox(Dialog& g) { return g.inbox; }

namespace {

uint32_t pick_asr_src(const Dialog& g, uint32_t base, SessionId id) {
    const auto used = [&](uint32_t value) {
        if (g.spec.wake_src != 0 && value == g.spec.wake_src) return true;
        for (const auto& [other, s] : g.sessions) {
            (void)other;
            if (s.asr_src == value) return true;
        }
        return false;
    };
    uint32_t candidate = base ? base : 1;
    if (!used(candidate)) return candidate;
    candidate = 1000u + uint32_t(id & 0x7fffffff);
    while (used(candidate)) candidate += 1000u;
    return candidate;
}

SessionId begin_locked(Dialog& g, const Route& route) {
    if (!g.live.load(std::memory_order_acquire) || g.ai == nullptr) return 0;

    DialogSession s;
    s.id = g.next_id++;
    s.spec = g.spec;
    s.route = route;
    s.state = kDlgListening;
    g.sessions.emplace(s.id, s);

    DialogSession& stored = g.sessions.at(s.id);
    stored.asr_src = pick_asr_src(g, route.mic, s.id);
    const AsrSpec asr_spec{stored.asr_src, route.fmt, kSegVad, "zh"};
    stored.asr_ready = !ai::is_client(*g.ai);   // 进程内本体建流是同步的；桩等 502
    stored.asr = ai::asr_open(*g.ai, asr_spec, g.inbox);
    if (stored.asr == 0) {
        stored.state = kDlgIdle;
        emit_state(g, stored);
        g.sessions.erase(s.id);
        return 0;
    }
    emit_state(g, stored);
    // 桩模式等 502 建流回执再起空闲钟（真机模型加载慢，就绪前不计空闲）；
    // 进程内本体建流是同步的，直接起钟。
    if (stored.asr_ready) arm_idle(g, stored);
    return s.id;
}

}  // namespace

SessionId begin(Dialog& g, const Route& route) {
    std::lock_guard lk(g.mu);
    return begin_locked(g, route);
}

bool start_wake(Dialog& g) {
    std::lock_guard lk(g.mu);
    if (!g.live.load(std::memory_order_acquire) || g.ai == nullptr || g.spec.wake_src == 0)
        return false;
    if (g.kws != 0) return true;

    KwsSpec spec{};
    spec.src = g.spec.wake_src;
    spec.fmt = g.spec.wake_route.fmt;
    spec.keywords = g.spec.wake_keywords;
    spec.keywords_buf = g.spec.wake_keywords_buf;
    spec.threshold = g.spec.wake_threshold;
    spec.score = g.spec.wake_score;
    spec.cooldown_ms = g.spec.wake_cooldown_ms;
    g.kws = ai::kws_open(*g.ai, spec, g.inbox);
    if (!ai::is_client(*g.ai)) g.kws_ready = true;   // 进程内本体同步建流
    return g.kws != 0;
}

void end(Dialog& g, SessionId id, int32_t why) {
    std::lock_guard lk(g.mu);
    if (!g.live.load(std::memory_order_acquire)) return;
    end_internal(g, id, why);
}

void stop(Dialog& g) { g.shutdown(); }

// ===== 白盒观测 =====

std::optional<DialogInfo> info(Dialog& g, SessionId id) {
    std::lock_guard lk(g.mu);
    DialogSession* s = find_by_id(g, id);
    if (s == nullptr) return std::nullopt;
    return DialogInfo{s->state, s->turn_seq, s->history.size(), s->asr, s->llm, s->tts.size(),
                      s->turn_active, s->asr_ready, s->asr_src, g.kws, g.kws_ready};
}

bool wake_ready(Dialog& g) {
    std::lock_guard lk(g.mu);
    return g.kws != 0 && g.kws_ready;
}

bool busy(Dialog& g) {
    std::lock_guard lk(g.mu);
    for (const auto& [id, s] : g.sessions) {
        (void)id;
        if (s.state == kDlgThinking || s.state == kDlgSpeaking || !s.tts.empty()) return true;
    }
    return false;
}

size_t session_count(Dialog& g) {
    std::lock_guard lk(g.mu);
    return g.sessions.size();
}

uint64_t data_drops(Dialog& g) { return g.drops.load(std::memory_order_relaxed); }

uint64_t blocks_forwarded(Dialog& g) { return g.forwarded.load(std::memory_order_relaxed); }

uint64_t device_events(Dialog& g) { return g.device_xruns.load(std::memory_order_relaxed); }

uint64_t playback_acks(Dialog& g) { return g.playback_acks.load(std::memory_order_relaxed); }

void set_tag_out(Dialog& g, bool enabled) { g.tag_out = enabled; }

}  // namespace dlg
