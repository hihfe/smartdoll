// 03 HTTP/1.1 明文客户端纯函数单测（白盒：src/03-net/http_internal.h）：
// URL 解析、请求编码、响应头解析、chunked 解帧、体边界三形态。
// 全部用例为 Arrange-Act-Assert 三段式，每段一个具名函数（规范见 doc/testing.md）。
#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>
#include <vector>

#include "http_internal.h"
#include "net.h"

namespace {

HttpRequestSpec make_spec(std::string body = R"({"messages":{}})") {
    HttpRequestSpec spec;
    spec.method = "POST";
    spec.path = "/v1/chat/completions";
    spec.headers = {HttpHeader{"Content-Type", "application/json"},
                    HttpHeader{"Accept", "text/event-stream"},
                    HttpHeader{"Authorization", "Bearer sk-test"}};
    spec.body = std::move(body);
    return spec;
}

}  // namespace

// ===== P1.1 URL / 请求编码 =====

TEST_CASE("03：parse_http_url 解析 host/port/path（缺省端口 80、缺省 path /）", "[03][net_http]") {
    struct Fx {
        std::string with_port = "http://10.0.0.2:9000/v1/chat/completions";
        std::string bare = "http://example.com";
        std::expected<net::HttpUrl, NetErr> full;
        std::expected<net::HttpUrl, NetErr> minimal;
    };

    auto build_url_case = [] { return std::make_unique<Fx>(); };
    auto run_parse_urls = [](Fx& fx) {
        fx.full = net::parse_http_url(fx.with_port);
        fx.minimal = net::parse_http_url(fx.bare);
    };
    auto expect_fields = [](const Fx& fx) {
        REQUIRE(fx.full.has_value());
        REQUIRE(fx.full->host == "10.0.0.2");
        REQUIRE(fx.full->port == 9000);
        REQUIRE(fx.full->path == "/v1/chat/completions");
        REQUIRE(fx.minimal.has_value());
        REQUIRE(fx.minimal->host == "example.com");
        REQUIRE(fx.minimal->port == 80);
        REQUIRE(fx.minimal->path == "/");
    };

    auto fx = build_url_case();
    run_parse_urls(*fx);
    expect_fields(*fx);
}

TEST_CASE("03：parse_http_url 拒绝非 http scheme 与畸形 authority", "[03][net_http]") {
    struct Fx {
        std::vector<std::string> bad = {
            "https://example.com/x",   // TLS 归反代，不认
            "ftp://example.com/x",     // 非 http
            "http://",                 // 空 authority
            "http://host:99999/x",     // 端口越界
            "http://host:0/x",         // 端口 0
            "http://host:abc/x",       // 端口非数字
            "http://[::1]:8080/x",     // IPv6 字面量一期不支持
            "example.com",             // 缺 scheme
            "http://ho st/x",          // host 带空白（注入面）
        };
        std::vector<NetErr> errs;
    };

    auto build_bad_urls = [] { return std::make_unique<Fx>(); };
    auto run_parse_bad = [](Fx& fx) {
        for (const auto& url : fx.bad) {
            auto parsed = net::parse_http_url(url);
            fx.errs.push_back(parsed ? NetErr::kOk : parsed.error());
        }
    };
    auto expect_all_rejected = [](const Fx& fx) {
        REQUIRE(fx.errs.size() == fx.bad.size());
        for (const NetErr err : fx.errs) REQUIRE(err == NetErr::kBadStream);
    };

    auto fx = build_bad_urls();
    run_parse_bad(*fx);
    expect_all_rejected(*fx);
}

