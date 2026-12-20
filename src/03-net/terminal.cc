#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstring>
#include <limits>
#include <utility>

#include <nlohmann/json.hpp>

#include "net_internal.h"
#include "pollany.h"

namespace net {
namespace {

using json = nlohmann::json;

constexpr uint8_t kHubRoleNet = 5;

uint32_t read_be32(const std::byte* p) {
    return (uint32_t(std::to_integer<uint8_t>(p[0])) << 24) |
           (uint32_t(std::to_integer<uint8_t>(p[1])) << 16) |
           (uint32_t(std::to_integer<uint8_t>(p[2])) << 8) |
           uint32_t(std::to_integer<uint8_t>(p[3]));
}

void write_be32(std::byte* p, uint32_t value) {
    p[0] = std::byte(uint8_t(value >> 24));
    p[1] = std::byte(uint8_t(value >> 16));
    p[2] = std::byte(uint8_t(value >> 8));
    p[3] = std::byte(uint8_t(value));
}

std::optional<uint32_t> read_u32(const json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end()) return std::nullopt;
    if (it->is_number_unsigned()) return it->get<uint32_t>();
    if (it->is_number_integer()) {
        const int64_t value = it->get<int64_t>();
        if (value >= 0 && value <= std::numeric_limits<uint32_t>::max())
            return uint32_t(value);
    }
    if (it->is_string()) {
        try {
            const unsigned long value = std::stoul(it->get<std::string>());
            if (value <= std::numeric_limits<uint32_t>::max()) return uint32_t(value);
        } catch (...) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<std::string> read_str(const json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || !it->is_string()) return std::nullopt;
    return it->get<std::string>();
}

TerminalId terminal_of(const json& object, TerminalId fallback) {
    if (const auto value = read_u32(object, "from")) return *value;
    if (const auto value = read_u32(object, "source")) return *value;
    if (const auto value = read_u32(object, "target")) return *value;
    return fallback;
}

Event make_terminal_event(EventType type, SourceId source, PipeId pipe, std::any payload,
                          const EventDef* def) {
    Event ev{};
    ev.type = type;
    ev.source = source;
    ev.pipe = pipe;
    ev.ts_ns = clock_ns();
    ev.payload = std::move(payload);
    ev.def = def;
    return ev;
}

void close_terminal_fd(Net& net, ConnRecord& conn) {
    if (conn.fd < 0) return;
    disp::cancel_fd(net.d, conn.fd);
    ::shutdown(conn.fd, SHUT_RDWR);
    ::close(conn.fd);
    conn.fd = -1;
}

void emit_terminal_event(Net& net, ConnRecord& conn, Event ev) {
    ev.pipe = conn.events;
    if (conn.rpc_peer == 0) {
        if (conn.events != kNoPipe) disp::post(net.d, std::move(ev));
        return;
    }
    const auto body = encode_net_event_envelope(ev, conn.events);
    if (!body) return;
    IpcMessage message{};
    message.body = *body;
    ipc::notify(net.ipc, conn.rpc_peer, std::move(message));
}

void arm_terminal_read(Net& net, ConnRecord& conn) {
    if (conn.fd < 0 || conn.closed) return;
    conn.read_op = OpCtx{};
    conn.read_op.kind = IoKind::kSocketRead;
    conn.read_op.fd = conn.fd;
    conn.read_op.source = SourceId(conn.id);
    conn.read_op.pipe = net.inbox;
    conn.read_op.buf = conn.read_buf.data();
    conn.read_op.len = conn.read_buf.size();
    conn.read_op.row = &kOpUringIo;
    disp::submit_op(net.d, conn.read_op);
}

bool queue_terminal_write_locked(Net& net, ConnRecord& conn, std::vector<std::byte> bytes,
                                 Qos qos) {
    if (conn.fd < 0 || conn.closed) return false;
    std::string data(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return enqueue_write(net, conn, std::move(data), qos);
}

void close_terminal_locked(Net& net, ConnRecord& conn, int32_t why) {
    if (conn.closed) return;
    conn.closed = true;
    conn.up = false;
    conn.state = ConnState::kClosed;
    if (conn.terminal != 0) {
        auto it = net.terminal_conns.find(conn.terminal);
        if (it != net.terminal_conns.end() && it->second == conn.id)
            net.terminal_conns.erase(it);
    }
    emit_terminal_event(net, conn,
                        make_terminal_event(kTypeNetDown, SourceId(conn.id), conn.events,
                                   NetConnInfo{conn.id, conn.terminal, why}, &kTypeNetDown));
    close_terminal_fd(net, conn);
}

bool send_voice_frame_locked(Net& net, ConnRecord& conn, TerminalId terminal, VoiceMeta meta,
                             std::span<const std::byte> pcm) {
    Frame frame;
    frame.head.audio_len = uint32_t(pcm.size());
    frame.json = encode_voice_json(terminal, meta);
    frame.head.json_len = uint32_t(frame.json.size());
    frame.head.total_len = uint32_t(12 + frame.head.json_len + frame.head.audio_len);
    frame.audio.assign(pcm.begin(), pcm.end());
    return queue_terminal_write_locked(net, conn, encode_frame(frame), Qos::kKeepLatest);
}

ConnRecord* find_conn_locked(Net& net, ConnId id) {
    const auto it = net.conns.find(id);
    return it == net.conns.end() ? nullptr : it->second.get();
}

ConnRecord* terminal_conn_locked(Net& net, TerminalId terminal) {
    const auto it = net.terminal_conns.find(terminal);
    if (it == net.terminal_conns.end()) return nullptr;
    return find_conn_locked(net, it->second);
}

void process_terminal_frame_locked(Net& net, ConnRecord& conn, Frame&& frame) {
    const auto parsed = json::parse(frame.json, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) return;
    if (read_str(parsed, "msg_type").value_or("") == "voice") {
        TerminalId terminal = 0;
        const auto meta = decode_voice_json(frame.json, terminal);
        if (!meta) return;
        if (terminal == 0) terminal = conn.terminal;
        if (terminal == 0 || net.hub == 0) return;
        NetVoiceBlock header{};
        header.peer = terminal;
        header.meta = *meta;
        header.pcm_len = uint32_t(frame.audio.size());
        std::vector<std::byte> block(sizeof(header) + frame.audio.size());
        std::memcpy(block.data(), &header, sizeof(header));
        if (!frame.audio.empty())
            std::memcpy(block.data() + sizeof(header), frame.audio.data(), frame.audio.size());
        (void)ipc::write_data(net.ipc, net.hub, block);
        return;
    }

    auto message = decode_message_json(frame.json, conn.terminal);
    if (!message) return;
    if (message->from != 0) {
        auto existing = net.terminal_conns.find(message->from);
        if (existing != net.terminal_conns.end() && existing->second != conn.id) {
            if (ConnRecord* old = find_conn_locked(net, existing->second))
                close_terminal_locked(net, *old, int32_t(NetErr::kClosed));
        }
        conn.terminal = message->from;
        net.terminal_conns[message->from] = conn.id;
    }
    emit_terminal_event(net, conn,
                        make_terminal_event(kTypeNetMessage, SourceId(conn.id), conn.events,
                                   std::move(*message), &kTypeNetMessage));
}

void register_terminal_conn(Net& net, int fd, PipeId events) {
    std::lock_guard lk(net.mu);
    if (net.stopped()) {
        ::close(fd);
        return;
    }
    const ConnId id = net.next_conn++;
    auto record = std::make_unique<ConnRecord>();
    record->id = id;
    record->shape = kFramed;
    record->events = events;
    record->fd = fd;
    record->up = true;
    record->state = ConnState::kIdle;
    ConnRecord& ref = *record;
    net.conns.emplace(id, std::move(record));
    emit_terminal_event(net, ref,
                        make_terminal_event(kTypeNetUp, SourceId(id), events,
                                   NetConnInfo{id, 0, 0}, &kTypeNetUp));
    arm_terminal_read(net, ref);
}

void acceptor_loop(Net& net) {
    while (!net.stopped()) {
        pollfd fds[2] = {{net.listen_fd, POLLIN, 0}, {net.listen_stop_fd, POLLIN, 0}};
        const pollany::Result result = pollany::any(fds, net.listen_stop_fd, 100);
        if (result == pollany::Result::kTimeout) continue;
        if (result != pollany::Result::kReady) break;
        if (fds[0].revents & POLLIN) {
            const int fd = ::accept4(net.listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
            if (fd >= 0) register_terminal_conn(net, fd, net.listen_events);
        }
    }
}

}

void teardown_terminal_locked(Net& net, ConnRecord& conn, int32_t why) {
    close_terminal_locked(net, conn, why);
}

bool check_frame_header(const FrameHeader& header) {
    if (header.json_len > kMaxFrameJsonBytes || header.audio_len > kMaxFrameAudioBytes)
        return false;
    return header.total_len == 12u + header.json_len + header.audio_len;
}

std::expected<Frame, NetErr> decode_frame(std::span<const std::byte> bytes) {
    if (bytes.size() < 12) return std::unexpected(NetErr::kBadStream);
    FrameHeader head{};
    head.total_len = read_be32(bytes.data());
    head.json_len = read_be32(bytes.data() + 4);
    head.audio_len = read_be32(bytes.data() + 8);
    if (!check_frame_header(head)) return std::unexpected(NetErr::kBadStream);
    if (bytes.size() < head.total_len) return std::unexpected(NetErr::kBadStream);
    Frame frame;
    frame.head = head;
    const std::byte* json_at = bytes.data() + 12;
    frame.json.assign(reinterpret_cast<const char*>(json_at), head.json_len);
    const std::byte* audio_at = json_at + head.json_len;
    frame.audio.assign(audio_at, audio_at + head.audio_len);
    return frame;
}

std::vector<std::byte> encode_frame(const Frame& frame) {
    std::vector<std::byte> out(12 + frame.json.size() + frame.audio.size());
    const uint32_t json_len = uint32_t(frame.json.size());
    const uint32_t audio_len = uint32_t(frame.audio.size());
    write_be32(out.data(), 12 + json_len + audio_len);
    write_be32(out.data() + 4, json_len);
    write_be32(out.data() + 8, audio_len);
    if (!frame.json.empty())
        std::memcpy(out.data() + 12, frame.json.data(), frame.json.size());
    if (!frame.audio.empty())
        std::memcpy(out.data() + 12 + json_len, frame.audio.data(), frame.audio.size());
    return out;
}

std::expected<NetMessage, NetErr> decode_message_json(std::string_view text,
                                                      TerminalId fallback) {
    const auto parsed = json::parse(text.begin(), text.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object())
        return std::unexpected(NetErr::kBadStream);
    NetMessage message;
    message.from = terminal_of(parsed, fallback);
    message.header.source =
        read_str(parsed, "source").value_or(std::to_string(message.from));
    message.header.msg_type = read_str(parsed, "msg_type").value_or("");
    message.header.timestamp = parsed.value("timestamp", int64_t(0));
    if (message.header.msg_type == "event") {
        message.body = EventPayload{read_str(parsed, "event_name").value_or(""),
                                    read_str(parsed, "payload").value_or("{}")};
    } else if (message.header.msg_type == "command") {
        message.body = CommandPayload{read_str(parsed, "command").value_or(""),
                                      read_str(parsed, "params").value_or("{}")};
    } else {
        return std::unexpected(NetErr::kBadStream);
    }
    return message;
}

std::string encode_message_json(const OutgoingMessage& message) {
    json body;
    body["target"] = message.target;
    body["source"] = message.header.source;
    body["msg_type"] = message.header.msg_type;
    body["timestamp"] = message.header.timestamp;
    if (const auto* event = std::get_if<EventPayload>(&message.body)) {
        body["event_name"] = event->event_name;
        body["payload"] = event->payload_json;
    } else if (const auto* command = std::get_if<CommandPayload>(&message.body)) {
        body["command"] = command->command;
        body["params"] = command->params_json;
    }
    return body.dump();
}

std::string encode_voice_json(TerminalId terminal, const VoiceMeta& meta) {
    json body;
    body["target"] = terminal;
    body["msg_type"] = "voice";
    body["sample_rate"] = meta.sample_rate;
    body["channels"] = meta.channels;
    body["bits_per_sample"] = meta.bits_per_sample;
    body["sequence"] = meta.sequence;
    body["is_final"] = meta.is_final;
    return body.dump();
}

std::expected<VoiceMeta, NetErr> decode_voice_json(std::string_view text, TerminalId& terminal) {
    const auto parsed = json::parse(text.begin(), text.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object())
        return std::unexpected(NetErr::kBadStream);
    VoiceMeta meta{};
    const auto rate = read_u32(parsed, "sample_rate");
    const auto channels = read_u32(parsed, "channels");
    const auto bits = read_u32(parsed, "bits_per_sample");
    const auto sequence = read_u32(parsed, "sequence");
    if (!rate || !channels || !bits || !sequence)
        return std::unexpected(NetErr::kBadStream);
    meta.sample_rate = *rate;
    meta.channels = uint16_t(*channels);
    meta.bits_per_sample = uint16_t(*bits);
    meta.sequence = *sequence;
    meta.is_final = uint8_t(parsed.value("is_final", 0));
    terminal = terminal_of(parsed, 0);
    return meta;
}

void listen(Net& net, uint16_t port, PipeId events) {
    if (net.client || net.stopped()) return;
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
        ::listen(fd, 16) != 0) {
        ::close(fd);
        return;
    }
    ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    const int stop_fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (stop_fd < 0) {
        ::close(fd);
        return;
    }
    net.listen_fd = fd;
    net.listen_stop_fd = stop_fd;
    net.listen_events = events;
    net.acceptor = std::thread([raw = &net] { acceptor_loop(*raw); });
}

void stop_listen(Net& net) {
    if (net.listen_stop_fd >= 0) {
        uint64_t one = 1;
        (void)::write(net.listen_stop_fd, &one, sizeof one);
    }
    if (net.acceptor.joinable()) net.acceptor.join();
    if (net.listen_fd >= 0) {
        ::close(net.listen_fd);
        net.listen_fd = -1;
    }
    if (net.listen_stop_fd >= 0) {
        ::close(net.listen_stop_fd);
        net.listen_stop_fd = -1;
    }
}

std::vector<std::byte> pack_voice_for_client(TerminalId terminal, VoiceMeta meta,
                                             std::span<const std::byte> pcm) {
    NetVoiceBlock header{};
    header.peer = terminal;
    header.meta = meta;
    header.pcm_len = uint32_t(pcm.size());
    std::vector<std::byte> block(1 + sizeof(header) + pcm.size());
    block[0] = std::byte(kHubRoleNet);
    std::memcpy(block.data() + 1, &header, sizeof(header));
    if (!pcm.empty())
        std::memcpy(block.data() + 1 + sizeof(header), pcm.data(), pcm.size());
    return block;
}

SendOutcome send_message_outcome(Net& net, const OutgoingMessage& message) {
    if (net.client) {
        auto waiter = std::make_shared<ClientWaiter>();
        RequestId id = 0;
        {
            std::lock_guard lk(net.mu);
            if (net.stopped() || net.hub == 0) return SendOutcome::kBroken;
            NetRpcCall call;
            call.op = NetRpcCall::Op::kSendMessage;
            call.message = message;
            id = client_request_locked(net, ClientRpcKind::kSendMessage, 0,
                                       encode_net_rpc_request(call), 2'000'000'000ull);
            if (id == 0) return SendOutcome::kBroken;
            net.client_waiters[id] = waiter;
        }
        std::unique_lock wl(waiter->mu);
        (void)waiter->cv.wait_for(wl, std::chrono::seconds(2),
                                  [&] { return waiter->done; });
        const bool done = waiter->done;
        const bool ok = waiter->ok;
        wl.unlock();
        {
            std::lock_guard lk(net.mu);
            net.client_waiters.erase(id);
        }
        if (!done) return SendOutcome::kBroken;
        return ok ? SendOutcome::kOk : SendOutcome::kRejected;
    }

    std::lock_guard lk(net.mu);
    if (net.stopped()) return SendOutcome::kBroken;
    ConnRecord* conn = terminal_conn_locked(net, message.target);
    if (!conn || conn->closed) return SendOutcome::kRejected;
    Frame frame;
    frame.json = encode_message_json(message);
    frame.head.json_len = uint32_t(frame.json.size());
    frame.head.total_len = 12 + frame.head.json_len;
    if (!queue_terminal_write_locked(net, *conn, encode_frame(frame), Qos::kBlock))
        return SendOutcome::kBusy;
    return SendOutcome::kOk;
}

bool send_message(Net& net, const OutgoingMessage& message) {
    return send_message_outcome(net, message) == SendOutcome::kOk;
}

SendOutcome send_voice_outcome(Net& net, TerminalId terminal, VoiceMeta meta,
                               std::span<const std::byte> pcm) {
    std::lock_guard lk(net.mu);
    if (net.stopped() || terminal == 0) return SendOutcome::kBroken;
    if (net.client) {
        if (net.hub == 0) return SendOutcome::kBroken;
        const auto block = pack_voice_for_client(terminal, meta, pcm);
        return ipc::write_data(net.ipc, net.hub, block) ? SendOutcome::kOk
                                                        : SendOutcome::kBroken;
    }
    ConnRecord* conn = terminal_conn_locked(net, terminal);
    if (!conn || conn->closed) return SendOutcome::kRejected;
    if (!send_voice_frame_locked(net, *conn, terminal, meta, pcm))
        return SendOutcome::kBusy;
    return SendOutcome::kOk;
}

bool send_voice(Net& net, TerminalId terminal, VoiceMeta meta,
                std::span<const std::byte> pcm) {
    return send_voice_outcome(net, terminal, meta, pcm) == SendOutcome::kOk;
}

void on_terminal_read_locked(Net& net, ConnRecord& conn, std::string_view input) {
    conn.frame_acc.append(input);
    for (;;) {
        if (conn.frame_acc.size() < 12) return;
        FrameHeader head{};
        const auto* bytes = reinterpret_cast<const std::byte*>(conn.frame_acc.data());
        head.total_len = read_be32(bytes);
        head.json_len = read_be32(bytes + 4);
        head.audio_len = read_be32(bytes + 8);
        if (!check_frame_header(head)) {
            close_terminal_locked(net, conn, int32_t(NetErr::kBadStream));
            return;
        }
        if (conn.frame_acc.size() < head.total_len) return;
        auto frame = decode_frame(std::span<const std::byte>(bytes, head.total_len));
        conn.frame_acc.erase(0, head.total_len);
        if (!frame) {
            close_terminal_locked(net, conn, int32_t(frame.error()));
            return;
        }
        process_terminal_frame_locked(net, conn, std::move(*frame));
        if (conn.closed) return;
    }
}

void on_voice_data(Net& net, const Event& ev) {
    auto view = std::any_cast<DataBlockView>(ev.payload);
    if (view.data != nullptr && view.len >= sizeof(NetVoiceBlock)) {
        NetVoiceBlock header{};
        std::memcpy(&header, view.data, sizeof(header));
        if (sizeof(header) + header.pcm_len == view.len) {
            std::lock_guard lk(net.mu);
            if (ConnRecord* conn = terminal_conn_locked(net, header.peer);
                conn && !conn->closed) {
                const auto* pcm = static_cast<const std::byte*>(view.data) + sizeof(header);
                (void)send_voice_frame_locked(net, *conn, header.peer, header.meta,
                                              std::span<const std::byte>(pcm, header.pcm_len));
            }
        }
    }
    ipc::release(net.ipc, view);
}

size_t terminal_write_queue(Net& net, TerminalId terminal) {
    std::lock_guard lk(net.mu);
    ConnRecord* conn = terminal_conn_locked(net, terminal);
    return conn ? conn->wq.size() : 0;
}

size_t terminal_write_drops(Net& net, TerminalId terminal) {
    std::lock_guard lk(net.mu);
    ConnRecord* conn = terminal_conn_locked(net, terminal);
    return conn ? conn->write_drops : 0;
}

std::vector<uint32_t> terminal_queued_voice_sequences(Net& net, TerminalId terminal) {
    std::lock_guard lk(net.mu);
    std::vector<uint32_t> out;
    ConnRecord* conn = terminal_conn_locked(net, terminal);
    if (!conn) return out;
    for (const QueuedWrite& item : conn->wq) {
        const auto bytes = std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(item.data.data()), item.data.size());
        auto frame = decode_frame(bytes);
        if (!frame) continue;
        TerminalId target = 0;
        auto meta = decode_voice_json(frame->json, target);
        if (meta) out.push_back(meta->sequence);
    }
    return out;
}

void set_terminal_write_limit(Net& net, TerminalId terminal, size_t limit) {
    std::lock_guard lk(net.mu);
    ConnRecord* conn = terminal_conn_locked(net, terminal);
    if (conn) conn->wq_limit = limit == 0 ? 1 : limit;
}

}
