// 03 HTTP 客户端机制测（P2）：本进程起 mock TCP 服务端，走真实 01/02/04 全链。
// 覆盖：Up 前 pending、202→206→200→207 保序、401 不重连、EOF 截断、读空闲超时、
// 空闲 keep-alive 断连退避重连、同连接 keep-alive 两发、chunked SSE 增量、
// 以及 02 RPC（connect/send_http op + notify 信封回程）。
// 全部用例为 Arrange-Act-Assert 三段式（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "common/fixture.h"
#include "ipc.h"
#include "ipc_internal.h"
#include "net.h"
#include "net_internal.h"
#include "pollany.h"
#include "tmr.h"

using namespace doll::test;

namespace {

// ===== 本进程 mock HTTP 服务端（只监听 127.0.0.1 临时端口，不依赖外网） =====

class MockHttpServer {
public:
    struct Script {
        std::string response;
        bool        keep_open = false;     // 写完继续等下一请求
        int         close_delay_ms = 500;  // keep_open 时等下一请求的上限；超时即关
        int         stall_ms = 0;          // 收到请求后先睡（模拟不响应）
        bool        silent = false;        // 完全不写响应
    };

    MockHttpServer() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listen_fd_ < 0) return;
        int one = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
            ::listen(listen_fd_, 8) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return;
        }
        socklen_t len = sizeof addr;
        ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] { run(); });
    }

    ~MockHttpServer() {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
        if (listen_fd_ >= 0) ::close(listen_fd_);
    }

    uint16_t port() const { return port_; }
    std::string addr_for_test() const {
        return "127.0.0.1:" + std::to_string(port_);
    }
    int accept_count() const { return accept_count_.load(); }
    void push(Script script) {
        std::lock_guard lk(mu_);
        scripts_.push_back(std::move(script));
    }

private:
    static bool wait_readable(int fd, int timeout_ms) {
        pollfd pfd{fd, POLLIN, 0};
        return pollany::any(std::span{&pfd, 1}, -1, timeout_ms) == pollany::Result::kReady;
    }

    static size_t content_length_of(std::string_view head) {
        std::string lower(head);
        for (char& c : lower) c = char(std::tolower(static_cast<unsigned char>(c)));
        const size_t pos = lower.find("content-length:");
        if (pos == std::string::npos) return 0;
        size_t p = pos + std::string_view("content-length:").size();
        while (p < lower.size() && (lower[p] == ' ' || lower[p] == '\t')) ++p;
        size_t value = 0;
        while (p < lower.size() && lower[p] >= '0' && lower[p] <= '9') {
            value = value * 10 + size_t(lower[p] - '0');
            ++p;
        }
        return value;
    }

    static std::string read_request(int fd, int timeout_ms) {
        std::string buffer;
        while (buffer.find("\r\n\r\n") == std::string::npos) {
            if (!wait_readable(fd, timeout_ms)) return {};
            char chunk[4096];
            const ssize_t n = ::recv(fd, chunk, sizeof chunk, 0);
            if (n <= 0) return {};
            buffer.append(chunk, size_t(n));
            if (buffer.size() > (1u << 20)) return {};
        }
        const size_t head_end = buffer.find("\r\n\r\n") + 4;
        const size_t body_len = content_length_of(std::string_view(buffer).substr(0, head_end));
        while (buffer.size() < head_end + body_len) {
            if (!wait_readable(fd, timeout_ms)) return {};
            char chunk[4096];
            const ssize_t n = ::recv(fd, chunk, sizeof chunk, 0);
            if (n <= 0) return {};
            buffer.append(chunk, size_t(n));
        }
        return buffer;
    }

    static bool write_all(int fd, std::string_view data) {
        size_t offset = 0;
        while (offset < data.size()) {
            const ssize_t n =
                ::send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
            if (n <= 0) return false;
            offset += size_t(n);
        }
        return true;
    }

    Script next_script() {
        std::lock_guard lk(mu_);
        if (scripts_.empty()) {
            return Script{.response =
                              "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\n"
                              "Connection: close\r\n\r\n",
                          .keep_open = false};
        }
        Script script = std::move(scripts_.front());
        scripts_.pop_front();
        return script;
    }

    void serve_connection(int fd) {
        bool first = true;
        for (;;) {
            const Script script = next_script();
            const int timeout_ms = first ? 2000 : script.close_delay_ms;
            first = false;
            if (read_request(fd, timeout_ms).empty()) return;
            if (script.stall_ms > 0) std::this_thread::sleep_for(ms(script.stall_ms));
            if (!script.silent && !script.response.empty() &&
                !write_all(fd, script.response))
                return;
            if (!script.keep_open) return;
        }
    }

    void run() {
        while (!stop_.load(std::memory_order_acquire)) {
            if (!wait_readable(listen_fd_, 50)) continue;
            const int fd = ::accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
            if (fd < 0) continue;
            accept_count_.fetch_add(1, std::memory_order_relaxed);
            serve_connection(fd);
            ::close(fd);
        }
    }

    int listen_fd_ = -1;
    uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::atomic<int> accept_count_{0};
    std::thread thread_;
    std::mutex mu_;
    std::deque<Script> scripts_;
};