TEST_CASE("03：encode_http_request 补 Host/Content-Length 并透传 06 头与 body", "[03][net_http]") {
    struct Fx {
        HttpRequestSpec spec = make_spec();
        std::string host = "127.0.0.1:8080";
        std::expected<std::string, NetErr> req;
    };

    auto build_request_case = [] { return std::make_unique<Fx>(); };
    auto run_encode_request = [](Fx& fx) {
        fx.req = net::encode_http_request(fx.spec, fx.host);
    };
    auto expect_head_and_body = [](const Fx& fx) {
        REQUIRE(fx.req.has_value());
        const std::string& r = *fx.req;
        REQUIRE(r.starts_with("POST /v1/chat/completions HTTP/1.1\r\n"));
        REQUIRE(r.find("Host: 127.0.0.1:8080\r\n") != std::string::npos);
        REQUIRE(r.find("Content-Type: application/json\r\n") != std::string::npos);
        REQUIRE(r.find("Accept: text/event-stream\r\n") != std::string::npos);
        REQUIRE(r.find("Authorization: Bearer sk-test\r\n") != std::string::npos);
        REQUIRE(r.find("Content-Length: " + std::to_string(fx.spec.body.size()) + "\r\n") !=
                std::string::npos);
        REQUIRE(r.find("Connection: close\r\n") != std::string::npos);
        REQUIRE(r.ends_with("\r\n\r\n" + fx.spec.body));   // body 原样尾随，无 model 注入
        REQUIRE(r.find("\"model\"") == std::string::npos);
    };

    auto fx = build_request_case();
    run_encode_request(*fx);
    expect_head_and_body(*fx);
}

TEST_CASE("03：parse_host_port 接受裸 host:port 与 http URL，拒绝 https", "[03][net_http]") {
    struct Fx {
        std::expected<net::HostPort, NetErr> bare;
        std::expected<net::HostPort, NetErr> url;
        std::expected<net::HostPort, NetErr> tls;
    };

    auto build_addr_cases = [] { return std::make_unique<Fx>(); };
    auto run_parse_addrs = [](Fx& fx) {
        fx.bare = net::parse_host_port("127.0.0.1:8080");
        fx.url = net::parse_host_port("http://example.com/v1/chat/completions");
        fx.tls = net::parse_host_port("https://example.com/v1/chat/completions");
    };
    auto expect_host_port = [](const Fx& fx) {
        REQUIRE(fx.bare.has_value());
        REQUIRE(fx.bare->host == "127.0.0.1");
        REQUIRE(fx.bare->port == 8080);
        REQUIRE(fx.url.has_value());
        REQUIRE(fx.url->host == "example.com");
        REQUIRE(fx.url->port == 80);
        REQUIRE_FALSE(fx.tls.has_value());
        REQUIRE(fx.tls.error() == NetErr::kBadStream);
    };

    auto fx = build_addr_cases();
    run_parse_addrs(*fx);
    expect_host_port(*fx);
}

TEST_CASE("03：encode_http_request keep_alive=true 改发 Connection: keep-alive", "[03][net_http]") {
    struct Fx {
        std::expected<std::string, NetErr> req;
    };

    auto build_keep_alive_case = [] { return std::make_unique<Fx>(); };
    auto run_encode_keep_alive = [](Fx& fx) {
        fx.req = net::encode_http_request(make_spec(), "127.0.0.1:8080", true);
    };
    auto expect_keep_alive_header = [](const Fx& fx) {
        REQUIRE(fx.req.has_value());
        REQUIRE(fx.req->find("Connection: keep-alive\r\n") != std::string::npos);
        REQUIRE(fx.req->find("Connection: close\r\n") == std::string::npos);
    };

    auto fx = build_keep_alive_case();
    run_encode_keep_alive(*fx);
    expect_keep_alive_header(*fx);
}

TEST_CASE("03：encode_http_request 空头 spec 不产 06 语义头", "[03][net_http]") {
    struct Fx {
        HttpRequestSpec spec;
        std::string host = "127.0.0.1:8080";
        std::expected<std::string, NetErr> req;
    };

    auto build_bare_spec_case = [] {
        auto fx = std::make_unique<Fx>();
        fx->spec.method = "POST";
        fx->spec.path = "/v1/chat/completions";
        fx->spec.body = "{}";
        return fx;
    };
    auto run_encode_bare = [](Fx& fx) {
        fx.req = net::encode_http_request(fx.spec, fx.host);
    };
    auto expect_only_03_headers = [](const Fx& fx) {
        REQUIRE(fx.req.has_value());
        REQUIRE(fx.req->find("Content-Type") == std::string::npos);   // 语义头归 06，03 不代填
        REQUIRE(fx.req->find("Accept") == std::string::npos);
        REQUIRE(fx.req->find("Authorization") == std::string::npos);
        REQUIRE(fx.req->find("Content-Length: 2\r\n") != std::string::npos);
    };

    auto fx = build_bare_spec_case();
    run_encode_bare(*fx);
    expect_only_03_headers(*fx);
}

