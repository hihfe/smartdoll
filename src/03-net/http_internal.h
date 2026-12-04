#pragma once

// ===== http_internal.h：03 HTTP/1.1 明文客户端纯函数（白盒头，tests 可见） =====
// 连接与传输帧归 03，报文语义（请求体 JSON / model 注入 / SSE）归 06——见
// doc/plans/plan-llm-http-boundary.md P1 与 doc/modules/03-network.md「HTTP 客户端流水线」。
// 本头只放无副作用的查询/变换（可直接单测）；连接/状态机编排住 net.cc（P2 落地）。
// 错误码统一 NetErr（03 的事实码，不依赖 AiErr）；限长与错误处置见各函数注。
// 应用层只 include net.h——本头的类型与函数不跨模块直调。

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "net.h"

namespace net {

// ===== 纯函数：查询/变换，无副作用，可直接单测 =====

struct HttpUrl {                 // parse_http_url 产物（装配面拆 addr/path 用）
    std::string host;
    uint16_t    port = 0;
    std::string path;
};

// 仅认 http://（TLS 归本地反代终结）；缺 scheme / 畸形 authority / 端口越界 /
// 含空白或 CR/LF = kBadStream；缺省端口 80、缺省 path "/"；IPv6 字面量一期不支持。
std::expected<HttpUrl, NetErr> parse_http_url(std::string_view url);

struct HostPort {                 // connect 的 addr 装配面（"host:port" / "http://host:port/path"）
    std::string host;
    uint16_t    port = 0;
};

// 出站 connect 地址解析：裸 "host:port"（缺省端口 80）或 http:// URL 的 authority；
// 不认 https://，不认空白/CR/LF，端口 1–65535。
std::expected<HostPort, NetErr> parse_host_port(std::string_view addr);

// HttpRequestSpec → 请求报文（请求行 + 头 + 空行 + body）：
// spec.headers 原样透传（06 填 Content-Type / Accept / Authorization），本函数补
// Host（host = authority，如 "127.0.0.1:8080"）、Content-Length（= body 字节数）与
// Connection（keep_alive ? "keep-alive" : "close"；缺省 close = 一期单发）。
// spec.headers 不得含 Host / Content-Length / Connection（03 保留字段，重复即视为错）。
// method/path/host畸形（空、path 不以 / 起、含空白或 CR/LF）或头名/头值含 CR/LF
// （防头注入，api_key 等外部输入经此）= kBadStream。
std::expected<std::string, NetErr> encode_http_request(const HttpRequestSpec& spec,
                                                       std::string_view host,
                                                       bool keep_alive = false);

struct HttpResponseHead {         // parse_http_head 产物（状态机据此组 206 HttpHead 事件）
    int32_t                 status = 0;         // 状态行状态码
    bool                    chunked = false;    // Transfer-Encoding 含 chunked（优先于 Content-Length）
    std::optional<uint64_t> content_length;     // Content-Length（缺省无 = nullopt）
    std::vector<HttpHeader> headers;            // 全部头（名值裁 OWS 原序，206 事件透出）
    size_t                  head_bytes = 0;     // 头（含 \r\n\r\n）字节数，正文从此偏移起
    bool                    http_1_1 = true;    // 版本（keep-alive 缺省判定：1.1 默认可复用）
};

// 未收齐 = nullopt（调用方继续缓冲，头总长 16KB 限内）；头超 16KB = kTooLarge；
// 状态行/头行畸形（无冒号）、Content-Length 非数字或重复冲突 = kBadStream。
std::expected<std::optional<HttpResponseHead>, NetErr> parse_http_head(std::string_view bytes);

struct ChunkState {               // 每连接一份：chunked 解码状态
    std::string acc;              // 未解完字节（半行/半块缓冲）
    uint64_t    expect = 0;       // 当前期望数据字节数；0 = 待读尺寸行
    bool        done = false;     // 见终止块（0 尺寸）；此后忽略一切入参（含 trailer）
};

// 追加 data，返回本次解出的正文（可能为空）；
// 尺寸行非法 / 块后 CRLF 缺失 = kBadStream；尺寸行超 1KB / 单块超 16MB = kTooLarge。
std::expected<std::string, NetErr> decode_chunked(ChunkState& st, std::string_view data);

// ===== 体边界（P1.4）：Content-Length / chunked / EOF 三种结束 =====

enum class BodyForm : uint8_t { kContentLength, kChunked, kEof };

// 由响应头推导体边界形态：chunked 优先（RFC：TE 覆盖 CL），其次 Content-Length，
// 两者皆无 = 读到连接关闭（EOF）。
BodyForm body_form(const HttpResponseHead&);

// 体是否按帧完整结束（207 why=0 候选）：
//   kEof           —— 连接关闭即完整（EOF 就是该形的帧界）；
//   kContentLength —— 收满 content_length 即完整；先 EOF = 截断（返回 false）；
//   kChunked       —— 见终止块即完整；先 EOF = 截断（返回 false）。
// 返回 false 且 eof = 截断（why!=0）；返回 false 且 !eof = 还在收。
bool body_complete(BodyForm form, uint64_t content_length, uint64_t received, bool chunk_done,
                   bool eof);

}  // namespace net