// ===== 夹具：事件循环 + 定时器 + 02 + 03 + 事件盒 + mock 服务端 =====

struct NetHarness {
    LoopFixture f;
    TimerPtr t;
    IpcPtr ip;
    NetPtr net;
    EventBox box;
    MockHttpServer server;

    NetHarness() : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)),
                   net(net::create(*f.d, *t, *ip)), box(*f.d) {}

    ~NetHarness() {
        if (net) net::stop(*net);
    }

    std::string addr() const { return "127.0.0.1:" + std::to_string(server.port()); }

    void fast_backoff() {
        const std::array<Backoff, 2> rows{Backoff{0, 20'000'000ull},
                                          Backoff{1, 40'000'000ull}};
        net::set_backoff_rows(*net, rows);
    }

    std::optional<Event> find(EventType type, size_t skip = 0) const {
        size_t matched = 0;
        for (const auto& e : box.all())
            if (e.type == type && matched++ == skip) return e;
        return std::nullopt;
    }

    std::vector<EventType> http_event_sequence() const {
        std::vector<EventType> out;
        for (const auto& e : box.all()) {
            if (e.type == EventType(kTypeNetUp) || e.type == EventType(kTypeNetHttpHead) ||
                e.type == EventType(kTypeNetText) || e.type == EventType(kTypeNetTextEnd) ||
                e.type == EventType(kTypeNetDown))
                out.push_back(e.type);
        }
        return out;
    }
};

HttpRequestSpec make_spec(std::string body = "{}") {
    HttpRequestSpec spec;
    spec.method = "POST";
    spec.path = "/v1/chat/completions";
    spec.headers = {HttpHeader{"Content-Type", "application/json"},
                    HttpHeader{"Accept", "text/event-stream"}};
    spec.body = std::move(body);
    return spec;
}

}  // namespace

TEST_CASE("03：Up 前 send_http 挂 pending，202→206→200→207 保序", "[03][net][http]") {
    struct Fx {
        std::unique_ptr<NetHarness> h;
        ConnId conn = 0;
        bool sent = false;
        bool ended = false;
        std::optional<Event> up;
        std::optional<Event> head;
        std::optional<Event> text;
        std::optional<Event> end;
    };

    auto build_mock_sse = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<NetHarness>();
        fx->h->server.push(MockHttpServer::Script{
            .response = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                        "Content-Length: 5\r\nConnection: close\r\n\r\nhello",
            .keep_open = false});
        return fx;
    };
    auto run_connect_pending_and_send = [](Fx& fx) {
        fx.conn = net::connect(*fx.h->net, fx.h->addr(), kHttpStream, fx.h->box.pipe(),
                               2'000'000'000ull);
        fx.sent = net::send_http(*fx.h->net, fx.conn, make_spec());   // Up 前挂 pending
        fx.ended = wait_until([&] { return fx.h->box.count(kTypeNetTextEnd) >= 1; }, ms(3000));
        fx.up = fx.h->find(kTypeNetUp);
        fx.head = fx.h->find(kTypeNetHttpHead);
        fx.text = fx.h->find(kTypeNetText);
        fx.end = fx.h->find(kTypeNetTextEnd);
    };
    auto expect_ordered_event_chain = [](const Fx& fx) {
        REQUIRE(fx.conn != 0);
        REQUIRE(fx.sent);
        REQUIRE(fx.ended);
        REQUIRE(fx.up.has_value());
        REQUIRE(fx.head.has_value());
        REQUIRE(fx.text.has_value());
        REQUIRE(fx.end.has_value());
        REQUIRE(std::any_cast<HttpHead>(fx.head->payload).status == 200);
        REQUIRE(std::any_cast<NetText>(fx.text->payload).chunk == "hello");
        REQUIRE(std::any_cast<NetTextEnd>(fx.end->payload).why == 0);
        REQUIRE(std::any_cast<NetTextEnd>(fx.end->payload).bytes == 5u);
        const auto sequence = fx.h->http_event_sequence();
        REQUIRE(sequence.size() >= 4u);
        REQUIRE(sequence[0] == EventType(kTypeNetUp));
        REQUIRE(sequence[1] == EventType(kTypeNetHttpHead));
        REQUIRE(sequence[2] == EventType(kTypeNetText));
        REQUIRE(sequence[3] == EventType(kTypeNetTextEnd));
    };

    auto fx = build_mock_sse();
    run_connect_pending_and_send(*fx);
    expect_ordered_event_chain(*fx);
}