TEST_CASE("03：encode_http_request 拒绝畸形请求行与头注入", "[03][net_http]") {
    struct Fx {
        std::vector<HttpRequestSpec> specs;
        std::vector<std::string> hosts;
        std::vector<NetErr> errs;
    };

    auto build_bad_encode_cases = [] {
        auto fx = std::make_unique<Fx>();
        HttpRequestSpec empty_method;
        empty_method.path = "/x";
        HttpRequestSpec rel_path;
        rel_path.method = "POST";
        rel_path.path = "v1/x";                        // 不以 / 起
        HttpRequestSpec sp_path;
        sp_path.method = "POST";
        sp_path.path = "/v x";                         // 请求行空白注入
        HttpRequestSpec crlf_header = make_spec();
        crlf_header.headers.push_back(HttpHeader{"X-Evil", "v\r\nX-Injected: 1"});
        HttpRequestSpec reserved = make_spec();
        reserved.headers.push_back(HttpHeader{"Content-Length", "0"});  // 03 保留字段
        fx->specs = {empty_method, rel_path, sp_path, crlf_header, reserved};
        fx->hosts = {"", "127.0.0.1:8080\r\nX-Evil: 1"};
        return fx;
    };
    auto run_encode_bad = [](Fx& fx) {
        for (const auto& spec : fx.specs) {
            auto req = net::encode_http_request(spec, "127.0.0.1:8080");
            fx.errs.push_back(req ? NetErr::kOk : req.error());
        }
        for (const auto& host : fx.hosts) {
            auto req = net::encode_http_request(make_spec(), host);
            fx.errs.push_back(req ? NetErr::kOk : req.error());
        }
    };
    auto expect_all_bad_stream = [](const Fx& fx) {
        REQUIRE(fx.errs.size() == 7u);
        for (const NetErr err : fx.errs) REQUIRE(err == NetErr::kBadStream);
    };

    auto fx = build_bad_encode_cases();
    run_encode_bad(*fx);
    expect_all_bad_stream(*fx);
}

// ===== P1.2 响应头解析 =====

TEST_CASE("03：parse_http_head 解析 200 chunked 头（状态/chunked/头表/head_bytes）", "[03][net_http]") {
    struct Fx {
        std::string head =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: text/event-stream\r\n"
            "Transfer-Encoding: chunked\r\n"
            "\r\n";
        std::expected<std::optional<net::HttpResponseHead>, NetErr> parsed;
    };

    auto build_200_case = [] { return std::make_unique<Fx>(); };
    auto run_parse_200 = [](Fx& fx) { fx.parsed = net::parse_http_head(fx.head); };
    auto expect_chunked_200 = [](const Fx& fx) {
        REQUIRE(fx.parsed.has_value());
        REQUIRE(fx.parsed->has_value());
        REQUIRE(fx.parsed->value().status == 200);
        REQUIRE(fx.parsed->value().chunked);
        REQUIRE_FALSE(fx.parsed->value().content_length.has_value());
        REQUIRE(fx.parsed->value().headers.size() == 2u);
        REQUIRE(fx.parsed->value().headers[0].name == "Content-Type");
        REQUIRE(fx.parsed->value().head_bytes == fx.head.size());
    };

    auto fx = build_200_case();
    run_parse_200(*fx);
    expect_chunked_200(*fx);
}

