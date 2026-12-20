#include <catch2/catch_test_macros.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstring>
#include <span>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "common/fixture.h"
#include "net.h"
#include "net_internal.h"

using namespace doll::test;

namespace {

constexpr TerminalId kTerminalId = 7;
constexpr uint32_t kTestSampleRate = 16000;
constexpr uint16_t kTestChannels = 1;
constexpr uint16_t kTestBitsPerSample = 16;
constexpr size_t   kVoiceQueueLimit = 2;
constexpr const char* kTerminalRegisterJson =
    R"({"source":"7","msg_type":"command","command":"hi","params":"{}","timestamp":1})";

VoiceMeta test_voice_meta(uint32_t sequence) {
    return VoiceMeta{kTestSampleRate, kTestChannels, kTestBitsPerSample, sequence, 0};
}

uint16_t reserve_free_port() {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    socklen_t len = sizeof addr;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
        ::close(fd);
        return 0;
    }
    const uint16_t port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

int connect_terminal(uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool send_all(int fd, std::span<const std::byte> data) {
    size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n = ::send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
        if (n <= 0) return false;
        offset += size_t(n);
    }
    return true;
}

bool read_exact(int fd, std::span<std::byte> data) {
    size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n = ::recv(fd, data.data() + offset, data.size() - offset, 0);
        if (n <= 0) return false;
        offset += size_t(n);
    }
    return true;
}

std::optional<net::Frame> read_frame(int fd) {
    std::array<std::byte, 12> head{};
    if (!read_exact(fd, head)) return std::nullopt;
    const uint32_t total = uint32_t(std::to_integer<uint8_t>(head[0])) << 24 |
                           uint32_t(std::to_integer<uint8_t>(head[1])) << 16 |
                           uint32_t(std::to_integer<uint8_t>(head[2])) << 8 |
                           uint32_t(std::to_integer<uint8_t>(head[3]));
    if (total < 12 || total > (1u << 20) + (16u << 20)) return std::nullopt;
    std::vector<std::byte> all(total);
    std::memcpy(all.data(), head.data(), head.size());
    if (!read_exact(fd, std::span<std::byte>(all).subspan(12))) return std::nullopt;
    auto frame = net::decode_frame(all);
    if (!frame) return std::nullopt;
    return std::move(*frame);
}

struct NetHarness {
    LoopFixture f;
    TimerPtr t;
    IpcPtr ip;
    NetPtr net;
    EventBox box;

    NetHarness() : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)),
                   net(net::create(*f.d, *t, *ip)), box(*f.d) {}
    ~NetHarness() {
        if (net) net::stop(*net);
    }
};

}