TEST_CASE("03：401 只报事实，完成即关且不自动重连", "[03][net][http]") {
    struct Fx {
        std::unique_ptr<NetHarness> h;
        ConnId conn = 0;
        bool sent = false;
        bool ended = false;
        std::optional<Event> head;
        int accepts_after_settle = 0;
        size_t up_count = 1;   // 初值 1：Act 没跑到就过不了 == 1
    };

    auto build_401_server = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<NetHarness>();
        fx->h->server.push(MockHttpServer::Script{
            .response = "HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n"
                        "Connection: close\r\n\r\n",
            .keep_open = false});
        return fx;
    };
    auto run_401_request = [](Fx& fx) {
        fx.conn = net::connect(*fx.h->net, fx.h->addr(), kHttpStream, fx.h->box.pipe(),
                               2'000'000'000ull);
        fx.sent = net::send_http(*fx.h->net, fx.conn, make_spec());
        fx.ended = wait_until([&] { return fx.h->box.count(kTypeNetTextEnd) >= 1; }, ms(3000));
        fx.head = fx.h->find(kTypeNetHttpHead);
        std::this_thread::sleep_for(ms(250));
        fx.accepts_after_settle = fx.h->server.accept_count();
        fx.up_count = fx.h->box.count(kTypeNetUp);
    };
    auto expect_fact_only_and_no_reconnect = [](const Fx& fx) {
        REQUIRE(fx.sent);
        REQUIRE(fx.ended);
        REQUIRE(fx.head.has_value());
        REQUIRE(std::any_cast<HttpHead>(fx.head->payload).status == 401);
        REQUIRE(fx.accepts_after_settle == 1);   // 未重连
        REQUIRE(fx.up_count == 1u);
        REQUIRE(fx.h->box.count(kTypeNetDown) == 0u);   // 正常收尾不报断连
    };

    auto fx = build_401_server();
    run_401_request(*fx);
    expect_fact_only_and_no_reconnect(*fx);
}

TEST_CASE("03：3xx 重定向按坏流收尾（不支持重定向）", "[03][net][http]") {
    struct Fx {
        std::unique_ptr<NetHarness> h;
        ConnId conn = 0;
        bool sent = false;
        bool down = false;
        std::optional<Event> end;
        std::optional<Event> net_down;
        int accepts_after_settle = 0;
    };

    auto build_redirect_server = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<NetHarness>();
        fx->h->server.push(MockHttpServer::Script{
            .response = "HTTP/1.1 302 Found\r\nLocation: /elsewhere\r\nContent-Length: 0\r\n"
                        "Connection: close\r\n\r\n",
            .keep_open = false});
        return fx;
    };
    auto run_redirect_request = [](Fx& fx) {
        fx.conn = net::connect(*fx.h->net, fx.h->addr(), kHttpStream, fx.h->box.pipe(),
                               2'000'000'000ull);
        fx.sent = net::send_http(*fx.h->net, fx.conn, make_spec());
        fx.down = wait_until([&] { return fx.h->box.count(kTypeNetDown) >= 1; }, ms(3000));
        fx.end = fx.h->find(kTypeNetTextEnd);
        fx.net_down = fx.h->find(kTypeNetDown);
        std::this_thread::sleep_for(ms(250));
        fx.accepts_after_settle = fx.h->server.accept_count();
    };
    auto expect_bad_stream = [](const Fx& fx) {
        REQUIRE(fx.sent);
        REQUIRE(fx.down);
        REQUIRE(fx.end.has_value());
        REQUIRE(fx.net_down.has_value());
        REQUIRE(std::any_cast<NetTextEnd>(fx.end->payload).why == int32_t(NetErr::kBadStream));
        REQUIRE(std::any_cast<NetConnInfo>(fx.net_down->payload).why ==
                int32_t(NetErr::kBadStream));
        REQUIRE(fx.accepts_after_settle == 1);   // 坏流不重连
    };

    auto fx = build_redirect_server();
    run_redirect_request(*fx);
    expect_bad_stream(*fx);
}

