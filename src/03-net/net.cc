#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <limits>
#include <utility>

#include <nlohmann/json.hpp>

#include "log.h"
#include "net_internal.h"
#include "pollany.h"
#include "with.h"

namespace net {
namespace {

bool ascii_iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = char(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = char(cb + 32);
        if (ca != cb) return false;
    }
    return true;
}

bool ascii_contains_ci(std::string_view haystack, std::string_view needle) {
    if (needle.empty() || haystack.size() < needle.size()) return false;
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i)
        if (ascii_iequals(haystack.substr(i, needle.size()), needle)) return true;
    return false;
}

Event make_event(EventType type, SourceId source, PipeId pipe, std::any payload,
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

Event make_up_event(ConnId conn, TerminalId terminal) {
    return make_event(kTypeNetUp, SourceId(conn), kNoPipe, NetConnInfo{conn, terminal, 0},
                      &kTypeNetUp);
}

Event make_down_event(ConnId conn, TerminalId terminal, int32_t why) {
    return make_event(kTypeNetDown, SourceId(conn), kNoPipe, NetConnInfo{conn, terminal, why},
                      &kTypeNetDown);
}

Event make_head_event(ConnId conn, const HttpResponseHead& head) {
    return make_event(kTypeNetHttpHead, SourceId(conn), kNoPipe,
                      HttpHead{conn, head.status, head.headers}, &kTypeNetHttpHead);
}

Event make_text_event(ConnId conn, std::string chunk) {
    return make_event(kTypeNetText, SourceId(conn), kNoPipe, NetText{conn, std::move(chunk)},
                      &kTypeNetText);
}

Event make_end_event(ConnId conn, int32_t why, uint64_t bytes) {
    return make_event(kTypeNetTextEnd, SourceId(conn), kNoPipe, NetTextEnd{conn, why, bytes},
                      &kTypeNetTextEnd);
}

bool response_keep_alive(const HttpResponseHead& head) {
    bool close = false;
    bool keep = false;
    for (const auto& h : head.headers) {
        if (!ascii_iequals(h.name, "connection")) continue;
        if (ascii_contains_ci(h.value, "close")) close = true;
        if (ascii_contains_ci(h.value, "keep-alive")) keep = true;
    }
    if (close) return false;
    if (keep) return true;
    return head.http_1_1;
}

void close_fd(Net& net, ConnRecord& conn) {
    if (conn.fd < 0) return;
    disp::cancel_fd(net.d, conn.fd);
    ::shutdown(conn.fd, SHUT_RDWR);
    ::close(conn.fd);
    conn.fd = -1;
}

void cancel_timer(Timer& timer, TimerHandle& handle) {
    if (!handle) return;
    tmr::cancel(timer, handle);
    handle = 0;
}

void clear_write_locked(ConnRecord& conn) {

    conn.writing = false;
    conn.write_offset = 0;
    conn.wq.clear();
}

int connect_tcp(std::string_view host, uint16_t port, uint64_t timeout_ns, int32_t& err) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    const std::string port_text = std::to_string(port);
    if (::getaddrinfo(std::string(host).c_str(), port_text.c_str(), &hints, &res) != 0) {
        err = int32_t(NetErr::kBroken);
        return -1;
    }
    const int timeout_ms =
        timeout_ns == 0
            ? -1
            : int(std::min<uint64_t>(timeout_ns / 1'000'000, uint64_t(std::numeric_limits<int>::max())));
    int fd = -1;
    for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
        fd = ::socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0) continue;
        const int flags = ::fcntl(fd, F_GETFL, 0);
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        if (::connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            err = 0;
            break;
        }
        if (errno == EINPROGRESS) {
            pollfd pfd{fd, POLLOUT, 0};
            const pollany::Result result = pollany::any(std::span{&pfd, 1}, -1, timeout_ms);
            if (result == pollany::Result::kReady) {
                int so_error = 0;
                socklen_t len = sizeof so_error;
                ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &len);
                if (so_error == 0) {
                    err = 0;
                    break;
                }
                err = int32_t(NetErr::kBroken);
            } else if (result == pollany::Result::kTimeout) {
                err = int32_t(NetErr::kTimeout);
            } else {
                err = int32_t(NetErr::kBroken);
            }
        } else {
            err = int32_t(NetErr::kBroken);
        }
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    if (fd < 0 && err == 0) err = int32_t(NetErr::kBroken);
    return fd;
}

