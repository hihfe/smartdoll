#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "net.h"

namespace net {

struct HttpUrl {
    std::string host;
    uint16_t    port = 0;
    std::string path;
};

std::expected<HttpUrl, NetErr> parse_http_url(std::string_view url);

struct HostPort {
    std::string host;
    uint16_t    port = 0;
};

std::expected<HostPort, NetErr> parse_host_port(std::string_view addr);

std::expected<std::string, NetErr> encode_http_request(const HttpRequestSpec& spec,
                                                       std::string_view host,
                                                       bool keep_alive = false);

struct HttpResponseHead {
    int32_t                 status = 0;
    bool                    chunked = false;
    std::optional<uint64_t> content_length;
    std::vector<HttpHeader> headers;
    size_t                  head_bytes = 0;
    bool                    http_1_1 = true;
};

std::expected<std::optional<HttpResponseHead>, NetErr> parse_http_head(std::string_view bytes);

struct ChunkState {
    std::string acc;
    uint64_t    expect = 0;
    bool        done = false;
};

std::expected<std::string, NetErr> decode_chunked(ChunkState& st, std::string_view data);

enum class BodyForm : uint8_t { kContentLength, kChunked, kEof };

BodyForm body_form(const HttpResponseHead&);

bool body_complete(BodyForm form, uint64_t content_length, uint64_t received, bool chunk_done,
                   bool eof);

}