TEST_CASE("03：Content-Length 未收满即 EOF → 207 why!=0 + 203", "[03][net][http]") {
    struct Fx {
        std::unique_ptr<NetHarness> h;
        ConnId conn = 0;
        bool sent = false;
        bool down = false;
        std::optional<Event> end;
        std::optional<Event> net_down;
    };

    auto build_truncated_server = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<NetHarness>();
        fx->h->server.push(MockHttpServer::Script{
            .response = "HTTP/1.1 200 OK\r\nContent-Length: 100\r\nConnection: close\r\n\r\npartial",
            .keep_open = false});
        return fx;
    };
    auto run_truncated_request = [](Fx& fx) {
        fx.conn = net::connect(*fx.h->net, fx.h->addr(), kHttpStream, fx.h->box.pipe(),
                               2'000'000'000ull);
        fx.sent = net::send_http(*fx.h->net, fx.conn, make_spec());
        fx.down = wait_until([&] { return fx.h->box.count(kTypeNetDown) >= 1; }, ms(3000));
        fx.end = fx.h->find(kTypeNetTextEnd);
        fx.net_down = fx.h->find(kTypeNetDown);
    };
    auto expect_truncation_reported = [](const Fx& fx) {
        REQUIRE(fx.sent);
        REQUIRE(fx.down);
        REQUIRE(fx.end.has_value());
        REQUIRE(fx.net_down.has_value());
        REQUIRE(std::any_cast<NetTextEnd>(fx.end->payload).why == int32_t(NetErr::kBroken));
        REQUIRE(std::any_cast<NetConnInfo>(fx.net_down->payload).why == int32_t(NetErr::kBroken));
    };

    auto fx = build_truncated_server();
    run_truncated_request(*fx);
    expect_truncation_reported(*fx);
}

TEST_CASE("03：读空闲超时 → 207/203 kTimeout", "[03][net][http]") {
    struct Fx {
        std::unique_ptr<NetHarness> h;
        ConnId conn = 0;
        bool sent = false;
        bool down = false;
        std::optional<Event> end;
        std::optional<Event> net_down;
    };

    auto build_stalling_server = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<NetHarness>();
        fx->h->server.push(MockHttpServer::Script{
            .response = "", .keep_open = false, .close_delay_ms = 500,
            .stall_ms = 500, .silent = true});
        return fx;
    };
    auto run_request_with_short_idle = [](Fx& fx) {
        fx.conn = net::connect(*fx.h->net, fx.h->addr(), kHttpStream, fx.h->box.pipe(),
                               100'000'000ull);   // 读空闲 100ms
        fx.sent = net::send_http(*fx.h->net, fx.conn, make_spec());
        fx.down = wait_until([&] { return fx.h->box.count(kTypeNetDown) >= 1; }, ms(3000));
        fx.end = fx.h->find(kTypeNetTextEnd);
        fx.net_down = fx.h->find(kTypeNetDown);
    };
    auto expect_timeout_mapping = [](const Fx& fx) {
        REQUIRE(fx.sent);
        REQUIRE(fx.down);
        REQUIRE(fx.end.has_value());
        REQUIRE(fx.net_down.has_value());
        REQUIRE(std::any_cast<NetTextEnd>(fx.end->payload).why == int32_t(NetErr::kTimeout));
        REQUIRE(std::any_cast<NetConnInfo>(fx.net_down->payload).why ==
                int32_t(NetErr::kTimeout));
    };

    auto fx = build_stalling_server();
    run_request_with_short_idle(*fx);
    expect_timeout_mapping(*fx);
}

