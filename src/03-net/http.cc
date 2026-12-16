// ===== http.cc：03 HTTP/1.1 明文客户端纯函数（连接/状态机编排住 net.cc，P2） =====
// 契约与白盒声明：src/03-net/http_internal.h；错误码统一 NetErr。
// 归属：连接与传输帧（状态行/头/chunked/体边界/限长）归 03；请求体 JSON、model 注入、
// SSE 断句归 06——本文件不做 model 注入（P1.1：无 model 注入）。
// 迁移源：src/06-ai/llm_http.cc 的同名纯函数（P3 删 06 半边时以本文件为准）。

#include "http_internal.h"

#include <charconv>

namespace net {
namespace {

std::string_view trim_ws(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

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

// 请求行/Host 不许带空白与 CR/LF（防请求行注入与头注入）
bool has_forbidden_char(std::string_view s) {
    for (const char c : s)
        if (c == '\r' || c == '\n' || c == ' ' || c == '\t') return true;
    return false;
}

// 03 保留头：连接与定界由 03 补，06 不得自带（重复即错，防两处打架）
bool is_reserved_header(std::string_view name) {
    return ascii_iequals(name, "host") || ascii_iequals(name, "content-length") ||
           ascii_iequals(name, "connection");
}

}  // namespace

std::expected<HttpUrl, NetErr> parse_http_url(std::string_view url) {
    constexpr std::string_view kScheme = "http://";
    if (!url.starts_with(kScheme))
        return std::unexpected(NetErr::kBadStream);   // https:// 等：TLS 归本地反代
    const std::string_view rest = url.substr(kScheme.size());
    if (rest.empty()) return std::unexpected(NetErr::kBadStream);
    const size_t slash = rest.find('/');
    const std::string_view authority =
        slash == std::string_view::npos ? rest : rest.substr(0, slash);
    HttpUrl out;
    out.path = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
    if (authority.empty() || authority.front() == '[')
        return std::unexpected(NetErr::kBadStream);   // 空 host / IPv6 字面量一期不支持
    std::string_view host = authority;
    std::string_view port_sv;
    if (const size_t colon = authority.rfind(':'); colon != std::string_view::npos) {
        host = authority.substr(0, colon);
        port_sv = authority.substr(colon + 1);
        if (host.find(':') != std::string_view::npos)
            return std::unexpected(NetErr::kBadStream);   // 未加方括号的 IPv6
    }
    if (host.empty()) return std::unexpected(NetErr::kBadStream);
    if (has_forbidden_char(host) || has_forbidden_char(port_sv))
        return std::unexpected(NetErr::kBadStream);   // 空白/CR/LF 注入
    out.host = std::string(host);
    if (port_sv.empty()) {
        out.port = 80;
    } else {
        uint32_t port = 0;
        for (const char c : port_sv) {
            if (c < '0' || c > '9') return std::unexpected(NetErr::kBadStream);
            port = port * 10 + uint32_t(c - '0');
            if (port > 65535) return std::unexpected(NetErr::kBadStream);
        }
        if (port == 0) return std::unexpected(NetErr::kBadStream);
        out.port = uint16_t(port);
    }
    return out;
}

std::expected<HostPort, NetErr> parse_host_port(std::string_view addr) {
    std::string url;
    if (addr.starts_with("http://")) {
        url.assign(addr);
    } else if (addr.starts_with("https://") || addr.starts_with("http:/") ||
               addr.starts_with("http:")) {
        return std::unexpected(NetErr::kBadStream);   // TLS / 畸形 scheme
    } else {
        url = "http://" + std::string(addr);          // 裸 "host:port"
    }
    const auto parsed = parse_http_url(url);
    if (!parsed) return std::unexpected(parsed.error());
    return HostPort{parsed->host, parsed->port};
}

std::expected<std::string, NetErr> encode_http_request(const HttpRequestSpec& spec,
                                                       std::string_view host, bool keep_alive) {
    if (spec.method.empty() || has_forbidden_char(spec.method))
        return std::unexpected(NetErr::kBadStream);
    if (spec.path.empty() || spec.path.front() != '/' || has_forbidden_char(spec.path))
        return std::unexpected(NetErr::kBadStream);
    if (host.empty() || has_forbidden_char(host))
        return std::unexpected(NetErr::kBadStream);
    for (const auto& h : spec.headers) {
        if (h.name.empty() || h.value.find_first_of("\r\n") != std::string::npos)
            return std::unexpected(NetErr::kBadStream);   // 头名空 / 头值 CR/LF 注入
        if (is_reserved_header(h.name))
            return std::unexpected(NetErr::kBadStream);   // Host/Content-Length/Connection 归 03
    }
    std::string req;
    req.reserve(spec.body.size() + 256);
    req += spec.method;
    req += ' ';
    req += spec.path;
    req += " HTTP/1.1\r\nHost: ";
    req += host;
    req += "\r\n";
    for (const auto& h : spec.headers) {
        req += h.name;
        req += ": ";
        req += h.value;
        req += "\r\n";
    }
    req += "Content-Length: ";
    req += std::to_string(spec.body.size());
    req += keep_alive ? "\r\nConnection: keep-alive\r\n\r\n" : "\r\nConnection: close\r\n\r\n";
    req += spec.body;
    return req;
}

std::expected<std::optional<HttpResponseHead>, NetErr> parse_http_head(
    std::string_view bytes) {
    constexpr size_t kMaxHeadBytes = 16 * 1024;   // 头膨胀上限（防恶意/坏流）
    const size_t end = bytes.find("\r\n\r\n");
    if (end == std::string_view::npos) {
        if (bytes.size() > kMaxHeadBytes)
            return std::unexpected(NetErr::kTooLarge);
        return std::optional<HttpResponseHead>(std::nullopt);   // 未收齐
    }
    const size_t head_bytes = end + 4;
    if (head_bytes > kMaxHeadBytes) return std::unexpected(NetErr::kTooLarge);
    const size_t line_end = bytes.find("\r\n");
    const std::string_view status_line = bytes.substr(0, line_end);
    if (!status_line.starts_with("HTTP/1.0") && !status_line.starts_with("HTTP/1.1"))
        return std::unexpected(NetErr::kBadStream);   // 只支持 HTTP/1.x；HTTP/2 是二进制帧，不支持
    const size_t sp1 = status_line.find(' ');
    if (sp1 == std::string_view::npos)
        return std::unexpected(NetErr::kBadStream);
    std::string_view code = status_line.substr(sp1 + 1);
    if (const size_t sp2 = code.find(' '); sp2 != std::string_view::npos) code = code.substr(0, sp2);
    if (code.size() != 3) return std::unexpected(NetErr::kBadStream);
    int status = 0;
    for (const char c : code) {
        if (c < '0' || c > '9') return std::unexpected(NetErr::kBadStream);
        status = status * 10 + (c - '0');
    }
    HttpResponseHead head;
    head.status = status;
    head.head_bytes = head_bytes;
    head.http_1_1 = status_line.starts_with("HTTP/1.1");
    for (size_t p = line_end + 2; p < end;) {
        const size_t eol = bytes.find("\r\n", p);
        if (eol == std::string_view::npos || eol > end) break;
        const std::string_view line = bytes.substr(p, eol - p);
        p = eol + 2;
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos)
            return std::unexpected(NetErr::kBadStream);   // 头行无冒号 = 畸形
        const std::string_view name = trim_ws(line.substr(0, colon));
        const std::string_view value = trim_ws(line.substr(colon + 1));
        if (name.empty()) return std::unexpected(NetErr::kBadStream);
        if (ascii_iequals(name, "transfer-encoding") && ascii_contains_ci(value, "chunked"))
            head.chunked = true;
        if (ascii_iequals(name, "content-length")) {
            uint64_t len = 0;
            if (value.empty()) return std::unexpected(NetErr::kBadStream);
            for (const char c : value) {
                if (c < '0' || c > '9') return std::unexpected(NetErr::kBadStream);
                len = len * 10 + uint64_t(c - '0');
            }
            if (head.content_length && *head.content_length != len)
                return std::unexpected(NetErr::kBadStream);   // 重复冲突（ smuggling 面）
            head.content_length = len;
        }
        head.headers.push_back(HttpHeader{std::string(name), std::string(value)});
    }
    return std::optional<HttpResponseHead>(std::move(head));
}

std::expected<std::string, NetErr> decode_chunked(ChunkState& st, std::string_view data) {
    constexpr size_t   kMaxSizeLineBytes = 1024;       // 尺寸行（含扩展）膨胀上限
    constexpr uint64_t kMaxChunkBytes    = 16ull << 20; // 单块上限（防坏流等巨量）
    if (st.done) return std::string{};                 // 终止块后忽略一切入参
    st.acc.append(data);
    std::string out;
    for (;;) {
        if (st.expect == 0) {
            if (st.done) break;   // 终止块后忽略 trailer
            const size_t eol = st.acc.find("\r\n");
            if (eol == std::string::npos) {
                if (st.acc.size() > kMaxSizeLineBytes)
                    return std::unexpected(NetErr::kTooLarge);
                break;   // 尺寸行未收齐
            }
            std::string_view line(st.acc.data(), eol);
            const size_t semi = line.find(';');
            const std::string_view hex = semi == std::string_view::npos ? line : line.substr(0, semi);
            if (hex.empty()) return std::unexpected(NetErr::kBadStream);
            uint64_t value = 0;
            for (const char c : hex) {
                int digit;
                if (c >= '0' && c <= '9') digit = c - '0';
                else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
                else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
                else return std::unexpected(NetErr::kBadStream);
                value = value * 16 + uint64_t(digit);
                if (value > kMaxChunkBytes) return std::unexpected(NetErr::kTooLarge);
            }
            st.acc.erase(0, eol + 2);
            if (value == 0) {
                st.done = true;
                st.acc.clear();
                break;
            }
            st.expect = value;
        } else {
            if (st.acc.size() < st.expect + 2) break;   // 数据 + CRLF 未收齐
            out.append(st.acc.data(), size_t(st.expect));
            if (st.acc[size_t(st.expect)] != '\r' || st.acc[size_t(st.expect) + 1] != '\n')
                return std::unexpected(NetErr::kBadStream);
            st.acc.erase(0, size_t(st.expect) + 2);
            st.expect = 0;
        }
    }
    return out;
}

BodyForm body_form(const HttpResponseHead& head) {
    if (head.chunked) return BodyForm::kChunked;        // RFC：TE 覆盖 CL
    if (head.content_length) return BodyForm::kContentLength;
    return BodyForm::kEof;
}

bool body_complete(BodyForm form, uint64_t content_length, uint64_t received, bool chunk_done,
                   bool eof) {
    switch (form) {
        case BodyForm::kEof:           return eof;
        case BodyForm::kContentLength: return received >= content_length;
        case BodyForm::kChunked:       return chunk_done;
    }
    return false;
}

}  // namespace net