void emit_event(Net& net, ConnRecord& conn, Event ev) {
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

void arm_read_locked(Net& net, ConnRecord& conn) {
    if (conn.fd < 0 || conn.closed || conn.dead) return;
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

void arm_read_timer_locked(Net& net, ConnRecord& conn) {
    cancel_timer(net.timer, conn.read_th);
    if (!conn.in_flight || conn.timeout_ns == 0) return;
    Event tpl = make_event(kTypeNetReconnect, 0, net.inbox,
                           NetReconnectPayload{conn.id, NetTimerKind::kReadIdle},
                           &kTypeNetReconnect);
    conn.read_th = tmr::after(net.timer, conn.timeout_ns, std::move(tpl));
}

void schedule_reconnect_locked(Net& net, ConnRecord& conn) {
    if (conn.closed || conn.dead || net.stopped()) return;
    if (conn.shape == kFramed) return;
    if (conn.connect_in_progress || conn.connect_th != 0) return;
    if (net.backoff.empty()) net.backoff.push_back(Backoff{0, 1'000'000'000ull});
    const size_t index = std::min<size_t>(conn.backoff_step, net.backoff.size() - 1);
    const uint64_t delay = net.backoff[index].interval_ns;
    conn.backoff_step = uint32_t(std::min<size_t>(conn.backoff_step + 1, net.backoff.size() - 1));
    conn.state = ConnState::kConnecting;
    conn.up = false;
    doll::log::markf("net", "reconnect", "conn=%llu step=%zu delay_ms=%.1f",
                     (unsigned long long)conn.id, index, double(delay) / 1e6);
    Event tpl = make_event(kTypeNetReconnect, 0, net.inbox,
                           NetReconnectPayload{conn.id, NetTimerKind::kReconnect},
                           &kTypeNetReconnect);
    conn.connect_th = tmr::after(net.timer, delay, std::move(tpl));
}

void start_connect_locked(Net& net, ConnRecord& conn) {
    if (conn.closed || conn.dead || net.stopped() || conn.connect_in_progress) return;
    cancel_timer(net.timer, conn.connect_th);
    conn.connect_in_progress = true;
    conn.state = ConnState::kConnecting;
    conn.up = false;

    const std::string addr = conn.addr;
    const uint64_t timeout_ns = conn.timeout_ns ? conn.timeout_ns : kDefaultConnectNs;
    const PipeId inbox = net.inbox;
    const ConnId conn_id = conn.id;
    auto state = net.tasks;
    {
        std::lock_guard lk(state->mu);
        ++state->outstanding;
    }
    disp::submit(net.d, Task{.fn = [state, addr, timeout_ns, inbox, conn_id] {
        int32_t err = 0;
        int fd = -1;
        if (const auto host_port = parse_host_port(addr)) {
            fd = connect_tcp(host_port->host, host_port->port, timeout_ns, err);
        } else {
            err = int32_t(NetErr::kBadStream);
        }
        if (!state->cancelled.load(std::memory_order_acquire)) {
            Event ev = make_event(kTypeNetConnectDone, 0, inbox,
                                  NetConnectDonePayload{conn_id, fd, err}, &kTypeNetConnectDone);
            disp::post(*state->d, std::move(ev));
        } else if (fd >= 0) {
            ::close(fd);
        }
        {
            std::lock_guard lk(state->mu);
            --state->outstanding;
            state->cv.notify_all();
        }
    }});
}

void submit_write_locked(Net& net, ConnRecord& conn) {
    OpCtx op{};
    op.kind = IoKind::kSocketWrite;
    op.fd = conn.fd;
    op.source = SourceId(conn.id);
    op.pipe = net.inbox;
    op.buf = conn.write_buf.data() + conn.write_offset;
    op.len = conn.write_buf.size() - conn.write_offset;
    op.row = &kOpUringIo;
    disp::submit_op(net.d, op);
}

void start_next_write_locked(Net& net, ConnRecord& conn) {
    if (conn.writing || conn.wq.empty() || conn.fd < 0 || conn.closed || conn.dead) return;
    conn.write_buf = std::move(conn.wq.front().data);
    conn.wq.pop_front();
    conn.write_offset = 0;
    conn.writing = true;
    submit_write_locked(net, conn);
}

enum class WriteAdmission { kPush, kDropNew, kReject };

WriteAdmission admit_write(ConnRecord& conn, Qos qos) {
    if (conn.wq.size() < conn.wq_limit) return WriteAdmission::kPush;
    if (qos == Qos::kDropCount) {
        conn.write_drops++;
        return WriteAdmission::kDropNew;
    }
    if (qos == Qos::kKeepLatest) {
        auto it = std::find_if(conn.wq.begin(), conn.wq.end(),
                               [](const QueuedWrite& item) {
                                   return item.qos == Qos::kKeepLatest;
                               });
        if (it == conn.wq.end()) return WriteAdmission::kReject;
        conn.wq.erase(it);
        conn.write_drops++;
        return WriteAdmission::kPush;
    }
    return WriteAdmission::kReject;
}

bool enqueue_write_locked(Net& net, ConnRecord& conn, std::string data, Qos qos) {
    if (conn.closed || conn.dead || conn.fd < 0) return false;
    const WriteAdmission admission = admit_write(conn, qos);
    if (admission == WriteAdmission::kDropNew) return true;
    if (admission == WriteAdmission::kReject) return false;
    conn.wq.push_back(QueuedWrite{std::move(data), qos});
    start_next_write_locked(net, conn);
    return true;
}

void start_request_locked(Net& net, ConnRecord& conn, std::string encoded) {
    conn.http = HttpReadState{};
    conn.in_flight = true;
    conn.body_bytes = 0;
    conn.keep_alive = true;
    conn.pending.reset();
    conn.state = ConnState::kRequestSent;
    arm_read_timer_locked(net, conn);
    (void)enqueue_write_locked(net, conn, std::move(encoded), Qos::kBlock);
}

void finish_response_locked(Net& net, ConnRecord& conn, int32_t why) {
    cancel_timer(net.timer, conn.read_th);
    emit_event(net, conn, make_end_event(conn.id, why, conn.body_bytes));
    const bool keep = why == 0 && conn.http.head.has_value() &&
                      response_keep_alive(*conn.http.head);
    conn.in_flight = false;
    conn.body_bytes = 0;
    conn.http = HttpReadState{};
    conn.state = ConnState::kIdle;
    if (!keep) {
        close_fd(net, conn);
        conn.up = false;
    }
}

void fail_stream_locked(Net& net, ConnRecord& conn, NetErr why) {
    cancel_timer(net.timer, conn.read_th);
    if (conn.in_flight)
        emit_event(net, conn, make_end_event(conn.id, int32_t(why), conn.body_bytes));
    emit_event(net, conn, make_down_event(conn.id, conn.terminal, int32_t(why)));
    conn.in_flight = false;
    conn.body_bytes = 0;
    conn.http = HttpReadState{};
    conn.up = false;
    conn.state = ConnState::kIdle;
    clear_write_locked(conn);
    close_fd(net, conn);
}

void process_body_locked(Net& net, ConnRecord& conn, std::string_view bytes) {
    if (!conn.in_flight || conn.closed) return;
    switch (conn.http.form) {
    case BodyForm::kChunked: {
        auto decoded = decode_chunked(conn.http.chunk, bytes);
        if (!decoded) {
            fail_stream_locked(net, conn, decoded.error());
            return;
        }
        if (!decoded->empty()) {
            conn.body_bytes += decoded->size();
            if (conn.body_bytes > kMaxHttpBodyBytes) {
                fail_stream_locked(net, conn, NetErr::kTooLarge);
                return;
            }
            emit_event(net, conn, make_text_event(conn.id, std::move(*decoded)));
        }
        if (conn.http.chunk.done) finish_response_locked(net, conn, int32_t(NetErr::kOk));
        return;
    }
    case BodyForm::kContentLength: {
        const uint64_t length =
            conn.http.head && conn.http.head->content_length ? *conn.http.head->content_length : 0;
        const uint64_t remaining = length > conn.http.received ? length - conn.http.received : 0;
        const size_t take = size_t(std::min<uint64_t>(remaining, bytes.size()));
        if (take > 0) {
            conn.body_bytes += take;
            conn.http.received += take;
            if (conn.body_bytes > kMaxHttpBodyBytes) {
                fail_stream_locked(net, conn, NetErr::kTooLarge);
                return;
            }
            emit_event(net, conn, make_text_event(conn.id, std::string(bytes.substr(0, take))));
        }
        if (conn.http.received >= length) finish_response_locked(net, conn, int32_t(NetErr::kOk));
        return;
    }
    case BodyForm::kEof:
        if (!bytes.empty()) {
            conn.body_bytes += bytes.size();
            if (conn.body_bytes > kMaxHttpBodyBytes) {
                fail_stream_locked(net, conn, NetErr::kTooLarge);
                return;
            }
            emit_event(net, conn, make_text_event(conn.id, std::string(bytes)));
        }
        return;
    }
}

void process_head_locked(Net& net, ConnRecord& conn, std::string_view input) {
    conn.http.head_buf.append(input);
    auto parsed = parse_http_head(conn.http.head_buf);
    if (!parsed) {
        fail_stream_locked(net, conn, parsed.error());
        return;
    }
    if (!*parsed) return;
    HttpResponseHead head = std::move(**parsed);
    const size_t head_bytes = head.head_bytes;
    conn.http.form = body_form(head);
    conn.http.head = std::move(head);
    conn.http.head_done = true;
    conn.http.received = 0;
    emit_event(net, conn, make_head_event(conn.id, *conn.http.head));
    std::string rest;
    if (conn.http.head_buf.size() > head_bytes) {
        rest.assign(conn.http.head_buf.data() + head_bytes,
                    conn.http.head_buf.size() - head_bytes);
    }
    conn.http.head_buf.clear();
    conn.state = ConnState::kReadingBody;
    if (conn.http.head->status >= 100 && conn.http.head->status < 200) {

        fail_stream_locked(net, conn, NetErr::kBadStream);
        return;
    }
    if (conn.http.head->status >= 300 && conn.http.head->status < 400 &&
        conn.http.head->status != 304) {

        fail_stream_locked(net, conn, NetErr::kBadStream);
        return;
    }
    if (conn.http.head->status == 204 || conn.http.head->status == 304) {
        finish_response_locked(net, conn, int32_t(NetErr::kOk));
        return;
    }
    if (!rest.empty()) process_body_locked(net, conn, rest);
    if (conn.in_flight && conn.http.head && conn.http.form == BodyForm::kContentLength &&
        conn.http.head->content_length &&
        conn.http.received >= *conn.http.head->content_length) {
        finish_response_locked(net, conn, int32_t(NetErr::kOk));
    }
}

void process_input_locked(Net& net, ConnRecord& conn, std::string_view input) {
    if (!conn.http.head_done) {
        process_head_locked(net, conn, input);
        return;
    }
    process_body_locked(net, conn, input);
}

void handle_eof_locked(Net& net, ConnRecord& conn) {
    if (conn.shape == kFramed) {
        teardown_terminal_locked(net, conn, int32_t(NetErr::kClosed));
        return;
    }
    if (conn.in_flight) {
        if (conn.http.head && conn.http.form == BodyForm::kEof) {
            finish_response_locked(net, conn, int32_t(NetErr::kOk));
            if (!conn.closed && conn.fd >= 0) {
                close_fd(net, conn);
                conn.up = false;
            }
            return;
        }
        fail_stream_locked(net, conn, NetErr::kBroken);
        return;
    }

    emit_event(net, conn, make_down_event(conn.id, conn.terminal, int32_t(NetErr::kBroken)));
    clear_write_locked(conn);
    close_fd(net, conn);
    conn.up = false;
    conn.state = ConnState::kIdle;
    if (!conn.closed) schedule_reconnect_locked(net, conn);
}

void handle_transport_error_locked(Net& net, ConnRecord& conn, int32_t why) {
    const int32_t code = why == int32_t(NetErr::kTimeout) ? int32_t(NetErr::kTimeout)
                                                          : int32_t(NetErr::kBroken);
    if (conn.shape == kFramed) {
        teardown_terminal_locked(net, conn, code);
        return;
    }
    if (conn.in_flight) {
        fail_stream_locked(net, conn, NetErr(code));
        return;
    }
    emit_event(net, conn, make_down_event(conn.id, conn.terminal, code));
    clear_write_locked(conn);
    close_fd(net, conn);
    conn.up = false;
    conn.state = ConnState::kIdle;
    if (!conn.closed) schedule_reconnect_locked(net, conn);
}

ConnRecord* find_locked(Net& net, ConnId id) {
    auto it = net.conns.find(id);
    return it == net.conns.end() ? nullptr : it->second.get();
}

void rewrite_conn(Event& ev, ConnId local) {
    if (auto* info = std::any_cast<NetConnInfo>(&ev.payload)) info->conn = local;
    else if (auto* text = std::any_cast<NetText>(&ev.payload)) text->conn = local;
    else if (auto* head = std::any_cast<HttpHead>(&ev.payload)) head->conn = local;
    else if (auto* end = std::any_cast<NetTextEnd>(&ev.payload)) end->conn = local;
    ev.source = SourceId(local);
}

void post_client_event_locked(Net& net, ConnRecord& conn, Event ev) {
    rewrite_conn(ev, conn.id);
    ev.pipe = conn.events;
    if (conn.events != kNoPipe) disp::post(net.d, std::move(ev));
}

void client_fail_conn_locked(Net& net, ConnRecord& conn, int32_t why) {
    if (conn.closed) return;
    conn.closed = true;
    conn.up = false;
    conn.in_flight = false;
    conn.state = ConnState::kClosed;
    conn.pending.reset();
    post_client_event_locked(net, conn, make_down_event(conn.id, conn.terminal, why));
}

void client_fail_all_locked(Net& net, int32_t why) {
    for (auto& [id, conn] : net.conns) {
        (void)id;
        client_fail_conn_locked(net, *conn, why);
    }
    for (auto& [id, waiter] : net.client_waiters) {
        (void)id;
        std::lock_guard wl(waiter->mu);
        waiter->ok = false;
        waiter->done = true;
        waiter->cv.notify_all();
    }
    net.client_waiters.clear();
    net.client_early.clear();
    net.client_early_responses.clear();
}

RequestId client_request_impl(Net&, ClientRpcKind, ConnId, std::string, uint64_t);
void client_send_http_rpc_locked(Net&, ConnRecord&, const HttpRequestSpec&);
void client_rpc_done_locked(Net&, const ClientRpc&, const IpcMessageView&);

RequestId client_request_impl(Net& net, ClientRpcKind kind, ConnId local, std::string body,
                                uint64_t timeout_ns) {
    if (net.hub == 0) return 0;
    IpcMessage message{};
    message.body = std::move(body);
    const RequestId id = ipc::request(net.ipc, net.hub, std::move(message), net.inbox,
                                      timeout_ns);
    if (id == 0) return 0;
    net.client_rpcs[id] = ClientRpc{kind, local};
    if (auto it = net.client_early_responses.find(id); it != net.client_early_responses.end()) {
        IpcMessageView view = std::move(it->second);
        net.client_early_responses.erase(it);
        auto rpc_it = net.client_rpcs.find(id);
        if (rpc_it != net.client_rpcs.end()) {
            const ClientRpc rpc = rpc_it->second;
            net.client_rpcs.erase(rpc_it);
            client_rpc_done_locked(net, rpc, view);
        }
    }
    return id;
}

void client_send_http_rpc_locked(Net& net, ConnRecord& conn, const HttpRequestSpec& spec) {
    if (conn.server_conn == 0) {
        client_fail_conn_locked(net, conn, int32_t(NetErr::kBroken));
        return;
    }
    NetRpcCall call;
    call.op = NetRpcCall::Op::kSendHttp;
    call.conn = conn.server_conn;
    call.spec = spec;
    if (client_request_impl(net, ClientRpcKind::kSendHttp, conn.id,
                              encode_net_rpc_request(call), 30'000'000'000ull) == 0) {
        client_fail_conn_locked(net, conn, int32_t(NetErr::kBroken));
        return;
    }
    if (!conn.closed) conn.in_flight = true;
}

void client_rpc_done_locked(Net& net, const ClientRpc& rpc, const IpcMessageView& view) {
    auto it = net.conns.find(rpc.local);
    if (it == net.conns.end()) return;
    ConnRecord& conn = *it->second;
    if (conn.closed || conn.dead) return;
    if (view.head.error_code != 0) {
        client_fail_conn_locked(net, conn, int32_t(NetErr::kBroken));
        return;
    }
    const auto response = parse_net_rpc_response(view.body);
    if (!response || !response->ok) {
        client_fail_conn_locked(net, conn, int32_t(NetErr::kBroken));
        return;
    }
    switch (rpc.kind) {
    case ClientRpcKind::kConnect: {
        conn.server_conn = response->conn;
        conn.state = ConnState::kIdle;
        if (auto early = net.client_early.find(conn.server_conn);
            early != net.client_early.end()) {
            auto queued = std::move(early->second);
            net.client_early.erase(early);
            for (Event& ev : queued) post_client_event_locked(net, conn, std::move(ev));
        }
        if (conn.pending) {
            PendingHttp pending = std::move(*conn.pending);
            conn.pending.reset();
            client_send_http_rpc_locked(net, conn, pending.spec);
        }
        return;
    }
    case ClientRpcKind::kSendHttp:
    case ClientRpcKind::kSendText:
    case ClientRpcKind::kSendMessage:
    case ClientRpcKind::kClose:
        return;
    }
}

ConnId client_connect(Net& net, const std::string& addr, uint8_t shape, PipeId events,
                      uint64_t timeout_ns) {
    std::lock_guard lk(net.mu);
    if (net.stopped()) return 0;
    const ConnId local = net.next_conn++;
    auto record = std::make_unique<ConnRecord>();
    record->id = local;
    record->shape = shape;
    record->addr = addr;
    record->events = events != kNoPipe ? events : net.client_events;
    record->state = ConnState::kConnecting;
    ConnRecord& ref = *record;
    net.conns.emplace(local, std::move(record));
    if (net.hub == 0) {
        client_fail_conn_locked(net, ref, int32_t(NetErr::kBroken));
        return local;
    }
    NetRpcCall call;
    call.op = NetRpcCall::Op::kConnect;
    call.addr = addr;
    call.shape = shape;
    call.events = ref.events;
    call.timeout_ns = timeout_ns;
    if (client_request_impl(net, ClientRpcKind::kConnect, local,
                              encode_net_rpc_request(call),
                              timeout_ns ? timeout_ns + 2'000'000'000ull
                                         : 30'000'000'000ull) == 0)
        client_fail_conn_locked(net, ref, int32_t(NetErr::kBroken));
    return local;
}

bool client_send_text(Net& net, ConnId local, std::string_view text) {
    std::lock_guard lk(net.mu);
    ConnRecord* conn = find_locked(net, local);
    if (!conn || net.stopped() || conn->closed || conn->dead || conn->server_conn == 0)
        return false;
    NetRpcCall call;
    call.op = NetRpcCall::Op::kSendText;
    call.conn = conn->server_conn;
    call.text = std::string(text);
    if (client_request_impl(net, ClientRpcKind::kSendText, local,
                              encode_net_rpc_request(call), 30'000'000'000ull) == 0) {
        client_fail_conn_locked(net, *conn, int32_t(NetErr::kBroken));
        return false;
    }
    return true;
}

bool client_send_http(Net& net, ConnId local, const HttpRequestSpec& spec) {
    std::lock_guard lk(net.mu);
    ConnRecord* conn = find_locked(net, local);
    if (!conn || net.stopped() || conn->closed || conn->dead) return false;
    if (conn->pending || conn->in_flight) return false;
    if (conn->server_conn == 0) {
        conn->pending = PendingHttp{spec, {}};
        return true;
    }
    client_send_http_rpc_locked(net, *conn, spec);
    return !conn->closed;
}

bool client_close(Net& net, ConnId local) {
    std::lock_guard lk(net.mu);
    ConnRecord* conn = find_locked(net, local);
    if (!conn || conn->closed) return false;
    const bool was_live = conn->up || conn->in_flight || conn->pending.has_value();
    conn->closed = true;
    conn->up = false;
    conn->in_flight = false;
    conn->state = ConnState::kClosed;
    conn->pending.reset();
    if (conn->server_conn != 0) {
        NetRpcCall call;
        call.op = NetRpcCall::Op::kClose;
        call.conn = conn->server_conn;
        client_request_impl(net, ClientRpcKind::kClose, local, encode_net_rpc_request(call),
                              30'000'000'000ull);
    }
    if (was_live)
        post_client_event_locked(net, *conn,
                                 make_down_event(conn->id, conn->terminal,
                                                 int32_t(NetErr::kClosed)));
    return true;
}

void on_client_notify(Net& net, const Event& ev) {
    const auto view = std::any_cast<IpcMessageView>(ev.payload);
    auto decoded = decode_net_event_envelope(view.body);
    if (!decoded) return;
    ConnId server = 0;
    if (auto* info = std::any_cast<NetConnInfo>(&decoded->payload)) server = info->conn;
    else if (auto* text = std::any_cast<NetText>(&decoded->payload)) server = text->conn;
    else if (auto* head = std::any_cast<HttpHead>(&decoded->payload)) server = head->conn;
    else if (auto* end = std::any_cast<NetTextEnd>(&decoded->payload)) server = end->conn;
    if (server == 0) return;

    std::lock_guard lk(net.mu);
    ConnRecord* conn = nullptr;
    for (auto& [id, record] : net.conns) {
        (void)id;
        if (record->server_conn == server) {
            conn = record.get();
            break;
        }
    }
    if (!conn) {
        if (net.client_early.size() < 64)
            net.client_early[server].push_back(std::move(*decoded));
        return;
    }
    if (conn->closed) return;
    if (decoded->type == EventType(kTypeNetUp)) {
        conn->up = true;
        conn->state = ConnState::kIdle;
    } else if (decoded->type == EventType(kTypeNetTextEnd)) {
        conn->in_flight = false;
        conn->state = ConnState::kIdle;
    } else if (decoded->type == EventType(kTypeNetDown)) {
        conn->up = false;
        conn->in_flight = false;
        conn->state = ConnState::kIdle;
        conn->closed = true;
    }
    post_client_event_locked(net, *conn, std::move(*decoded));
}

}

RequestId client_request_locked(Net& net, ClientRpcKind kind, ConnId local, std::string body,
                                uint64_t timeout_ns) {
    return client_request_impl(net, kind, local, std::move(body), timeout_ns);
}

}

Net::Net(Dispatcher& dispatcher, Timer& timer_endpoint, Ipc& ipc_endpoint)
    : d(dispatcher),
      timer(timer_endpoint),
      ipc(ipc_endpoint),
      backoff{{0, 1'000'000'000ull},
              {1, 2'000'000'000ull},
              {2, 4'000'000'000ull},
              {3, 8'000'000'000ull},
              {4, 30'000'000'000ull}},
      tasks(std::make_shared<net::ConnectTaskState>()) {
    tasks->d = &d;
}

Net::~Net() { net::stop(*this); }

void NetDeleter::operator()(Net* p) const { delete p; }

namespace net {

NetPtr create(Dispatcher& d, Timer& t, Ipc& ipc) {
    NetPtr net(new Net(d, t, ipc));
    net->inbox = disp::open_pipe(d, [raw = net.get()](const Event& ev) { on_net_event(*raw, ev); });
    return net;
}

PipeId inbox(Net& net) { return net.inbox; }

void serve(Net& net) { net.rpc_ready.store(true, std::memory_order_release); }

void set_mock(Net& net, std::string reply) {
    std::lock_guard lk(net.mu);
    net.mock = true;
    net.mock_reply = std::move(reply);
}

NetPtr open_client(Dispatcher& d, Timer& t, Ipc& ipc) {
    NetPtr net(new Net(d, t, ipc));
    net->client = true;
    net->inbox = disp::open_pipe(d, [raw = net.get()](const Event& ev) {
        on_client_rpc_event(*raw, ev);
    });
    return net;
}

void set_client_events(Net& net, PipeId events) {
    std::lock_guard lk(net.mu);
    net.client_events = events;
    for (auto& [id, record] : net.conns) {
        (void)id;
        if (record->events == kNoPipe) record->events = events;
    }
}

void bind_hub(Net& net, PeerId hub) {
    std::lock_guard lk(net.mu);
    net.hub = hub;
}

bool is_client(Net& net) { return net.client; }

void fail_all(Net& net, int32_t why) {
    std::lock_guard lk(net.mu);
    if (net.client) {
        client_fail_all_locked(net, why);
        return;
    }
    for (auto& [id, conn] : net.conns) {
        (void)id;
        if (conn->closed) continue;
        conn->closed = true;
        conn->up = false;
        conn->in_flight = false;
        conn->state = ConnState::kClosed;
        emit_event(net, *conn, make_down_event(conn->id, conn->terminal, why));
        close_fd(net, *conn);
    }
}

void on_client_event(Net& net, const Event& ev) {
    if (ev.type == EventType(kTypeIpcBroken)) {
        std::lock_guard lk(net.mu);
        client_fail_all_locked(net, int32_t(NetErr::kBroken));
        return;
    }
    if (ev.type == EventType(kTypeIpcResponse)) {
        on_client_rpc_event(net, ev);
        return;
    }
    if (ev.type != EventType(kTypeIpcNotify)) return;
    on_client_notify(net, ev);
}

ConnId connect(Net& net, const std::string& addr, uint8_t shape, PipeId events,
               uint64_t timeout_ns) {
    if (net.client) return client_connect(net, addr, shape, events, timeout_ns);
    return connect_impl(net, addr, shape, events, timeout_ns, 0);
}

ConnId connect_impl(Net& net, const std::string& addr, uint8_t shape, PipeId events,
                    uint64_t timeout_ns, PeerId rpc_peer) {
    if (net.stopped()) return 0;
    if (shape != kHttpStream && shape != kTextStream) return 0;

    if (net.mock) {
        std::lock_guard lk(net.mu);
        const ConnId id = net.next_conn++;
        auto record = std::make_unique<ConnRecord>();
        record->id = id;
        record->shape = shape;
        record->events = events;
        record->rpc_peer = rpc_peer;
        record->addr = addr;
        record->timeout_ns = timeout_ns ? timeout_ns : kDefaultReadIdleNs;
        record->up = true;
        record->state = ConnState::kIdle;
        ConnRecord& ref = *record;
        net.conns.emplace(id, std::move(record));
        emit_event(net, ref, make_up_event(id, 0));
        return id;
    }

    const auto host_port = parse_host_port(addr);
    if (!host_port) return 0;

    ConnId id = 0;
    {
        std::lock_guard lk(net.mu);
        id = net.next_conn++;
        auto record = std::make_unique<ConnRecord>();
        record->id = id;
        record->shape = shape;
        record->events = events;
        record->rpc_peer = rpc_peer;
        record->addr = addr;
        record->host_header = host_port->host + ":" + std::to_string(host_port->port);
        record->timeout_ns = timeout_ns ? timeout_ns : kDefaultReadIdleNs;
        record->state = ConnState::kConnecting;
        ConnRecord& ref = *record;
        net.conns.emplace(id, std::move(record));
        start_connect_locked(net, ref);
    }
    return id;
}

SendOutcome send_text_outcome(Net& net, ConnId conn, std::string_view text) {
    std::lock_guard lk(net.mu);
    ConnRecord* record = find_locked(net, conn);
    if (!record || net.stopped() || record->closed || record->dead || !record->up ||
        record->fd < 0)
        return SendOutcome::kBroken;
    if (record->shape != kTextStream) return SendOutcome::kRejected;
    if (net.mock) {
        emit_event(net, *record, make_text_event(record->id, std::string(text)));
        return SendOutcome::kOk;
    }
    return enqueue_write_locked(net, *record, std::string(text), Qos::kBlock)
               ? SendOutcome::kOk
               : SendOutcome::kBusy;
}

bool send_text(Net& net, ConnId conn, std::string_view text) {
    if (net.client) return client_send_text(net, conn, text);
    return send_text_outcome(net, conn, text) == SendOutcome::kOk;
}

SendOutcome send_http_outcome(Net& net, ConnId conn, const HttpRequestSpec& spec) {
    std::lock_guard lk(net.mu);
    ConnRecord* record = find_locked(net, conn);
    if (!record || net.stopped() || record->closed || record->dead)
        return SendOutcome::kBroken;
    if (record->shape != kHttpStream) return SendOutcome::kRejected;
    if (record->pending || record->in_flight || record->writing || !record->wq.empty())
        return SendOutcome::kBusy;

    if (net.mock) {
        nlohmann::json body;
        body["choices"] = nlohmann::json::array({{{"delta", {{"content", net.mock_reply}}}}});
        const std::string sse = "data: " + body.dump() + "\n\ndata: [DONE]\n\n";
        HttpHead head{record->id, 200,
                      {HttpHeader{"Content-Type", "text/event-stream"}}};
        emit_event(net, *record,
                   make_event(kTypeNetHttpHead, SourceId(record->id), kNoPipe, head,
                              &kTypeNetHttpHead));
        emit_event(net, *record, make_text_event(record->id, sse));
        emit_event(net, *record,
                   make_end_event(record->id, 0, uint64_t(sse.size())));
        record->state = ConnState::kIdle;
        return SendOutcome::kOk;
    }

    auto encoded = encode_http_request(spec, record->host_header, true);
    if (!encoded) return SendOutcome::kRejected;

    if (record->up && record->fd >= 0) {
        start_request_locked(net, *record, std::move(*encoded));
        return SendOutcome::kOk;
    }
    record->pending = PendingHttp{spec, std::move(*encoded)};
    if (!record->connect_in_progress && record->connect_th == 0)
        start_connect_locked(net, *record);
    return SendOutcome::kOk;
}

bool send_http(Net& net, ConnId conn, const HttpRequestSpec& spec) {
    if (net.client) return client_send_http(net, conn, spec);
    return send_http_outcome(net, conn, spec) == SendOutcome::kOk;
}

bool close_conn(Net& net, ConnId conn) {
    if (net.client) return client_close(net, conn);
    std::lock_guard lk(net.mu);
    ConnRecord* record = find_locked(net, conn);
    if (!record || record->closed) return false;
    const bool was_live = record->up || record->in_flight;
    record->closed = true;
    record->up = false;
    record->state = ConnState::kClosed;
    record->in_flight = false;
    record->pending.reset();
    clear_write_locked(*record);
    cancel_timer(net.timer, record->connect_th);
    cancel_timer(net.timer, record->read_th);
    close_fd(net, *record);
    if (was_live)
        emit_event(net, *record,
                   make_down_event(record->id, record->terminal, int32_t(NetErr::kClosed)));
    return true;
}

void stop(Net& net) {
    if (!net.running.exchange(false)) return;
    if (net.client) {
        {
            std::lock_guard lk(net.mu);
            client_fail_all_locked(net, int32_t(NetErr::kBroken));
            net.client_rpcs.clear();
            net.client_early.clear();
        }
        if (net.inbox != kNoPipe) {
            disp::close_pipe(net.d, net.inbox);
            net.inbox = kNoPipe;
        }
        return;
    }
    net.tasks->cancelled.store(true, std::memory_order_release);
    stop_listen(net);
    {
        std::lock_guard lk(net.mu);
        for (auto& [id, record] : net.conns) {
            (void)id;
            cancel_timer(net.timer, record->connect_th);
            cancel_timer(net.timer, record->read_th);
            record->closed = true;
            record->dead = true;
            close_fd(net, *record);
        }
    }
    {
        std::unique_lock lk(net.tasks->mu);
        net.tasks->cv.wait_for(lk, std::chrono::milliseconds(2000),
                               [&] { return net.tasks->outstanding == 0; });
    }
    if (net.inbox != kNoPipe) {
        disp::close_pipe(net.d, net.inbox);
        net.inbox = kNoPipe;
    }
    net.rpc_ready.store(false, std::memory_order_release);
}

void on_connect_done(Net& net, const Event& ev) {
    const auto payload = std::any_cast<NetConnectDonePayload>(ev.payload);
    std::lock_guard lk(net.mu);
    ConnRecord* record = find_locked(net, payload.conn);
    if (!record) {
        if (payload.fd >= 0) ::close(payload.fd);
        return;
    }
    record->connect_in_progress = false;
    if (record->closed || record->dead || net.stopped()) {
        if (payload.fd >= 0) ::close(payload.fd);
        return;
    }
    if (payload.err != 0 || payload.fd < 0) {
        if (payload.fd >= 0) ::close(payload.fd);
        schedule_reconnect_locked(net, *record);
        return;
    }

    record->fd = payload.fd;
    record->up = true;
    record->dead = false;
    record->state = ConnState::kIdle;
    record->backoff_step = 0;
    record->http = HttpReadState{};
    record->in_flight = false;
    record->body_bytes = 0;
    cancel_timer(net.timer, record->connect_th);
    emit_event(net, *record, make_up_event(record->id, record->terminal));
    arm_read_locked(net, *record);
    if (record->pending) {
        PendingHttp pending = std::move(*record->pending);
        record->pending.reset();
        start_request_locked(net, *record, std::move(pending.encoded));
    }
}

void on_write_done(Net& net, const Event& ev) {
    const auto io = std::any_cast<IoResult>(ev.payload);
    std::lock_guard lk(net.mu);
    ConnRecord* record = find_locked(net, ConnId(ev.source));
    if (!record || record->closed || record->dead || record->fd < 0) return;
    if (io.err != 0) {
        handle_transport_error_locked(net, *record, io.err);
        return;
    }
    if (io.bytes == 0) {
        handle_transport_error_locked(net, *record, int32_t(NetErr::kBroken));
        return;
    }
    record->write_offset += io.bytes;
    if (record->write_offset < record->write_buf.size()) {
        submit_write_locked(net, *record);
        return;
    }
    record->writing = false;
    record->write_offset = 0;
    if (!record->wq.empty()) {
        start_next_write_locked(net, *record);
        return;
    }
    if (record->shape == kHttpStream && record->state == ConnState::kRequestSent)
        record->state = ConnState::kReadingHead;
}

void on_read_done(Net& net, const Event& ev) {
    const auto io = std::any_cast<IoResult>(ev.payload);
    std::lock_guard lk(net.mu);
    ConnRecord* record = find_locked(net, ConnId(ev.source));
    if (!record || record->closed || record->dead || record->fd < 0) return;
    if (io.err != 0) {
        handle_transport_error_locked(net, *record, io.err);
        return;
    }
    if (io.bytes == 0) {
        handle_eof_locked(net, *record);
        return;
    }

    const std::string_view incoming(reinterpret_cast<const char*>(record->read_buf.data()),
                                    io.bytes);
    if (record->shape == kHttpStream) {
        process_input_locked(net, *record, incoming);
    } else if (record->shape == kFramed) {
        on_terminal_read_locked(net, *record, incoming);
    } else {
        emit_event(net, *record, make_text_event(record->id, std::string(incoming)));
    }

    if (!record->closed && !record->dead && record->fd >= 0) {
        arm_read_timer_locked(net, *record);
        arm_read_locked(net, *record);
    }
}

void on_broken(Net& net, const Event& ev) {
    const auto io = std::any_cast<IoResult>(ev.payload);
    std::lock_guard lk(net.mu);
    ConnRecord* record = find_locked(net, ConnId(ev.source));
    if (!record || record->closed || record->dead) return;
    handle_transport_error_locked(net, *record, io.err);
}

void on_reconnect(Net& net, const Event& ev) {
    const auto payload = std::any_cast<NetReconnectPayload>(ev.payload);
    std::lock_guard lk(net.mu);
    ConnRecord* record = find_locked(net, payload.conn);
    if (!record || record->closed || record->dead || net.stopped()) return;
    if (payload.kind == NetTimerKind::kReadIdle) {
        record->read_th = 0;
        if (!record->in_flight) return;
        fail_stream_locked(net, *record, NetErr::kTimeout);
        return;
    }
    record->connect_th = 0;
    if (record->connect_in_progress) return;
    start_connect_locked(net, *record);
}

void on_client_rpc_event(Net& net, const Event& ev) {
    if (ev.type == EventType(kTypeIpcBroken)) {
        std::lock_guard lk(net.mu);
        client_fail_all_locked(net, int32_t(NetErr::kBroken));
        return;
    }
    if (ev.type != EventType(kTypeIpcResponse)) return;
    const auto view = std::any_cast<IpcMessageView>(ev.payload);
    std::lock_guard lk(net.mu);
    auto it = net.client_rpcs.find(view.head.request_id);
    if (it == net.client_rpcs.end()) {
        if (net.client_early_responses.size() < 64)
            net.client_early_responses.emplace(view.head.request_id, view);
        return;
    }
    const ClientRpc rpc = it->second;
    if (rpc.kind == ClientRpcKind::kSendMessage) {
        if (auto waiter = net.client_waiters.find(view.head.request_id);
            waiter != net.client_waiters.end()) {
            std::lock_guard wl(waiter->second->mu);
            waiter->second->ok = view.head.error_code == 0;
            waiter->second->done = true;
            waiter->second->cv.notify_all();
        }
    }
    net.client_rpcs.erase(it);
    client_rpc_done_locked(net, rpc, view);
}

void on_net_event(Net& net, const Event& ev) {
    with(ev, {
        {kTypeIoReadDone,    [&](const Event& e) { on_read_done(net, e); }},
        {kTypeIoWriteDone,   [&](const Event& e) { on_write_done(net, e); }},
        {kTypeError,         [&](const Event& e) { on_broken(net, e); }},
        {kTypeNetReconnect,  [&](const Event& e) { on_reconnect(net, e); }},
        {kTypeNetConnectDone,[&](const Event& e) { on_connect_done(net, e); }},
        {kTypeIpcRequest,    [&](const Event& e) {
             if (net.rpc_ready.load(std::memory_order_acquire)) on_net_rpc_request(net, e);
         }},
        {kTypeIpcDataReady,  [&](const Event& e) { on_voice_data(net, e); }},
    });
}

void set_backoff_rows(Net& net, std::span<const Backoff> rows) {
    std::lock_guard lk(net.mu);
    net.backoff.assign(rows.begin(), rows.end());
    if (net.backoff.empty()) net.backoff.push_back(Backoff{0, 10'000'000ull});
}

size_t conn_count(Net& net) {
    std::lock_guard lk(net.mu);
    return net.conns.size();
}

bool conn_up(Net& net, ConnId conn) {
    std::lock_guard lk(net.mu);
    const ConnRecord* record = find_locked(net, conn);
    return record && record->up;
}

int conn_fd(Net& net, ConnId conn) {
    std::lock_guard lk(net.mu);
    const ConnRecord* record = find_locked(net, conn);
    return record ? record->fd : -1;
}

bool conn_in_flight(Net& net, ConnId conn) {
    std::lock_guard lk(net.mu);
    const ConnRecord* record = find_locked(net, conn);
    return record && record->in_flight;
}

bool enqueue_write(Net& net, ConnRecord& conn, std::string data, Qos qos) {
    return enqueue_write_locked(net, conn, std::move(data), qos);
}

void start_next_write(Net& net, ConnRecord& conn) {
    start_next_write_locked(net, conn);
}

}
