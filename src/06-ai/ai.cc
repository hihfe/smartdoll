// 06 AI 域实现：语音前端归一化/切句、LLM 报文组装与流解析、TTS 出块、任务账本与编排。
// 引擎全部经 ai.h 注入缝（一期 mock，真机 sherpa-onnx / 03 文本流后补）。
// 机械动作走 with（live / 分流表），业务住自由函数；类只做资源聚合体。
#include "ai_internal.h"
#include "log.h"

#include <algorithm>
#include <any>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <random>
#include <thread>
#include <utility>

#include <nlohmann/json.hpp>

#include "trace.h"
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

// UTF-8 解码：成功时 i 指向下一码点；非法序列返回 false 并至少前进 1 字节。
bool decode_utf8(std::string_view text, size_t& i, uint32_t& cp) {
    const size_t start = i;
    const auto byte = [&](size_t at) { return static_cast<unsigned char>(text[at]); };
    const unsigned char lead = byte(i);
    if (lead < 0x80) {
        cp = lead;
        ++i;
        return true;
    }
    int extra = 0;
    uint32_t min = 0;
    if ((lead & 0xE0) == 0xC0) {
        cp = lead & 0x1F;
        extra = 1;
        min = 0x80;
    } else if ((lead & 0xF0) == 0xE0) {
        cp = lead & 0x0F;
        extra = 2;
        min = 0x800;
    } else if ((lead & 0xF8) == 0xF0) {
        cp = lead & 0x07;
        extra = 3;
        min = 0x10000;
    } else {
        i = start + 1;
        return false;
    }
    if (i + size_t(extra) >= text.size()) {
        i = text.size();
        return false;
    }
    for (int k = 1; k <= extra; ++k) {
        const unsigned char next = byte(i + size_t(k));
        if ((next & 0xC0) != 0x80) {
            i = start + size_t(k);
            return false;
        }
        cp = (cp << 6) | (next & 0x3F);
    }
    i = start + size_t(extra) + 1;
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        i = start + 1;
        return false;
    }
    return true;
}

bool is_tts_space(uint32_t cp) {
    return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == 0xA0 || cp == 0x3000;
}