TEST_CASE("03：parse_http_head 解析 401 与 Content-Length（不置 chunked）", "[03][net_http]") {
    struct Fx {
        std::string r401 = "HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\n\r\n";
        std::string r200 = "HTTP/1.1 200 OK\r\nContent-Length: 42\r\n\r\n";
        std::expected<std::optional<net::HttpResponseHead>, NetErr> parsed401;
        std::expected<std::optional<net::HttpResponseHead>, NetErr> parsed200;
    };

    auto build_cl_case = [] { return std::make_unique<Fx>(); };
    auto run_parse_statuses = [](Fx& fx) {
        fx.parsed401 = net::parse_http_head(fx.r401);
        fx.parsed200 = net::parse_http_head(fx.r200);
    };
    auto expect_statuses_and_lengths = [](const Fx& fx) {
        REQUIRE(fx.parsed401.has_value());
        REQUIRE(fx.parsed401->has_value());
        REQUIRE(fx.parsed401->value().status == 401);
        REQUIRE_FALSE(fx.parsed401->value().chunked);
        REQUIRE(fx.parsed401->value().content_length == 0u);
        REQUIRE(fx.parsed200.has_value());
        REQUIRE(fx.parsed200->has_value());
        REQUIRE(fx.parsed200->value().status == 200);
        REQUIRE_FALSE(fx.parsed200->value().chunked);
        REQUIRE(fx.parsed200->value().content_length == 42u);
    };

    auto fx = build_cl_case();
    run_parse_statuses(*fx);
    expect_statuses_and_lengths(*fx);
}

TEST_CASE("03：parse_http_head 头不完整返回 nullopt 不报错", "[03][net_http]") {
    struct Fx {
        std::string partial = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chu";
        std::expected<std::optional<net::HttpResponseHead>, NetErr> parsed;
    };

    auto build_partial_case = [] { return std::make_unique<Fx>(); };
    auto run_parse_partial = [](Fx& fx) { fx.parsed = net::parse_http_head(fx.partial); };
    auto expect_incomplete_not_error = [](const Fx& fx) {
        REQUIRE(fx.parsed.has_value());
        REQUIRE_FALSE(fx.parsed->has_value());   // 未收齐 = 继续缓冲，不是失败
    };

    auto fx = build_partial_case();
    run_parse_partial(*fx);
    expect_incomplete_not_error(*fx);
}

TEST_CASE("03：parse_http_head 状态行与头行畸形返回 kBadStream", "[03][net_http]") {
    struct Fx {
        std::string garbage = "NOT-HTTP\r\n\r\n";
        std::string short_code = "HTTP/1.1 20 OK\r\n\r\n";
        std::string no_colon = "HTTP/1.1 200 OK\r\nBadHeaderLine\r\n\r\n";
        std::expected<std::optional<net::HttpResponseHead>, NetErr> parsed_garbage;
        std::expected<std::optional<net::HttpResponseHead>, NetErr> parsed_code;
        std::expected<std::optional<net::HttpResponseHead>, NetErr> parsed_colon;
    };

    auto build_malformed_case = [] { return std::make_unique<Fx>(); };
    auto run_parse_malformed = [](Fx& fx) {
        fx.parsed_garbage = net::parse_http_head(fx.garbage);
        fx.parsed_code = net::parse_http_head(fx.short_code);
        fx.parsed_colon = net::parse_http_head(fx.no_colon);
    };
    auto expect_bad_stream = [](const Fx& fx) {
        REQUIRE_FALSE(fx.parsed_garbage.has_value());
        REQUIRE(fx.parsed_garbage.error() == NetErr::kBadStream);
        REQUIRE_FALSE(fx.parsed_code.has_value());
        REQUIRE(fx.parsed_code.error() == NetErr::kBadStream);
        REQUIRE_FALSE(fx.parsed_colon.has_value());
        REQUIRE(fx.parsed_colon.error() == NetErr::kBadStream);
    };

    auto fx = build_malformed_case();
    run_parse_malformed(*fx);
    expect_bad_stream(*fx);
}