TEST_CASE("03：空闲 keep-alive 断连 → 203 后按退避重连并发 202", "[03][net][http]") {
    struct Fx {
        std::unique_ptr<NetHarness> h;
        ConnId conn = 0;
        bool sent = false;
        bool ended = false;
        bool reconnected = false;
        std::optional<Event> net_down;
    };

    auto build_keep_alive_then_close = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<NetHarness>();
        fx->h->fast_backoff();
        fx->h->server.push(MockHttpServer::Script{
            .response = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: keep-alive\r\n\r\n",
            .keep_open = true,
            .close_delay_ms = 100});
        return fx;
    };
    auto run_request_then_wait_reconnect = [](Fx& fx) {
        fx.conn = net::connect(*fx.h->net, fx.h->addr(), kHttpStream, fx.h->box.pipe(),
                               2'000'000'000ull);
        fx.sent = net::send_http(*fx.h->net, fx.conn, make_spec());
        fx.ended = wait_until([&] { return fx.h->box.count(kTypeNetTextEnd) >= 1; }, ms(3000));
        fx.reconnected = wait_until([&] { return fx.h->box.count(kTypeNetUp) >= 2; }, ms(3000));
        fx.net_down = fx.h->find(kTypeNetDown);
    };
    auto expect_down_then_reconnect = [](const Fx& fx) {
        REQUIRE(fx.sent);
        REQUIRE(fx.ended);
        REQUIRE(fx.reconnected);
        REQUIRE(fx.net_down.has_value());
        REQUIRE(std::any_cast<NetConnInfo>(fx.net_down->payload).why == int32_t(NetErr::kBroken));
    };

    auto fx = build_keep_alive_then_close();
    run_request_then_wait_reconnect(*fx);
    expect_down_then_reconnect(*fx);
}

TEST_CASE("03：同连接 keep-alive 两发，accept 只一次", "[03][net][http]") {
    struct Fx {
        std::unique_ptr<NetHarness> h;
        ConnId conn = 0;
        bool sent_first = false;
        bool sent_second = false;
        bool first_end = false;
        bool second_end = false;
        int accepts = 2;   // 初值 2：Act 没跑到就过不了 == 1
        std::string text;
    };

    auto build_two_responses = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<NetHarness>();
        fx->h->server.push(MockHttpServer::Script{
            .response = "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nConnection: keep-alive\r\n\r\none",
            .keep_open = true,
            .close_delay_ms = 1000});
        fx->h->server.push(MockHttpServer::Script{
            .response = "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nConnection: close\r\n\r\ntwo",
            .keep_open = false});
        return fx;
    };
    auto run_two_requests = [](Fx& fx) {
        fx.conn = net::connect(*fx.h->net, fx.h->addr(), kHttpStream, fx.h->box.pipe(),
                               2'000'000'000ull);
        fx.sent_first = net::send_http(*fx.h->net, fx.conn, make_spec());
        fx.first_end = wait_until([&] { return fx.h->box.count(kTypeNetTextEnd) >= 1; }, ms(3000));
        fx.sent_second = net::send_http(*fx.h->net, fx.conn, make_spec());
        fx.second_end = wait_until([&] { return fx.h->box.count(kTypeNetTextEnd) >= 2; }, ms(3000));
        fx.accepts = fx.h->server.accept_count();
        for (const auto& e : fx.h->box.all())
            if (e.type == EventType(kTypeNetText))
                fx.text += std::any_cast<NetText>(e.payload).chunk;
    };
    auto expect_same_connection_reused = [](const Fx& fx) {
        REQUIRE(fx.conn != 0);
        REQUIRE(fx.sent_first);
        REQUIRE(fx.sent_second);
        REQUIRE(fx.first_end);
        REQUIRE(fx.second_end);
        REQUIRE(fx.accepts == 1);
        REQUIRE(fx.text == "onetwo");
        REQUIRE(fx.h->box.count(kTypeNetHttpHead) == 2u);
        std::optional<NetTextEnd> last_end;
        for (const auto& e : fx.h->box.all())
            if (e.type == EventType(kTypeNetTextEnd))
                last_end = std::any_cast<NetTextEnd>(e.payload);
        REQUIRE(last_end.has_value());
        REQUIRE(last_end->why == 0);
    };

    auto fx = build_two_responses();
    run_two_requests(*fx);
    expect_same_connection_reused(*fx);
}