TEST_CASE("03：终端 listen 收帧 → 201 NetMessage，send_message/send_voice 回帧",
          "[03][net][terminal]") {
    struct Fx {
        std::unique_ptr<NetHarness> h;
        uint16_t port = 0;
        int fd = -1;
        bool connected = false;
        bool sent = false;
        bool accepted = false;
        bool message_seen = false;
        bool sent_message = false;
        bool sent_voice = false;
        std::optional<Event> message;
        std::optional<net::Frame> reply;
        std::optional<net::Frame> voice;
    };

    auto build_terminal = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<NetHarness>();
        fx->port = reserve_free_port();
        REQUIRE(fx->port != 0);
        net::listen(*fx->h->net, fx->port, fx->h->box.pipe());
        return fx;
    };
    auto run_terminal_roundtrip = [](Fx& fx) {
        fx.fd = connect_terminal(fx.port);
        fx.connected = fx.fd >= 0;
        if (!fx.connected) return;
        fx.accepted = wait_until([&] { return fx.h->box.count(kTypeNetUp) >= 1; }, ms(3000));
        timeval tv{2, 0};
        ::setsockopt(fx.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

        net::Frame inbound;
        inbound.json = R"({"source":"7","msg_type":"command","command":"hello","params":"{}","timestamp":1})";
        fx.sent = send_all(fx.fd, net::encode_frame(inbound));
        if (!fx.sent) return;
        fx.message_seen = wait_until([&] { return fx.h->box.count(kTypeNetMessage) >= 1; }, ms(3000));
        for (const auto& ev : fx.h->box.all())
            if (ev.type == EventType(kTypeNetMessage)) {
                fx.message = ev;
                break;
            }

        OutgoingMessage out{};
        out.target = 7;
        out.header = MessageHeader{"5", "event", 2};
        out.body = EventPayload{"reply", R"({"ok":true})"};
        fx.sent_message = net::send_message(*fx.h->net, out);
        fx.reply = read_frame(fx.fd);

        const std::vector<std::byte> pcm{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
        VoiceMeta meta{16000, 1, 16, 3, 1};
        fx.sent_voice = net::send_voice(*fx.h->net, 7, meta, pcm);
        fx.voice = read_frame(fx.fd);
    };
    auto expect_terminal_roundtrip = [](const Fx& fx) {
        REQUIRE(fx.connected);
        REQUIRE(fx.sent);
        REQUIRE(fx.accepted);
        REQUIRE(fx.message_seen);
        REQUIRE(fx.sent_message);
        REQUIRE(fx.sent_voice);
        REQUIRE(fx.message.has_value());
        const auto& message = std::any_cast<NetMessage>(fx.message->payload);
        REQUIRE(message.from == 7u);
        REQUIRE(message.header.msg_type == "command");
        REQUIRE(std::get<CommandPayload>(message.body).command == "hello");

        REQUIRE(fx.reply.has_value());
        auto reply = net::decode_message_json(fx.reply->json);
        REQUIRE(reply.has_value());
        REQUIRE(reply->from == 5u);
        REQUIRE(reply->header.msg_type == "event");
        REQUIRE(std::get<EventPayload>(reply->body).event_name == "reply");

        REQUIRE(fx.voice.has_value());
        TerminalId terminal = 0;
        auto meta = net::decode_voice_json(fx.voice->json, terminal);
        REQUIRE(meta.has_value());
        REQUIRE(terminal == 7u);
        REQUIRE(fx.voice->audio.size() == 4u);
    };

    auto fx = build_terminal();
    run_terminal_roundtrip(*fx);
    expect_terminal_roundtrip(*fx);
    if (fx->fd >= 0) ::close(fx->fd);
}

TEST_CASE("03：终端连接 EOF 即下线，不进出站重连", "[03][net][terminal]") {
    struct Fx {
        std::unique_ptr<NetHarness> h;
        uint16_t port = 0;
        int fd = -1;
        bool accepted = false;
        bool down = false;
        size_t up_count = 0;
        size_t down_count = 0;
        bool send_after_eof = true;
        std::optional<Event> net_down;
    };

    auto build_listening = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<NetHarness>();
        fx->port = reserve_free_port();
        REQUIRE(fx->port != 0);
        net::listen(*fx->h->net, fx->port, fx->h->box.pipe());
        return fx;
    };
    auto run_connect_then_eof = [](Fx& fx) {
        fx.fd = connect_terminal(fx.port);
        if (fx.fd < 0) return;
        fx.accepted = wait_until([&] { return fx.h->box.count(kTypeNetUp) >= 1; }, ms(3000));
        ::close(fx.fd);
        fx.fd = -1;
        fx.down = wait_until([&] { return fx.h->box.count(kTypeNetDown) >= 1; }, ms(3000));
        std::this_thread::sleep_for(ms(1200));
        fx.up_count = fx.h->box.count(kTypeNetUp);
        fx.down_count = fx.h->box.count(kTypeNetDown);
        for (const auto& ev : fx.h->box.all())
            if (ev.type == EventType(kTypeNetDown)) {
                fx.net_down = ev;
                break;
            }
        OutgoingMessage out{};
        out.target = 7;
        out.header = MessageHeader{"5", "event", 2};
        out.body = EventPayload{"reply", R"({"ok":true})"};
        fx.send_after_eof = net::send_message(*fx.h->net, out);
    };
    auto expect_offline_without_reconnect = [](const Fx& fx) {
        REQUIRE(fx.accepted);
        REQUIRE(fx.down);
        REQUIRE(fx.net_down.has_value());
        REQUIRE(std::any_cast<NetConnInfo>(fx.net_down->payload).why == int32_t(NetErr::kClosed));
        REQUIRE(fx.up_count == 1u);
        REQUIRE(fx.down_count == 1u);
        REQUIRE_FALSE(fx.send_after_eof);
    };

    auto fx = build_listening();
    run_connect_then_eof(*fx);
    expect_offline_without_reconnect(*fx);
}

namespace {

struct ClientTerminalHarness {
    LoopFixture f;
    TimerPtr t;
    IpcPtr ip;
    NetPtr server;
    NetPtr client;
    EventBox terminal_box;
    EventBox client_box;
    PipeId rpc_pipe = kNoPipe;
    std::string path;
    PeerId hub = 0;