TEST_CASE("03：parse_http_head 拒绝非 HTTP/1.x 状态行（HTTP/2 不支持）", "[03][net_http]") {
    struct Fx {
        std::string http2 = "HTTP/2 200\r\nContent-Length: 0\r\n\r\n";
        std::string http10 = "HTTP/1.0 200 OK\r\nContent-Length: 0\r\n\r\n";
        std::expected<std::optional<net::HttpResponseHead>, NetErr> parsed_http2;
        std::expected<std::optional<net::HttpResponseHead>, NetErr> parsed_http10;
    };

    auto build_version_case = [] { return std::make_unique<Fx>(); };
    auto run_parse_versions = [](Fx& fx) {
        fx.parsed_http2 = net::parse_http_head(fx.http2);
        fx.parsed_http10 = net::parse_http_head(fx.http10);
    };
    auto expect_only_http1 = [](const Fx& fx) {
        REQUIRE_FALSE(fx.parsed_http2.has_value());
        REQUIRE(fx.parsed_http2.error() == NetErr::kBadStream);
        REQUIRE(fx.parsed_http10.has_value());
        REQUIRE(fx.parsed_http10->has_value());
        REQUIRE_FALSE(fx.parsed_http10->value().http_1_1);
    };

    auto fx = build_version_case();
    run_parse_versions(*fx);
    expect_only_http1(*fx);
}

TEST_CASE("03：parse_http_head 拒绝非数字与冲突的 Content-Length", "[03][net_http]") {
    struct Fx {
        std::string not_num = "HTTP/1.1 200 OK\r\nContent-Length: 12a\r\n\r\n";
        std::string conflict = "HTTP/1.1 200 OK\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\n";
        std::expected<std::optional<net::HttpResponseHead>, NetErr> parsed_num;
        std::expected<std::optional<net::HttpResponseHead>, NetErr> parsed_conflict;
    };

    auto build_bad_cl_case = [] { return std::make_unique<Fx>(); };
    auto run_parse_bad_cl = [](Fx& fx) {
        fx.parsed_num = net::parse_http_head(fx.not_num);
        fx.parsed_conflict = net::parse_http_head(fx.conflict);
    };
    auto expect_bad_stream = [](const Fx& fx) {
        REQUIRE_FALSE(fx.parsed_num.has_value());
        REQUIRE(fx.parsed_num.error() == NetErr::kBadStream);
        REQUIRE_FALSE(fx.parsed_conflict.has_value());
        REQUIRE(fx.parsed_conflict.error() == NetErr::kBadStream);
    };

    auto fx = build_bad_cl_case();
    run_parse_bad_cl(*fx);
    expect_bad_stream(*fx);
}

TEST_CASE("03：parse_http_head 头超 16KB 上限返回 kTooLarge", "[03][net_http]") {
    struct Fx {
        std::string over_limit = "HTTP/1.1 200 OK\r\nX-Pad: " + std::string(16 * 1024, 'a') +
                                 "\r\n\r\n";
        std::expected<std::optional<net::HttpResponseHead>, NetErr> parsed;
    };

    auto build_over_limit_case = [] { return std::make_unique<Fx>(); };
    auto run_parse_over_limit = [](Fx& fx) { fx.parsed = net::parse_http_head(fx.over_limit); };
    auto expect_too_large = [](const Fx& fx) {
        REQUIRE_FALSE(fx.parsed.has_value());
        REQUIRE(fx.parsed.error() == NetErr::kTooLarge);
    };

    auto fx = build_over_limit_case();
    run_parse_over_limit(*fx);
    expect_too_large(*fx);
}

// ===== P1.3 chunked 解码 =====

TEST_CASE("03：decode_chunked 完整块一次解出并置 done", "[03][net_http]") {
    struct Fx {
        net::ChunkState st;
        std::string wire = "5\r\nhello\r\n0\r\n\r\n";
        std::expected<std::string, NetErr> out;
    };

    auto build_whole_case = [] { return std::make_unique<Fx>(); };
    auto run_decode_whole = [](Fx& fx) { fx.out = net::decode_chunked(fx.st, fx.wire); };
    auto expect_hello_done = [](const Fx& fx) {
        REQUIRE(fx.out.has_value());
        REQUIRE(*fx.out == "hello");
        REQUIRE(fx.st.done);
    };

    auto fx = build_whole_case();
    run_decode_whole(*fx);
    expect_hello_done(*fx);
}