// 只保留中文 TTS（VITS）能稳定处理的字符；emoji/符号会让 sherpa 直接合成失败。
bool is_tts_speakable(uint32_t cp) {
    if (cp >= 0x20 && cp <= 0x7E) return true;                     // ASCII 可打印
    if (cp >= 0x00C0 && cp <= 0x024F) return true;                  // 拉丁扩展
    if (cp >= 0x2000 && cp <= 0x206F) return true;                  // 通用标点
    if (cp >= 0x3000 && cp <= 0x303F) return true;                  // 中日韩标点
    if (cp >= 0x3040 && cp <= 0x30FF) return true;                  // 假名
    if (cp >= 0x3400 && cp <= 0x4DBF) return true;                  // CJK 扩展 A
    if (cp >= 0x4E00 && cp <= 0x9FFF) return true;                  // CJK 基本区
    if (cp >= 0xF900 && cp <= 0xFAFF) return true;                  // CJK 兼容
    if (cp >= 0xFF00 && cp <= 0xFFEF) return true;                  // 全角字符
    return false;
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

bool json_value_is_null(std::string_view obj, std::string_view key) {
    const std::string needle = "\"" + std::string(key) + "\"";
    const size_t at = obj.find(needle);
    if (at == std::string_view::npos) return false;
    size_t pos = obj.find(':', at + needle.size());
    if (pos == std::string_view::npos) return false;
    ++pos;
    while (pos < obj.size() && (obj[pos] == ' ' || obj[pos] == '\t')) ++pos;
    return obj.substr(pos, 4) == "null";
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

std::string sanitize_tts_text(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    bool pending_space = false;
    size_t i = 0;
    while (i < text.size()) {
        const size_t start = i;
        uint32_t cp = 0;
        if (!decode_utf8(text, i, cp)) continue;   // 非法字节：跳过
        if (is_tts_space(cp)) {
            if (!out.empty()) pending_space = true;
            continue;
        }
        if (!is_tts_speakable(cp)) continue;
        if (pending_space) {
            out.push_back(' ');
            pending_space = false;
        }
        out.append(text.substr(start, i - start));
    }
    return out;
}

bool seg_is_voiced(std::span<const uint8_t> pcm16, int32_t threshold) {
    if (pcm16.size() < 2) return false;
    const size_t samples = pcm16.size() / 2;
    int64_t sum = 0;
    for (size_t i = 0; i < samples; ++i) {
        const int32_t value = read_i16(pcm16.data() + i * 2);
        sum += value < 0 ? -int64_t(value) : int64_t(value);
    }
    return sum / int64_t(samples) > threshold;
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

    const bool voiced = seg_is_voiced(pcm16, state.energy_threshold);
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
    if (state.silence_ns >= state.silence_cut_ns || is_final) {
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

std::expected<std::string, int32_t> encode_llm_request(const LlmRequest& request, uint8_t dialect,
                                                       std::string_view model) {
    const std::string_view messages = trim_view(request.messages);
    const std::string_view options =
        request.options.empty() ? std::string_view("{}") : trim_view(request.options);
    if (!is_json_envelope(messages) || !is_json_envelope(options))
        return std::unexpected(error_code(int32_t(AiErr::kBadStream)));
    (void)dialect;   // 一期只有 OpenAI 形；多方言 = 新增一个纯函数分支（契约不变）
    const auto parsed_messages = nlohmann::json::parse(messages, nullptr, false);
    const auto parsed_options = nlohmann::json::parse(options, nullptr, false);
    if (parsed_messages.is_discarded() || parsed_options.is_discarded())
        return std::unexpected(error_code(int32_t(AiErr::kBadStream)));
    nlohmann::json body;
    if (!model.empty()) body["model"] = model;
    body["messages"] = parsed_messages;
    body["stream"] = true;
    body["options"] = parsed_options;
    return body.dump();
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
        if (!text) {
            // 思考型模型先以 content:null 流 reasoning_content；空正文不是坏流，
            // 跳过继续等后续正文增量。
            if (json_value_is_null(view, "content")) continue;
            return std::unexpected(text.error());
        }
        deltas.push_back(LlmDelta{0, std::move(*text), 0});
        ++state.deltas;
    }
    return deltas;
}

bool feed_done_scan(std::string& tail, std::string_view text) {
    tail.append(text);
    size_t pos = 0;
    for (;;) {
        const size_t nl = tail.find('\n', pos);
        if (nl == std::string::npos) break;
        std::string_view line = trim_view(std::string_view(tail).substr(pos, nl - pos));
        if (line.starts_with("data:")) {
            line.remove_prefix(5);
            if (trim_view(line) == "[DONE]") {
                tail.clear();
                return true;
            }
        }
        pos = nl + 1;
    }
    tail.erase(0, pos);   // 只留未换行的半行
    return false;
}

bool is_net_peer_down(std::string_view body) {
    const auto parsed = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
    return parsed.is_object() && parsed.value("op", "") == "peer_down" &&
           parsed.value("role", "") == "net";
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
        if (deps.net && net::is_client(*deps.net)) net::set_client_events(*deps.net, inbox);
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
        deps.kws.reset();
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
        if (deps.net && llm_conn) net::close_conn(*deps.net, llm_conn);
        llm_conn = 0;
        {
            std::lock_guard lk(streams_mu);
            streams.clear();
        }
        {
            std::lock_guard lk(wakes_mu);
            wakes.clear();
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

    void erase_wake_by_task(TaskId task) {
        std::lock_guard lk(wakes_mu);
        for (auto it = wakes.begin(); it != wakes.end();) {
            if (it->second.task == task) it = wakes.erase(it);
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

    std::mutex wakes_mu;
    std::map<uint32_t, WakeState> wakes;

    std::mutex llm_mu;
    std::map<TaskId, LlmParseState> llm_parses;

    std::mutex asr_mu;      // 同引擎串行（防推理交错）
    std::mutex tts_mu;
    std::mutex kws_mu;      // 单解码流：唤醒推理串行
    EngineGate asr_gate;
    EngineGate tts_gate;
    ConnId     llm_conn = 0;
    std::string llm_last_body;   // 白盒观测：最近一次组装出的请求体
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
    if (ev.type == uint32_t(EventType(kTypeAiError))) {
        if (const auto* error = std::any_cast<AiErrorInfo>(&ev.payload))
            doll::log::markf("ai", "error", "task=%llu err=%d what=%s",
                             (unsigned long long)error->task, int(error->err),
                             error->what.c_str());
    }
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

constexpr auto     kTtsWriteRetry  = std::chrono::milliseconds(1);
constexpr uint64_t kTtsWriteWaitNs = 5'000'000'000ull;   // 单帧等空位上限；到期计一次丢块并按超时收口

// 环满时按背压重试：消费者（hub→dialog→05）继续取块后自动继续；
// stop/取消/超时立即收口，避免 TTS 代跑线程无限阻塞。
// 三种终止原因要分开：无对端/取消 = 静默丢块（mock 或收尾），超时 = 失败（缺块即残句）。
enum class TtsWrite : uint8_t { kOk, kNoPeer, kCancelled, kTimeout };

TtsWrite write_tts_frame(Ai& ai, TaskId task, std::span<const std::byte> frame) {
    if (ai.deps.data_peer == 0) return TtsWrite::kNoPeer;
    const uint64_t deadline = clock_ns() + kTtsWriteWaitNs;
    while (!ipc::write_data(ai.ipc, ai.deps.data_peer, frame)) {
        if (ai.stopped() || !ai.tasks.has(task)) return TtsWrite::kCancelled;
        if (clock_ns() >= deadline) return TtsWrite::kTimeout;
        std::this_thread::sleep_for(kTtsWriteRetry);
    }
    return TtsWrite::kOk;
}

void write_tts_chunks(Ai& ai, TaskId task, const TtsSpec& spec, const AudioFormat& native_format,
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
        const TtsWrite written = write_tts_frame(ai, task, packed);
        if (written != TtsWrite::kOk) {
            ai.write_drops.fetch_add(1, std::memory_order_relaxed);
            if (written == TtsWrite::kTimeout)
                error = int32_t(AiErr::kEngine);   // 环满超时：缺块即残句，按 TTS 失败收口
            return;
        }
    }
}

void run_tts(Ai& ai, TaskId task, uint64_t ticket, std::string text, TtsSpec spec) {
    GateGuard guard{ai.deps.tts ? &ai.tts_gate : nullptr, ticket};
    if (!ai.tasks.has(task)) return;   // 排队期间被取消：不再白烧一次合成
    const uint64_t drops_before = ai.write_drops.load(std::memory_order_relaxed);
    int32_t error = 0;
    if (!ai.deps.tts) {
        error = int32_t(AiErr::kEngine);
    } else {
        const AudioFormat native_format = ai.deps.tts->format();
        uint32_t next_sequence = 0;
        auto emit = [&](TtsBlock&& block) -> bool {
            if (!ai.tasks.has(task)) return false;
            write_tts_chunks(ai, task, spec, native_format, block, next_sequence, error);
            return error == 0 && ai.tasks.has(task);
        };
        auto result = ai.deps.tts->synthesize(sanitize_tts_text(text), spec, emit);
        if (error == 0 && !result) error = result.error();
    }
    if (doll::trace::enabled()) {
        const uint64_t drops = ai.write_drops.load(std::memory_order_relaxed) - drops_before;
        if (drops > 0)
            doll::trace::markf("ai", "tts_drops", doll::trace::now_ns(), 0,
                               "task=%llu drops=%llu", (unsigned long long)task,
                               (unsigned long long)drops);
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

struct WakeFrameResult {
    TaskId   task = 0;
    PeerId   peer = 0;
    PipeId   events = kNoPipe;
    uint64_t now = 0;
    std::optional<WakeHit> hit;
    int32_t  error = 0;
};

// 锁内（调用方持 wakes_mu）：归一化 + 逐拍推理 + 冷却判定；只产出结果，不投递。
// pre-roll 若要做，在返回 hit 前把环形缓冲回放进 ASR 流，仍只改这一处。
std::optional<WakeFrameResult> feed_wake_locked(Ai& ai, uint32_t src, const VoiceMeta& meta,
                                                std::span<const std::byte> pcm) {
    const auto it = ai.wakes.find(src);
    if (it == ai.wakes.end()) return std::nullopt;
    WakeState& state = it->second;

    WakeFrameResult result;
    result.task = state.task;
    result.peer = state.peer;
    result.events = state.events;
    result.now = clock_ns();
    ++state.blocks;

    auto normalized = normalize(pcm, meta, kModelAudioFormat);
    if (!normalized) {
        result.error = normalized.error();
        return result;
    }
    if (!ai.deps.kws) {
        result.error = int32_t(AiErr::kEngine);
        return result;
    }

    std::lock_guard engine_lk(ai.kws_mu);
    auto hit = ai.deps.kws->accept(
        std::span<const std::byte>(reinterpret_cast<const std::byte*>(normalized->data()),
                                   normalized->size()),
        kModelAudioFormat);
    if (!hit) {
        result.error = hit.error();
        return result;
    }
    if (!*hit) return result;

    if (result.now >= state.cooldown_until_ns) {
        state.cooldown_until_ns = result.now + uint64_t(state.spec.cooldown_ms) * 1'000'000ull;
        ++state.hits;
        result.hit = WakeHit{(*hit)->keyword, (*hit)->score, result.now};
    }
    ai.deps.kws->reset();
    return result;
}

// 锁外：按结果投递 515 / 错误，并收口故障唤醒流。
void deliver_wake_result(Ai& ai, const WakeFrameResult& result) {
    if (result.error != 0) {
        ai.erase_wake_by_task(result.task);
        (void)ai.tasks.take(result.task);
        if (ai.deps.kws) {
            std::lock_guard lk(ai.kws_mu);
            ai.deps.kws->reset();
        }
        deliver(ai, result.peer, result.events,
                make_ai_error_event(result.task, result.error, "kws failed", result.events,
                                    result.now));
        return;
    }
    if (result.hit)
        deliver(ai, result.peer, result.events,
                Event{kTypeWakeHit, 0, result.events, result.now, *result.hit, &kTypeWakeHit});
}

bool try_feed_wake(Ai& ai, uint32_t src, const VoiceMeta& meta,
                   std::span<const std::byte> pcm) {
    std::optional<WakeFrameResult> result;
    {
        std::lock_guard lk(ai.wakes_mu);
        result = feed_wake_locked(ai, src, meta, pcm);
    }
    if (!result) return false;
    deliver_wake_result(ai, *result);
    return true;
}

bool consume_audio(Ai& ai, uint32_t src, const VoiceMeta& meta,
                   std::span<const std::byte> pcm) {
    if (try_feed_wake(ai, src, meta, pcm)) return true;
    return try_consume_audio(ai, src, meta, pcm);
}

void on_audio_feed(Ai& ai, const Event& ev) {
    const auto& feed = std::any_cast<const AudioFeed&>(ev.payload);
    consume_audio(ai, feed.src, feed.meta, feed.pcm);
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
        consumed = consume_audio(ai, frame->src, frame->meta, frame->pcm);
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
    const bool scanned_done = feed_done_scan(state.done_tail, text);
    auto parsed = decode_llm_chunk(state, text);
    if (!parsed) {
        chunk.err = parsed.error();
        return chunk;
    }
    chunk.deltas = std::move(*parsed);
    chunk.done = state.done || scanned_done;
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

void close_llm_conn(Ai& ai) {
    if (ai.deps.net && ai.llm_conn) (void)net::close_conn(*ai.deps.net, ai.llm_conn);
    ai.llm_conn = 0;
}

int32_t ai_err_of_net(int32_t why) {
    switch (static_cast<NetErr>(why)) {
    case NetErr::kOk:        return int32_t(AiErr::kOk);
    case NetErr::kTimeout:   return int32_t(AiErr::kTimeout);
    case NetErr::kBadStream: return int32_t(AiErr::kBadStream);
    case NetErr::kTooLarge:  return int32_t(AiErr::kBadStream);
    case NetErr::kBroken:
    case NetErr::kClosed:
    default:                 return int32_t(AiErr::kBroken);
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
    close_llm_conn(ai);
}

void on_net_http_head(Ai& ai, const Event& ev) {
    const auto& head = std::any_cast<const HttpHead&>(ev.payload);
    if (head.conn != ai.llm_conn) return;
    if (head.status >= 200 && head.status < 300) return;   // 2xx：等正文/收尾
    const auto entry = find_active_llm_task(ai);
    if (!entry) {
        ai.tasks.note_late();
        return;
    }
    finish_llm_task(ai, entry->id, int32_t(AiErr::kRejected), "");
}

void on_net_text(Ai& ai, const Event& ev) {
    const auto& text = std::any_cast<const NetText&>(ev.payload);
    if (text.conn != ai.llm_conn) {
        ai.tasks.note_late();
        return;
    }
    const auto entry = find_active_llm_task(ai);
    if (!entry) {
        ai.tasks.note_late();
        return;
    }

    const LlmChunk chunk = parse_llm_chunk(ai, entry->id, text.chunk);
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

void on_net_text_end(Ai& ai, const Event& ev) {
    const auto& end = std::any_cast<const NetTextEnd&>(ev.payload);
    if (end.conn != ai.llm_conn) return;
    const auto entry = find_active_llm_task(ai);
    if (!entry) {
        ai.tasks.note_late();
        return;
    }
    const int32_t status =
        end.why == 0 ? int32_t(AiErr::kBadStream) : ai_err_of_net(end.why);
    finish_llm_task(ai, entry->id, status, "");
}

void on_net_down(Ai& ai, const Event& ev) {
    const auto& info = std::any_cast<const NetConnInfo&>(ev.payload);
    if (info.conn != ai.llm_conn) return;
    const auto entry = find_active_llm_task(ai);
    if (!entry) return;   // 空闲断连：忽略
    finish_llm_task(ai, entry->id, ai_err_of_net(info.why), "");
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
    close_llm_conn(ai);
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
        bool wake_busy = false;
        {
            std::lock_guard wlk(ai.wakes_mu);   // 与 start_kws 同序：先 wakes 后 streams，不嵌套
            wake_busy = ai.wakes.contains(spec.src);
        }
        if (!wake_busy) {
            std::lock_guard lk(ai.streams_mu);
            if (!ai.streams.contains(spec.src)) {
                SpeechState state;
                state.task = task;
                state.spec = spec;
                state.events = event_pipe;
                state.peer = remote_peer;
                if (const char* env = std::getenv("DOLL_VAD_SILENCE_MS")) {
                    char* end = nullptr;
                    const unsigned long long ms = std::strtoull(env, &end, 10);
                    if (end != env && *end == '\0' && ms > 0)
                        state.silence_cut_ns = ms * 1'000'000ull;
                }
                if (const char* env = std::getenv("DOLL_VAD_ENERGY")) {
                    char* end = nullptr;
                    const long value = std::strtol(env, &end, 10);
                    if (end != env && *end == '\0')
                        state.energy_threshold = int32_t(value);
                }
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

TaskId start_kws(Ai& ai, const KwsSpec& spec, PipeId event_pipe, PeerId remote_peer,
                 TaskId hint = 0) {
    return with(live(ai), [&]() -> TaskId {
        if (!ai.deps.kws) {
            start_failure(ai, remote_peer, event_pipe, hint, int32_t(AiErr::kEngine),
                          "kws unavailable");
            return 0;
        }
        const TaskId task = ai.tasks.add_with_id(hint, kTaskKws, event_pipe, spec.src,
                                                 remote_peer);
        if (task == 0) {           // hint 冲突：不登记流
            start_failure(ai, remote_peer, event_pipe, hint, int32_t(AiErr::kRejected),
                          "task hint busy");
            return 0;
        }
        bool inserted = false;
        {
            std::lock_guard lk(ai.wakes_mu);
            // 单唤醒流：KwsEngine 只有一个在线解码流；后到者拒绝。src 不得与 ASR 流复用。
            bool src_busy = false;
            {
                std::lock_guard slk(ai.streams_mu);
                src_busy = ai.streams.contains(spec.src);
            }
            inserted = ai.wakes.empty() && !src_busy;
            if (inserted) {
                WakeState state;
                state.task = task;
                state.spec = spec;
                state.events = event_pipe;
                state.peer = remote_peer;
                inserted = ai.wakes.emplace(spec.src, std::move(state)).second;
            }
        }
        if (!inserted) {           // 并发/重复唤醒流：回滚账本
            ai.tasks.take(task);
            start_failure(ai, remote_peer, event_pipe, task, int32_t(AiErr::kRejected),
                          "wake stream busy");
            return 0;
        }
        return task;
    });
}

HttpRequestSpec make_llm_spec(const Ai& ai, std::string body) {
    HttpRequestSpec spec;
    spec.method = "POST";
    spec.path = ai.deps.llm_endpoint.path.empty() ? "/v1/chat/completions"
                                                  : ai.deps.llm_endpoint.path;
    spec.headers = {HttpHeader{"Content-Type", "application/json"},
                    HttpHeader{"Accept", "text/event-stream"}};
    if (!ai.deps.llm_endpoint.api_key.empty())
        spec.headers.push_back(HttpHeader{"Authorization",
                                          "Bearer " + ai.deps.llm_endpoint.api_key});
    spec.body = std::move(body);
    return spec;
}

void rollback_llm_task(Ai& ai, TaskId task) {
    if (const auto entry = ai.tasks.take(task); entry && entry->th)
        tmr::cancel(ai.timer, entry->th);
    ai.erase_parse(task);
}

bool begin_llm_send(Ai& ai, TaskId task, std::string body, PeerId remote_peer,
                    PipeId event_pipe) {
    if (!ai.deps.net) {          // 测试事件注入模式
        ai.llm_conn = 1;
        return true;
    }
    const uint64_t idle_ns = uint64_t(ai.deps.llm_endpoint.timeout_ms) * 1'000'000ull;
    ai.llm_conn = net::connect(*ai.deps.net, ai.deps.llm_endpoint.addr, kHttpStream,
                               ai.inbox, idle_ns);
    if (ai.llm_conn == 0 ||
        !net::send_http(*ai.deps.net, ai.llm_conn, make_llm_spec(ai, std::move(body)))) {
        if (ai.llm_conn) (void)net::close_conn(*ai.deps.net, ai.llm_conn);
        ai.llm_conn = 0;
        rollback_llm_task(ai, task);
        start_failure(ai, remote_peer, event_pipe, task, int32_t(AiErr::kBroken),
                      "send failed");
        return false;
    }
    return true;
}

TaskId start_llm(Ai& ai, const LlmRequest& request, PipeId event_pipe, PeerId remote_peer,
                 uint64_t timeout_ns, TaskId hint = 0) {
    return with(live(ai), [&]() -> TaskId {
        if (ai.deps.llm_endpoint.addr.empty()) {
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
        auto encoded = encode_llm_request(request, ai.deps.dialect, ai.deps.llm_endpoint.model);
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
        ai.llm_last_body = *encoded;
        {
            std::lock_guard lk(ai.llm_mu);
            ai.llm_parses[task] = LlmParseState{};
        }
        // 先挂超时再发：测试注入/快速对端可能在 send 内就回流首增量。
        if (timeout_ns != 0) {
            const TimerHandle handle = tmr::after(
                ai.timer, timeout_ns,
                Event{kTypeLlmFstTimer, 0, ai.inbox, clock_ns(), task, &kTypeLlmFstTimer});
            ai.tasks.set_timer(task, handle);
        }
        if (!begin_llm_send(ai, task, std::move(*encoded), remote_peer, event_pipe))
            return 0;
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
        case RpcOp::kKwsOpen: {
            const TaskId task = start_kws(ai, call.kws, call.events, requester, call.hint);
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
        {kTypeNetHttpHead,  [&](const Event& e) { on_net_http_head(ai, e); }},
        {kTypeNetText,      [&](const Event& e) { on_net_text(ai, e); }},
        {kTypeNetTextEnd,   [&](const Event& e) { on_net_text_end(ai, e); }},
        {kTypeNetDown,      [&](const Event& e) { on_net_down(ai, e); }},
        {kTypeIpcNotify,    [&](const Event& e) {
             if (!ai.deps.net || !net::is_client(*ai.deps.net)) return;
             const auto view = std::any_cast<IpcMessageView>(e.payload);
             if (is_net_peer_down(view.body))
                 net::fail_all(*ai.deps.net, int32_t(NetErr::kBroken));
             else
                 net::on_client_event(*ai.deps.net, e);
         }},
        {kTypeIpcBroken,    [&](const Event& e) {
             if (ai.deps.net && net::is_client(*ai.deps.net))
                 net::on_client_event(*ai.deps.net, e);
         }},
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
        // 建流 RPC 超时：真机模型加载慢（可达分钟级）时由 env 放大（默认 60s）。
        uint64_t timeout_ns = 60'000'000'000ull;
        if (const char* env = std::getenv("DOLL_AI_RPC_TIMEOUT_MS")) {
            const auto ms = std::strtoull(env, nullptr, 10);
            if (ms > 0) timeout_ns = ms * 1'000'000ull;
        }
        return client_send(ai, RpcOp::kAsrOpen, task, events,
                           encode_asr_open_request(spec, events, task), timeout_ns)
                   ? task
                   : 0;
    }
    return start_asr(ai, spec, events, 0);
}

TaskId kws_open(Ai& ai, const KwsSpec& spec, PipeId events) {
    if (client_of(ai)) {
        const TaskId task = client_next_task(ai);
        if (task == 0) return 0;
        // 建流 RPC 超时：KWS 模型首次装载可能较慢，与 asr_open 同口径。
        uint64_t timeout_ns = 60'000'000'000ull;
        if (const char* env = std::getenv("DOLL_AI_RPC_TIMEOUT_MS")) {
            const auto ms = std::strtoull(env, nullptr, 10);
            if (ms > 0) timeout_ns = ms * 1'000'000ull;
        }
        return client_send(ai, RpcOp::kKwsOpen, task, events,
                           encode_kws_open_request(spec, events, task), timeout_ns)
                   ? task
                   : 0;
    }
    return start_kws(ai, spec, events, 0);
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
        if (entry->kind == kTaskKws) {
            ai.erase_wake_by_task(task);
            if (ai.deps.kws) {
                std::lock_guard lk(ai.kws_mu);
                ai.deps.kws->reset();
            }
        }
        if (entry->kind == kTaskLlm) {
            ai.erase_parse(task);
            close_llm_conn(ai);
        }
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

std::optional<WakeInfo> wake_info(Ai& ai, uint32_t src) {
    std::lock_guard lk(ai.wakes_mu);
    const auto it = ai.wakes.find(src);
    if (it == ai.wakes.end()) return std::nullopt;
    return WakeInfo{it->second.task, it->second.blocks, it->second.hits};
}

size_t wake_count(Ai& ai) {
    std::lock_guard lk(ai.wakes_mu);
    return ai.wakes.size();
}

size_t task_count(Ai& ai) { return ai.tasks.size(); }

bool has_llm_task(Ai& ai) { return ai.tasks.has_kind(kTaskLlm); }

std::string last_llm_body(Ai& ai) { return ai.llm_last_body; }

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