    ClientTerminalHarness() : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)),
                              server(net::create(*f.d, *t, *ip)),
                              client(net::open_client(*f.d, *t, *ip)),
                              terminal_box(*f.d), client_box(*f.d) {
        path = "/tmp/doll-net-term-client-" + std::to_string(::getpid()) + ".sock";
        net::serve(*server);
        ipc::listen(*ip, path, net::inbox(*server));
        rpc_pipe = disp::open_pipe(*f.d, [this](const Event& ev) {
            net::on_client_event(*client, ev);
        });
        hub = ipc::connect(*ip, path, rpc_pipe);
        net::bind_hub(*client, hub);
        net::set_client_events(*client, client_box.pipe());
    }
    ~ClientTerminalHarness() {
        if (client) net::stop(*client);
        if (server) net::stop(*server);
        if (rpc_pipe != kNoPipe) disp::close_pipe(*f.d, rpc_pipe);
        if (ip) ipc::stop(*ip);
        ::unlink(path.c_str());
    }
};

}

TEST_CASE("03：客户端 send_message 同步等回执（有终端 true / 无终端 false）",
          "[03][net][terminal][rpc]") {
    struct Fx {
        std::unique_ptr<ClientTerminalHarness> h;
        uint16_t port = 0;
        int fd = -1;
        bool connected = false;
        bool accepted = false;
        bool sent = false;
        bool sent_known = false;
        bool sent_unknown = true;
        std::optional<net::Frame> frame;
    };

    auto build_client_terminal = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<ClientTerminalHarness>();
        fx->port = reserve_free_port();
        REQUIRE(fx->port != 0);
        net::listen(*fx->h->server, fx->port, fx->h->terminal_box.pipe());
        return fx;
    };
    auto run_client_message = [](Fx& fx) {
        fx.fd = connect_terminal(fx.port);
        fx.connected = fx.fd >= 0;
        if (!fx.connected) return;
        fx.accepted = wait_until(
            [&] { return fx.h->terminal_box.count(kTypeNetUp) >= 1; }, ms(3000));
        net::Frame inbound;
        inbound.json = R"({"source":"7","msg_type":"event","event_name":"hello","payload":"{}"})";
        fx.sent = send_all(fx.fd, net::encode_frame(inbound));
        if (!fx.sent) return;
        (void)wait_until([&] { return fx.h->terminal_box.count(kTypeNetMessage) >= 1; },
                         ms(3000));

        OutgoingMessage out{};
        out.target = 7;
        out.header = MessageHeader{"5", "event", 1};
        out.body = EventPayload{"reply", "{}"};
        fx.sent_known = net::send_message(*fx.h->client, out);
        fx.frame = read_frame(fx.fd);

        out.target = 8;
        fx.sent_unknown = net::send_message(*fx.h->client, out);
    };
    auto expect_client_message = [](const Fx& fx) {
        REQUIRE(fx.connected);
        REQUIRE(fx.accepted);
        REQUIRE(fx.sent);
        REQUIRE(fx.sent_known);
        REQUIRE_FALSE(fx.sent_unknown);
        REQUIRE(fx.frame.has_value());
        auto message = net::decode_message_json(fx.frame->json);
        REQUIRE(message.has_value());
        REQUIRE(message->header.msg_type == "event");
    };

    auto fx = build_client_terminal();
    run_client_message(*fx);
    expect_client_message(*fx);
    if (fx->fd >= 0) ::close(fx->fd);
}

TEST_CASE("03：终端发送队列满——语音丢旧留新并计数",
          "[03][net][terminal]") {
    struct Fx {
        LoopFixture f;
        TimerPtr t;
        IpcPtr ip;
        NetPtr net;
        EventBox box;
        uint16_t port = 0;
        int fd = -1;
        bool frame_sent = false;
        bool up = false;
        bool registered = false;
        bool sent1 = false;
        bool sent2 = false;
        bool sent3 = false;
        bool sent4 = false;
        size_t queue_len = 0;
        size_t drops = 0;
        std::vector<uint32_t> queued_seqs;

        Fx() : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)),
               net(net::create(*f.d, *t, *ip)), box(*f.d) {}
        ~Fx() { if (fd >= 0) ::close(fd); }
    };

    auto build_terminal_endpoint = [] {
        auto fx = std::make_unique<Fx>();
        fx->port = reserve_free_port();
        REQUIRE(fx->port != 0);
        net::listen(*fx->net, fx->port, fx->box.pipe());
        fx->fd = connect_terminal(fx->port);
        REQUIRE(fx->fd >= 0);
        return fx;
    };
    auto run_voice_flood = [](Fx& fx) {
        net::Frame frame;
        frame.json = kTerminalRegisterJson;
        fx.frame_sent = send_all(fx.fd, net::encode_frame(frame));
        fx.up = wait_until([&] { return fx.box.count(kTypeNetUp) >= 1; }, ms(3000));
        fx.registered = wait_until(
            [&] { return fx.box.count(kTypeNetMessage) >= 1; }, ms(3000));
        disp::stop(*fx.f.d);
        if (fx.f.loop.joinable()) fx.f.loop.join();

        net::set_terminal_write_limit(*fx.net, kTerminalId, kVoiceQueueLimit);
        const std::vector<std::byte> pcm{std::byte{1}, std::byte{2}};
        fx.sent1 = net::send_voice(*fx.net, kTerminalId, test_voice_meta(1), pcm);
        fx.sent2 = net::send_voice(*fx.net, kTerminalId, test_voice_meta(2), pcm);
        fx.sent3 = net::send_voice(*fx.net, kTerminalId, test_voice_meta(3), pcm);
        fx.sent4 = net::send_voice(*fx.net, kTerminalId, test_voice_meta(4), pcm);
        fx.queue_len = net::terminal_write_queue(*fx.net, kTerminalId);
        fx.drops = net::terminal_write_drops(*fx.net, kTerminalId);
        fx.queued_seqs = net::terminal_queued_voice_sequences(*fx.net, kTerminalId);
    };
    auto expect_old_voice_dropped = [](const Fx& fx) {
        REQUIRE(fx.frame_sent);
        REQUIRE(fx.up);
        REQUIRE(fx.registered);
        REQUIRE(fx.sent1);
        REQUIRE(fx.sent2);
        REQUIRE(fx.sent3);
        REQUIRE(fx.sent4);
        REQUIRE(fx.queue_len == kVoiceQueueLimit);
        REQUIRE(fx.drops == 1u);
        REQUIRE(fx.queued_seqs == std::vector<uint32_t>{3u, 4u});
    };

    auto fx = build_terminal_endpoint();
    run_voice_flood(*fx);
    expect_old_voice_dropped(*fx);
}