TEST_CASE("03：decode_chunked 尺寸行与数据跨喂分片缓冲后解出", "[03][net_http]") {
    struct Fx {
        net::ChunkState st;
        std::string part1 = "5\r\nhel";   // 尺寸行完整、数据半截
        std::string part2 = "lo\r\n0\r\n\r\n";
        std::expected<std::string, NetErr> out1;
        std::expected<std::string, NetErr> out2;
        bool done_after_part1 = true;     // 喂 part2 前采样中间态（哨兵反置：期望 false）
    };

    auto build_split_case = [] { return std::make_unique<Fx>(); };
    auto run_decode_split = [](Fx& fx) {
        fx.out1 = net::decode_chunked(fx.st, fx.part1);
        fx.done_after_part1 = fx.st.done;   // 喂 part2 前采样中间态
        fx.out2 = net::decode_chunked(fx.st, fx.part2);
    };
    auto expect_buffered_join = [](const Fx& fx) {
        REQUIRE(fx.out1.has_value());
        REQUIRE(fx.out1->empty());           // 半块缓冲，尚无产出
        REQUIRE_FALSE(fx.done_after_part1);  // 未收齐全块不得置 done
        REQUIRE(fx.out2.has_value());
        REQUIRE(*fx.out2 == "hello");        // 补齐后解出
        REQUIRE(fx.st.done);
    };

    auto fx = build_split_case();
    run_decode_split(*fx);
    expect_buffered_join(*fx);
}

TEST_CASE("03：decode_chunked 终止块置 done 后忽略 trailer 与后续入参", "[03][net_http]") {
    struct Fx {
        net::ChunkState st;
        std::string terminal = "0\r\nX-Trailer: v\r\n\r\n";   // 终止块带 trailer
        std::string after = "9\r\njunkjunk\r\n";
        std::expected<std::string, NetErr> out1;
        std::expected<std::string, NetErr> out2;
    };

    auto build_terminal_case = [] { return std::make_unique<Fx>(); };
    auto run_decode_terminal = [](Fx& fx) {
        fx.out1 = net::decode_chunked(fx.st, fx.terminal);
        fx.out2 = net::decode_chunked(fx.st, fx.after);
    };
    auto expect_ignores_after_done = [](const Fx& fx) {
        REQUIRE(fx.out1.has_value());
        REQUIRE(fx.out1->empty());
        REQUIRE(fx.st.done);
        REQUIRE(fx.out2.has_value());
        REQUIRE(fx.out2->empty());           // done 后入参一律忽略（含 trailer 之后的垃圾）
        REQUIRE(*fx.out2 != "junkjunk");
    };

    auto fx = build_terminal_case();
    run_decode_terminal(*fx);
    expect_ignores_after_done(*fx);
}

TEST_CASE("03：decode_chunked 非法尺寸行返回 kBadStream", "[03][net_http]") {
    struct Fx {
        net::ChunkState st;
        std::string not_hex = "xyz\r\nhello\r\n";
        std::string empty_size = "\r\n";
        std::expected<std::string, NetErr> out_hex;
        std::expected<std::string, NetErr> out_empty;
    };

    auto build_bad_size_case = [] { return std::make_unique<Fx>(); };
    auto run_decode_bad_size = [](Fx& fx) {
        fx.out_hex = net::decode_chunked(fx.st, fx.not_hex);
        net::ChunkState fresh;
        fx.out_empty = net::decode_chunked(fresh, fx.empty_size);
    };
    auto expect_bad_stream = [](const Fx& fx) {
        REQUIRE_FALSE(fx.out_hex.has_value());
        REQUIRE(fx.out_hex.error() == NetErr::kBadStream);
        REQUIRE_FALSE(fx.out_empty.has_value());
        REQUIRE(fx.out_empty.error() == NetErr::kBadStream);
    };

    auto fx = build_bad_size_case();
    run_decode_bad_size(*fx);
    expect_bad_stream(*fx);
}