TEST_CASE("03：chunked SSE 增量跨块解出并 207 why=0", "[03][net][http]") {
    struct Fx {
        std::unique_ptr<NetHarness> h;
        ConnId conn = 0;
        bool sent = false;
        bool ended = false;
        std::string text;
        std::optional<Event> end;
    };

    auto build_chunked_server = [] {
        auto fx = std::make_unique<Fx>();
        fx->h = std::make_unique<NetHarness>();
        fx->h->server.push(MockHttpServer::Script{
            .response = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n"
                        "Connection: close\r\n\r\n"
                        "5\r\ndata:\r\n6\r\nhello\n\r\n0\r\n\r\n",
            .keep_open = false});
        return fx;
    };
    auto run_chunked_request = [](Fx& fx) {
        fx.conn = net::connect(*fx.h->net, fx.h->addr(), kHttpStream, fx.h->box.pipe(),
                               2'000'000'000ull);
        fx.sent = net::send_http(*fx.h->net, fx.conn, make_spec());
        fx.ended = wait_until([&] { return fx.h->box.count(kTypeNetTextEnd) >= 1; }, ms(3000));
        fx.end = fx.h->find(kTypeNetTextEnd);
        for (const auto& e : fx.h->box.all())
            if (e.type == EventType(kTypeNetText))
                fx.text += std::any_cast<NetText>(e.payload).chunk;
    };
    auto expect_chunked_body = [](const Fx& fx) {
        REQUIRE(fx.sent);
        REQUIRE(fx.ended);
        REQUIRE(fx.end.has_value());
        REQUIRE(fx.text == "data:hello\n");
        REQUIRE(std::any_cast<NetTextEnd>(fx.end->payload).why == 0);
        REQUIRE(std::any_cast<NetTextEnd>(fx.end->payload).bytes == 11u);
    };

    auto fx = build_chunked_server();
    run_chunked_request(*fx);
    expect_chunked_body(*fx);
}

TEST_CASE("03：02 RPC send_http 全链（connect/send_http op + notify 信封回程）",
          "[03][net][http][rpc]") {
    struct Fx {
        LoopFixture f;
        TimerPtr t;
        IpcPtr ip;
        NetPtr net;
        EventBox client_box;
        MockHttpServer server;
        std::string path;
        PeerId peer = 0;
        bool peers_up = false;
        ConnId conn = 0;
        std::string connect_response;
        std::vector<std::string> envelopes;
        bool got_end = false;
        RequestId bad_conn_id = 0;
        int32_t bad_conn_err = 0;

        Fx() : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)),
               net(net::create(*f.d, *t, *ip)), client_box(*f.d) {
            path = "/tmp/doll-net-http-" + std::to_string(::getpid()) + ".sock";
        }
        ~Fx() {
            if (net) net::stop(*net);
            if (ip) ipc::stop(*ip);
            ::unlink(path.c_str());
        }
    };

    auto build_rpc_server = [] {
        auto fx = std::make_unique<Fx>();
        fx->server.push(MockHttpServer::Script{
            .response = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                        "Content-Length: 3\r\nConnection: close\r\n\r\nrpc",
            .keep_open = false});
        net::serve(*fx->net);
        ipc::listen(*fx->ip, fx->path, net::inbox(*fx->net));
        fx->peer = ipc::connect(*fx->ip, fx->path, fx->client_box.pipe());
        fx->peers_up = wait_until([&] { return ipc::peer_ids(*fx->ip).size() == 2; }, ms(2000));
        return fx;
    };
    auto run_rpc_connect_and_send = [](Fx& fx) {
        using json = nlohmann::json;
        const json connect_body{{"op", "connect"}, {"addr", fx.server.addr_for_test()},
                                {"shape", kHttpStream}, {"events", fx.client_box.pipe()}};
        IpcMessage connect_msg{};
        connect_msg.body = connect_body.dump();
        (void)ipc::request(*fx.ip, fx.peer, connect_msg, fx.client_box.pipe(),
                           2'000'000'000ull);
        const bool connect_seen = fx.client_box.wait_type(kTypeIpcResponse, ms(3000));
        if (!connect_seen) return;
        for (const auto& e : fx.client_box.all()) {
            if (e.type != EventType(kTypeIpcResponse)) continue;
            fx.connect_response = std::any_cast<IpcMessageView>(e.payload).body;
            break;
        }
        const json parsed = json::parse(fx.connect_response, nullptr, false);
        if (parsed.is_discarded() || !parsed.value("ok", false)) return;
        fx.conn = parsed.value("conn", ConnId(0));

        const json spec{{"method", "POST"},
                        {"path", "/v1/chat/completions"},
                        {"headers", json::array({{{"name", "Accept"},
                                                  {"value", "text/event-stream"}}})},
                        {"body", "{}"}};
        const json send_body{{"op", "send_http"}, {"conn", fx.conn}, {"spec", spec}};
        IpcMessage send_msg{};
        send_msg.body = send_body.dump();
        (void)ipc::request(*fx.ip, fx.peer, send_msg, fx.client_box.pipe(),
                           2'000'000'000ull);
        fx.got_end = wait_until(
            [&] {
                for (const auto& e : fx.client_box.all()) {
                    if (e.type != EventType(kTypeIpcNotify)) continue;
                    const auto body = std::any_cast<IpcMessageView>(e.payload).body;
                    const json env = json::parse(body, nullptr, false);
                    if (!env.is_discarded() && env.value("ev", 0u) == uint32_t(kTypeNetTextEnd))
                        return true;
                }
                return false;
            },
            ms(3000));
        for (const auto& e : fx.client_box.all()) {
            if (e.type == EventType(kTypeIpcNotify))
                fx.envelopes.push_back(std::any_cast<IpcMessageView>(e.payload).body);
        }

        const json bad_body{{"op", "send_http"}, {"conn", 999}, {"spec", spec}};
        IpcMessage bad_msg{};
        bad_msg.body = bad_body.dump();
        fx.bad_conn_id = ipc::request(*fx.ip, fx.peer, bad_msg, fx.client_box.pipe(),
                                      2'000'000'000ull);
        (void)wait_until(
            [&] {
                for (const auto& e : fx.client_box.all()) {
                    if (e.type != EventType(kTypeIpcResponse)) continue;
                    const auto view = std::any_cast<IpcMessageView>(e.payload);
                    if (view.head.request_id == fx.bad_conn_id) {
                        fx.bad_conn_err = view.head.error_code;
                        return true;
                    }
                }
                return false;
            },
            ms(3000));
    };
    auto expect_rpc_envelopes = [](const Fx& fx) {
        using json = nlohmann::json;
        REQUIRE(fx.peers_up);
        REQUIRE(fx.conn != 0);
        const json connect = json::parse(fx.connect_response, nullptr, false);
        REQUIRE(connect.is_object());
        REQUIRE(connect.value("ok", false));
        REQUIRE(fx.got_end);
        bool saw_up = false, saw_head = false, saw_text = false, saw_end = false;
        for (const auto& body : fx.envelopes) {
            const json env = json::parse(body, nullptr, false);
            if (!env.is_object()) continue;
            const uint32_t ev = env.value("ev", 0u);
            if (ev == uint32_t(kTypeNetUp)) saw_up = true;
            if (ev == uint32_t(kTypeNetHttpHead)) {
                saw_head = env.value("status", 0) == 200;
            }
            if (ev == uint32_t(kTypeNetText)) {
                const auto decoded = net::base64_decode(env.value("chunk_b64", std::string{}));
                saw_text = decoded && *decoded == "rpc";
            }
            if (ev == uint32_t(kTypeNetTextEnd)) {
                saw_end = env.value("why", 1) == 0;
            }
        }
        REQUIRE(saw_up);
        REQUIRE(saw_head);
        REQUIRE(saw_text);
        REQUIRE(saw_end);
        REQUIRE(fx.bad_conn_id != 0);
        REQUIRE(fx.bad_conn_err == int32_t(IpcError::kBroken));   // 未知 conn 不再一律 kBusy
    };

    auto fx = build_rpc_server();
    run_rpc_connect_and_send(*fx);
    expect_rpc_envelopes(*fx);
}

TEST_CASE("03：客户端桩经 02 连 03，send_http 事件映射回本地 ConnId", "[03][net][http][rpc]") {
    struct Fx {
        LoopFixture f;
        TimerPtr t;
        IpcPtr ip;
        NetPtr server;
        NetPtr client;
        EventBox net_box;       // 业务事件（桩把 03 事件映射回本地 id 后投这里）
        MockHttpServer http;
        std::string path;
        PipeId rpc_pipe = kNoPipe;
        PeerId hub = 0;
        ConnId local = 0;
        bool sent = false;
        bool ended = false;
        std::vector<Event> events;

        Fx() : t(tmr::create(*f.d)), ip(ipc::create(*f.d, *t)),
               server(net::create(*f.d, *t, *ip)),
               client(net::open_client(*f.d, *t, *ip)), net_box(*f.d) {
            path = "/tmp/doll-net-client-" + std::to_string(::getpid()) + ".sock";
            net::serve(*server);
            ipc::listen(*ip, path, net::inbox(*server));
            rpc_pipe = disp::open_pipe(*f.d, [this](const Event& ev) {
                net::on_client_event(*client, ev);
            });
            hub = ipc::connect(*ip, path, rpc_pipe);
            net::bind_hub(*client, hub);
            net::set_client_events(*client, net_box.pipe());
        }
        ~Fx() {
            if (client) net::stop(*client);
            if (server) net::stop(*server);
            if (rpc_pipe != kNoPipe) disp::close_pipe(*f.d, rpc_pipe);
            if (ip) ipc::stop(*ip);
            ::unlink(path.c_str());
        }
    };

    auto build_client_pair = [] {
        auto fx = std::make_unique<Fx>();
        fx->http.push(MockHttpServer::Script{
            .response = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                        "Content-Length: 4\r\nConnection: close\r\n\r\nstub",
            .keep_open = false});
        return fx;
    };
    auto run_client_roundtrip = [](Fx& fx) {
        fx.local = net::connect(*fx.client, fx.http.addr_for_test(), kHttpStream,
                                fx.net_box.pipe(), 2'000'000'000ull);
        fx.sent = net::send_http(*fx.client, fx.local, make_spec());
        fx.ended = wait_until([&] { return fx.net_box.count(kTypeNetTextEnd) >= 1; }, ms(3000));
        (void)net::close_conn(*fx.client, fx.local);
        (void)wait_until([&] { return fx.net_box.count(kTypeNetDown) >= 1; }, ms(2000));
        fx.events = fx.net_box.all();
    };
    auto expect_mapped_back_to_local_conn = [](const Fx& fx) {
        REQUIRE(fx.local != 0);
        REQUIRE(fx.sent);
        REQUIRE(fx.ended);
        bool saw_up = false, saw_head = false, saw_text = false, saw_end = false;
        for (const Event& ev : fx.events) {
            if (ev.type == EventType(kTypeNetUp)) {
                saw_up = std::any_cast<NetConnInfo>(ev.payload).conn == fx.local;
            } else if (ev.type == EventType(kTypeNetHttpHead)) {
                saw_head = std::any_cast<HttpHead>(ev.payload).conn == fx.local;
            } else if (ev.type == EventType(kTypeNetText)) {
                saw_text = std::any_cast<NetText>(ev.payload).chunk == "stub" &&
                           std::any_cast<NetText>(ev.payload).conn == fx.local;
            } else if (ev.type == EventType(kTypeNetTextEnd)) {
                saw_end = std::any_cast<NetTextEnd>(ev.payload).why == 0 &&
                          std::any_cast<NetTextEnd>(ev.payload).conn == fx.local;
            }
        }
        REQUIRE(saw_up);
        REQUIRE(saw_head);
        REQUIRE(saw_text);
        REQUIRE(saw_end);
        REQUIRE(fx.net_box.count(kTypeNetDown) >= 1u);
    };

    auto fx = build_client_pair();
    run_client_roundtrip(*fx);
    expect_mapped_back_to_local_conn(*fx);
}