TEST_CASE("03：终端发送队列满——控制消息背压拒绝",
          "[03][net][terminal]") {
    struct Fx {
        LoopFixture f;
        TimerPtr t;
        IpcPtr ip;
        NetPtr net;
        EventBox box;
        uint16_t port = 0;
        int fd = -1;
        bool frame_sent = false;
        bool up = false;
        bool registered = false;
        bool sent1 = false;
        bool sent2 = false;
        bool control_sent = true;
        size_t queue_len = 0;
        std::vector<uint32_t> queued_seqs;

        Fx() : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)),
               net(net::create(*f.d, *t, *ip)), box(*f.d) {}
        ~Fx() { if (fd >= 0) ::close(fd); }
    };

    auto build_terminal_endpoint = [] {
        auto fx = std::make_unique<Fx>();
        fx->port = reserve_free_port();
        REQUIRE(fx->port != 0);
        net::listen(*fx->net, fx->port, fx->box.pipe());
        fx->fd = connect_terminal(fx->port);
        REQUIRE(fx->fd >= 0);
        return fx;
    };
    auto run_control_while_full = [](Fx& fx) {
        net::Frame frame;
        frame.json = kTerminalRegisterJson;
        fx.frame_sent = send_all(fx.fd, net::encode_frame(frame));
        fx.up = wait_until([&] { return fx.box.count(kTypeNetUp) >= 1; }, ms(3000));
        fx.registered = wait_until(
            [&] { return fx.box.count(kTypeNetMessage) >= 1; }, ms(3000));
        disp::stop(*fx.f.d);
        if (fx.f.loop.joinable()) fx.f.loop.join();

        net::set_terminal_write_limit(*fx.net, kTerminalId, 1);
        const std::vector<std::byte> pcm{std::byte{1}, std::byte{2}};
        fx.sent1 = net::send_voice(*fx.net, kTerminalId, test_voice_meta(1), pcm);
        fx.sent2 = net::send_voice(*fx.net, kTerminalId, test_voice_meta(2), pcm);
        OutgoingMessage msg{};
        msg.target = kTerminalId;
        msg.header = MessageHeader{"5", "command", 2};
        msg.body = CommandPayload{"hello", "{}"};
        fx.control_sent = net::send_message(*fx.net, msg);
        fx.queue_len = net::terminal_write_queue(*fx.net, kTerminalId);
        fx.queued_seqs = net::terminal_queued_voice_sequences(*fx.net, kTerminalId);
    };
    auto expect_control_rejected = [](const Fx& fx) {
        REQUIRE(fx.frame_sent);
        REQUIRE(fx.up);
        REQUIRE(fx.registered);
        REQUIRE(fx.sent1);
        REQUIRE(fx.sent2);
        REQUIRE_FALSE(fx.control_sent);
        REQUIRE(fx.queue_len == 1u);
        REQUIRE(fx.queued_seqs == std::vector<uint32_t>{2u});
    };

    auto fx = build_terminal_endpoint();
    run_control_while_full(*fx);
    expect_control_rejected(*fx);
}