TEST_CASE("03：decode_chunked 超 16MB 单块与超长尺寸行返回 kTooLarge", "[03][net_http]") {
    struct Fx {
        net::ChunkState st;
        std::string huge_size = "1000001\r\n";                     // 0x1000001 = 16MB+1
        std::string endless_line = std::string(1025, 'a');         // 无 CRLF 的超长尺寸行
        std::expected<std::string, NetErr> out_huge;
        std::expected<std::string, NetErr> out_line;
    };

    auto build_over_limit_case = [] { return std::make_unique<Fx>(); };
    auto run_decode_over_limit = [](Fx& fx) {
        fx.out_huge = net::decode_chunked(fx.st, fx.huge_size);
        net::ChunkState fresh;
        fx.out_line = net::decode_chunked(fresh, fx.endless_line);
    };
    auto expect_too_large = [](const Fx& fx) {
        REQUIRE_FALSE(fx.out_huge.has_value());
        REQUIRE(fx.out_huge.error() == NetErr::kTooLarge);
        REQUIRE_FALSE(fx.out_line.has_value());
        REQUIRE(fx.out_line.error() == NetErr::kTooLarge);
    };

    auto fx = build_over_limit_case();
    run_decode_over_limit(*fx);
    expect_too_large(*fx);
}

// ===== P1.4 体边界三形态 =====

TEST_CASE("03：body_form 按响应头推导三种体边界（chunked 优先）", "[03][net_http]") {
    struct Fx {
        net::HttpResponseHead chunked_head;                 // 初值全 false/nullopt = kEof 形
        net::HttpResponseHead cl_head;
        net::HttpResponseHead bare_head;
        net::BodyForm chunked_form = net::BodyForm::kEof;   // 哨兵反置：期望 kChunked
        net::BodyForm cl_form = net::BodyForm::kEof;        // 哨兵反置：期望 kContentLength
        net::BodyForm bare_form = net::BodyForm::kChunked;  // 哨兵反置：期望 kEof
    };

    auto build_head_trio = [] {
        auto fx = std::make_unique<Fx>();
        fx->chunked_head.chunked = true;
        fx->chunked_head.content_length = 7;   // chunked 与 CL 并存时 TE 覆盖 CL
        fx->cl_head.content_length = 7;
        return fx;
    };
    auto run_derive_forms = [](Fx& fx) {
        fx.chunked_form = net::body_form(fx.chunked_head);
        fx.cl_form = net::body_form(fx.cl_head);
        fx.bare_form = net::body_form(fx.bare_head);
    };
    auto expect_three_forms = [](const Fx& fx) {
        REQUIRE(fx.chunked_form == net::BodyForm::kChunked);
        REQUIRE(fx.cl_form == net::BodyForm::kContentLength);
        REQUIRE(fx.bare_form == net::BodyForm::kEof);
    };

    auto fx = build_head_trio();
    run_derive_forms(*fx);
    expect_three_forms(*fx);
}

TEST_CASE("03：body_complete 三形态各自判完整", "[03][net_http]") {
    struct Fx {
        bool eof_done = false;        // kEof + eof：期望 true
        bool eof_pending = true;      // kEof + 未 eof：期望 false
        bool cl_full = false;         // kContentLength 收满：期望 true
        bool cl_short = true;         // kContentLength 未收满：期望 false
        bool chunk_ended = false;     // kChunked 见终止块：期望 true
        bool chunk_pending = true;    // kChunked 未见终止块：期望 false
    };

    auto build_boundary_cases = [] { return std::make_unique<Fx>(); };
    auto run_judge_completeness = [](Fx& fx) {
        fx.eof_done = net::body_complete(net::BodyForm::kEof, 0, 10, false, true);
        fx.eof_pending = net::body_complete(net::BodyForm::kEof, 0, 10, false, false);
        fx.cl_full = net::body_complete(net::BodyForm::kContentLength, 5, 5, false, false);
        fx.cl_short = net::body_complete(net::BodyForm::kContentLength, 5, 4, false, false);
        fx.chunk_ended = net::body_complete(net::BodyForm::kChunked, 0, 9, true, false);
        fx.chunk_pending = net::body_complete(net::BodyForm::kChunked, 0, 9, false, false);
    };
    auto expect_each_form_decides = [](const Fx& fx) {
        REQUIRE(fx.eof_done);
        REQUIRE_FALSE(fx.eof_pending);
        REQUIRE(fx.cl_full);
        REQUIRE_FALSE(fx.cl_short);
        REQUIRE(fx.chunk_ended);
        REQUIRE_FALSE(fx.chunk_pending);
    };

    auto fx = build_boundary_cases();
    run_judge_completeness(*fx);
    expect_each_form_decides(*fx);
}
