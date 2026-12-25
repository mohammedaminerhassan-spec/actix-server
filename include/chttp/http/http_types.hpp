#pragma once

#include "chttp/core/config.hpp"
#include "chttp/core/simd.hpp"
#include "chttp/core/small_vector.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace chttp {

enum class HttpMethod : std::uint8_t {
    GET = 0,
    POST,
    PUT,
    DELETE_,
    PATCH,
    HEAD,
    OPTIONS,
    CONNECT,
    TRACE,
    UNKNOWN
};

[[nodiscard]] CHTTP_FORCE_INLINE std::string_view method_to_string(HttpMethod m) noexcept {
    switch (m) {
        case HttpMethod::GET:     return "GET";
        case HttpMethod::POST:    return "POST";
        case HttpMethod::PUT:     return "PUT";
        case HttpMethod::DELETE_: return "DELETE";
        case HttpMethod::PATCH:   return "PATCH";
        case HttpMethod::HEAD:    return "HEAD";
        case HttpMethod::OPTIONS: return "OPTIONS";
        case HttpMethod::CONNECT: return "CONNECT";
        case HttpMethod::TRACE:   return "TRACE";
        default:                  return "UNKNOWN";
    }
}

[[nodiscard]] CHTTP_FORCE_INLINE HttpMethod parse_method(std::string_view s) noexcept {
    switch (s.size()) {
        case 3:
            if (s[0] == 'G' && s[1] == 'E' && s[2] == 'T') return HttpMethod::GET;
            if (s[0] == 'P' && s[1] == 'U' && s[2] == 'T') return HttpMethod::PUT;
            break;
        case 4:
            if (s == "POST") return HttpMethod::POST;
            if (s == "HEAD") return HttpMethod::HEAD;
            break;
        case 5:
            if (s == "PATCH") return HttpMethod::PATCH;
            if (s == "TRACE") return HttpMethod::TRACE;
            break;
        case 6:
            if (s == "DELETE") return HttpMethod::DELETE_;
            break;
        case 7:
            if (s == "OPTIONS") return HttpMethod::OPTIONS;
            if (s == "CONNECT") return HttpMethod::CONNECT;
            break;
        default:
            break;
    }
    return HttpMethod::UNKNOWN;
}

[[nodiscard]] CHTTP_FORCE_INLINE std::string_view status_reason(int code) noexcept {
    switch (code) {
        case 100: return "Continue";
        case 101: return "Switching Protocols";
        case 200: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 415: return "Unsupported Media Type";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default:  return "OK";
    }
}

// Zero-copy header slice pointing directly into recv buffer or static literal
struct Header {
    std::string_view name;
    std::string_view value;
};

using HeaderList = FixedVector<Header, kMaxHeaders>;

struct RouteParam {
    std::string_view key;
    std::string_view value;
};

using RouteParamList = FixedVector<RouteParam, kMaxRouteParams>;

// Zero-copy parsed HTTP/1.x Request
struct HttpRequest {
    HttpMethod       method         = HttpMethod::UNKNOWN;
    std::uint8_t     minor_version  = 1;
    bool             keep_alive     = true;
    bool             chunked        = false;
    bool             is_websocket   = false;
    std::size_t      content_length = 0;
    std::string_view target;          // raw path + ?query
    std::string_view path;            // path only
    std::string_view query;           // query without '?'
    std::string_view body;            // slice into recv buffer or assembled buffer
    HeaderList       headers;
    RouteParamList   params;

    CHTTP_FORCE_INLINE void reset() noexcept {
        method = HttpMethod::UNKNOWN;
        minor_version = 1;
        keep_alive = true;
        chunked = false;
        is_websocket = false;
        content_length = 0;
        target = {};
        path = {};
        query = {};
        body = {};
        headers.clear();
        params.clear();
    }

    [[nodiscard]] CHTTP_FORCE_INLINE std::string_view get_header(std::string_view name) const noexcept {
        for (const auto& h : headers) {
            if (simd::eq_icase(h.name, name)) return h.value;
        }
        return {};
    }

    [[nodiscard]] CHTTP_FORCE_INLINE std::string_view param(std::string_view key) const noexcept {
        for (const auto& p : params) {
            if (p.key == key) return p.value;
        }
        return {};
    }
};

// Zero-copy parsed HTTP/1.x Response
struct HttpResponseView {
    std::uint8_t     minor_version  = 1;
    int              status_code    = 0;
    bool             keep_alive     = true;
    bool             chunked        = false;
    std::size_t      content_length = 0;
    std::string_view reason;
    std::string_view body;
    HeaderList       headers;

    CHTTP_FORCE_INLINE void reset() noexcept {
        minor_version = 1;
        status_code = 0;
        keep_alive = true;
        chunked = false;
        content_length = 0;
        reason = {};
        body = {};
        headers.clear();
    }

    [[nodiscard]] CHTTP_FORCE_INLINE std::string_view get_header(std::string_view name) const noexcept {
        for (const auto& h : headers) {
            if (simd::eq_icase(h.name, name)) return h.value;
        }
        return {};
    }
};

} // namespace chttp
