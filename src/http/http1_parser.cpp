#include "chttp/http/http1_parser.hpp"
#include "chttp/core/simd.hpp"

#include <charconv>
#include <cstring>
#include <limits>

namespace chttp {

namespace {

CHTTP_FORCE_INLINE std::string_view trim_ows(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) sv.remove_suffix(1);
    return sv;
}

CHTTP_FORCE_INLINE const char* find_cr_fast(const char* p, const char* end) noexcept {
    // Tight inline scan for short HTTP lines (avoids libc memchr call overhead!)
    const char* limit = (end - p) < 64 ? end : (p + 64);
    while (p < limit) {
        if (CHTTP_UNLIKELY(*p == '\r')) return p;
        ++p;
    }
    if (p == end) return nullptr;
    return simd::find_byte(p, static_cast<std::size_t>(end - p), '\r');
}

CHTTP_FORCE_INLINE const char* find_char_fast(const char* p, const char* end, char target) noexcept {
    const char* limit = (end - p) < 64 ? end : (p + 64);
    while (p < limit) {
        if (CHTTP_UNLIKELY(*p == target)) return p;
        ++p;
    }
    if (p == end) return nullptr;
    return simd::find_byte(p, static_cast<std::size_t>(end - p), target);
}

CHTTP_FORCE_INLINE bool parse_size_dec(std::string_view sv, std::size_t& out) noexcept {
    if (CHTTP_UNLIKELY(sv.empty())) return false;
    constexpr std::size_t kMaxVal = (std::numeric_limits<std::size_t>::max)();
    std::size_t val = 0;
    for (char ch : sv) {
        const unsigned d = static_cast<unsigned>(ch - '0');
        if (CHTTP_UNLIKELY(d > 9u)) return false;
        if (CHTTP_UNLIKELY(val > (kMaxVal - d) / 10u)) return false;
        val = val * 10u + d;
    }
    out = val;
    return true;
}

CHTTP_FORCE_INLINE bool header_has_token_icase(std::string_view val, std::string_view token) noexcept {
    while (!val.empty()) {
        const char* comma = simd::find_byte(val.data(), val.size(), ',');
        std::string_view part = comma ? val.substr(0, static_cast<std::size_t>(comma - val.data())) : val;
        if (simd::eq_icase(trim_ows(part), token)) return true;
        if (!comma) break;
        val.remove_prefix(static_cast<std::size_t>(comma - val.data()) + 1);
    }
    return false;
}

CHTTP_FORCE_INLINE bool parse_size_hex(std::string_view sv, std::size_t& out) noexcept {
    if (sv.empty()) return false;
    if (const char* semi = simd::find_byte(sv.data(), sv.size(), ';')) {
        sv = sv.substr(0, static_cast<std::size_t>(semi - sv.data()));
    }
    sv = trim_ows(sv);
    if (sv.empty()) return false;
    std::size_t val = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val, 16);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) return false;
    out = val;
    return true;
}

} // namespace

// ============================================================================
// Single-Pass Zero-Copy SIMD HTTP/1.1 Request Parser
// ----------------------------------------------------------------------------
// Scans the buffer ONCE (no redundant find_header_end pre-scan!), parsing
// method, target, query, version, headers, and semantic flags in one sweep.
// ============================================================================
ParseResult Http1Parser::parse_request(std::string_view buf, HttpRequest& out,
                                       std::size_t& consumed) noexcept {
    consumed = 0;
    out.reset();

    const char* data = buf.data();
    const std::size_t len = buf.size();
    const char* end = data + len;

    // 1. Parse request line in one pass: METHOD SP TARGET SP HTTP/1.x\r\n
    const char* line_end = find_cr_fast(data, end);
    if (CHTTP_UNLIKELY(!line_end)) {
        return len > (kMaxUriLength + 16384) ? ParseResult::Error : ParseResult::Incomplete;
    }
    if (CHTTP_UNLIKELY(line_end + 1 >= end)) return ParseResult::Incomplete;
    if (CHTTP_UNLIKELY(line_end[1] != '\n')) return ParseResult::Error;

    const char* sp1 = find_char_fast(data, line_end, ' ');
    if (CHTTP_UNLIKELY(!sp1)) return ParseResult::Error;

    out.method = parse_method({data, static_cast<std::size_t>(sp1 - data)});
    if (CHTTP_UNLIKELY(out.method == HttpMethod::UNKNOWN)) return ParseResult::Error;

    const char* target_start = sp1 + 1;
    const char* sp2 = find_char_fast(target_start, line_end, ' ');
    if (CHTTP_UNLIKELY(!sp2)) return ParseResult::Error;

    out.target = {target_start, static_cast<std::size_t>(sp2 - target_start)};
    if (CHTTP_UNLIKELY(out.target.empty() || out.target.size() > kMaxUriLength)) return ParseResult::Error;

    if (const char* q = find_char_fast(target_start, sp2, '?')) {
        const std::size_t qpos = static_cast<std::size_t>(q - target_start);
        out.path = out.target.substr(0, qpos);
        out.query = out.target.substr(qpos + 1);
    } else {
        out.path = out.target;
    }

    const std::size_t ver_len = static_cast<std::size_t>(line_end - (sp2 + 1));
    if (CHTTP_LIKELY(ver_len == 8 && std::memcmp(sp2 + 1, "HTTP/1.1", 8) == 0)) {
        out.minor_version = 1;
        out.keep_alive = true;
    } else if (ver_len == 8 && std::memcmp(sp2 + 1, "HTTP/1.0", 8) == 0) {
        out.minor_version = 0;
        out.keep_alive = false;
    } else {
        return ParseResult::Error;
    }

    // 2. Parse headers line-by-line until empty CRLF line (single pass!)
    const char* p = line_end + 2;
    std::size_t header_block_len = 0;
    bool has_content_length = false;
    for (;;) {
        if (CHTTP_UNLIKELY(p >= end)) return ParseResult::Incomplete;

        // Fast empty-line check ("\r\n")
        if (p[0] == '\r') {
            if (CHTTP_UNLIKELY(p + 1 >= end)) return ParseResult::Incomplete;
            if (CHTTP_UNLIKELY(p[1] != '\n')) return ParseResult::Error;
            header_block_len = static_cast<std::size_t>((p + 2) - data);
            break;
        }

        const char* nl = find_cr_fast(p, end);
        if (CHTTP_UNLIKELY(!nl)) {
            return len > (kMaxUriLength + 16384) ? ParseResult::Error : ParseResult::Incomplete;
        }
        if (CHTTP_UNLIKELY(nl + 1 >= end)) return ParseResult::Incomplete;
        if (CHTTP_UNLIKELY(nl[1] != '\n')) return ParseResult::Error;

        const char* colon = find_char_fast(p, nl, ':');
        if (CHTTP_UNLIKELY(!colon)) return ParseResult::Error;

        const std::string_view name(p, static_cast<std::size_t>(colon - p));
        if (CHTTP_UNLIKELY(name.empty())) return ParseResult::Error;
        const std::string_view value = trim_ows({colon + 1, static_cast<std::size_t>(nl - (colon + 1))});

        if (CHTTP_UNLIKELY(!out.headers.push_back(Header{name, value}))) {
            return ParseResult::Error; // Reject header flood (> kMaxHeaders)
        }

        // Switch on header name length (1-cycle dispatch!)
        switch (name.size()) {
            case 7:
                if (simd::eq_icase(name, "Upgrade") && simd::eq_icase(value, "websocket")) {
                    out.is_websocket = true;
                }
                break;
            case 10:
                if (simd::eq_icase(name, "Connection")) {
                    if (header_has_token_icase(value, "close")) out.keep_alive = false;
                    else if (header_has_token_icase(value, "keep-alive")) out.keep_alive = true;
                }
                break;
            case 14:
                if (simd::eq_icase(name, "Content-Length")) {
                    std::size_t cl = 0;
                    if (CHTTP_UNLIKELY(!parse_size_dec(value, cl))) return ParseResult::Error;
                    if (CHTTP_UNLIKELY(has_content_length && cl != out.content_length)) {
                        return ParseResult::Error; // Conflicting Content-Length (smuggling guard)
                    }
                    has_content_length = true;
                    out.content_length = cl;
                }
                break;
            case 17:
                if (simd::eq_icase(name, "Transfer-Encoding") && header_has_token_icase(value, "chunked")) {
                    out.chunked = true;
                }
                break;
            default:
                break;
        }

        p = nl + 2;
    }

    // Reject conflicting Content-Length + Transfer-Encoding (RFC 9112 smuggling guard)
    if (CHTTP_UNLIKELY(out.chunked && has_content_length)) {
        return ParseResult::Error;
    }

    // 3. Extract body
    if (CHTTP_UNLIKELY(out.chunked)) {
        out.body = buf.substr(header_block_len);
        consumed = header_block_len;
        return ParseResult::Complete;
    }

    if (CHTTP_UNLIKELY(out.content_length > 0)) {
        if (len < header_block_len + out.content_length) {
            return ParseResult::Incomplete;
        }
        out.body = buf.substr(header_block_len, out.content_length);
        consumed = header_block_len + out.content_length;
        return ParseResult::Complete;
    }

    consumed = header_block_len;
    return ParseResult::Complete;
}

ParseResult Http1Parser::parse_response(std::string_view buf, HttpResponseView& out,
                                        std::size_t& consumed) noexcept {
    consumed = 0;
    out.reset();

    const char* data = buf.data();
    const std::size_t len = buf.size();
    const char* end = data + len;

    const char* line_end = simd::find_byte(data, len, '\r');
    if (CHTTP_UNLIKELY(!line_end)) {
        return len > 65536 ? ParseResult::Error : ParseResult::Incomplete;
    }
    if (CHTTP_UNLIKELY(line_end + 1 >= end)) return ParseResult::Incomplete;
    if (CHTTP_UNLIKELY(line_end[1] != '\n')) return ParseResult::Error;

    const std::string_view status_line(data, static_cast<std::size_t>(line_end - data));
    if (CHTTP_UNLIKELY(status_line.size() < 12)) return ParseResult::Error;

    if (CHTTP_LIKELY(std::memcmp(status_line.data(), "HTTP/1.1", 8) == 0)) {
        out.minor_version = 1;
        out.keep_alive = true;
    } else if (std::memcmp(status_line.data(), "HTTP/1.0", 8) == 0) {
        out.minor_version = 0;
        out.keep_alive = false;
    } else {
        return ParseResult::Error;
    }

    if (CHTTP_UNLIKELY(status_line[8] != ' ')) return ParseResult::Error;
    int code = 0;
    const auto [ptr, ec] = std::from_chars(status_line.data() + 9, status_line.data() + 12, code, 10);
    if (ec != std::errc{} || ptr != status_line.data() + 12) return ParseResult::Error;
    out.status_code = code;

    if (status_line.size() > 13 && status_line[12] == ' ') {
        out.reason = status_line.substr(13);
    }

    const char* p = line_end + 2;
    std::size_t header_block_len = 0;
    for (;;) {
        if (CHTTP_UNLIKELY(p >= end)) return ParseResult::Incomplete;
        if (p[0] == '\r') {
            if (CHTTP_UNLIKELY(p + 1 >= end)) return ParseResult::Incomplete;
            if (CHTTP_UNLIKELY(p[1] != '\n')) return ParseResult::Error;
            header_block_len = static_cast<std::size_t>((p + 2) - data);
            break;
        }

        const char* nl = find_cr_fast(p, end);
        if (CHTTP_UNLIKELY(!nl)) {
            return len > 65536 ? ParseResult::Error : ParseResult::Incomplete;
        }
        if (CHTTP_UNLIKELY(nl + 1 >= end)) return ParseResult::Incomplete;
        if (CHTTP_UNLIKELY(nl[1] != '\n')) return ParseResult::Error;

        const char* colon = find_char_fast(p, nl, ':');
        if (CHTTP_UNLIKELY(!colon)) return ParseResult::Error;

        const std::string_view name(p, static_cast<std::size_t>(colon - p));
        const std::string_view value = trim_ows({colon + 1, static_cast<std::size_t>(nl - (colon + 1))});

        if (CHTTP_UNLIKELY(!out.headers.push_back(Header{name, value}))) {
            return ParseResult::Error;
        }

        switch (name.size()) {
            case 10:
                if (simd::eq_icase(name, "Connection")) {
                    if (header_has_token_icase(value, "close")) out.keep_alive = false;
                    else if (header_has_token_icase(value, "keep-alive")) out.keep_alive = true;
                }
                break;
            case 14:
                if (simd::eq_icase(name, "Content-Length")) {
                    if (!parse_size_dec(value, out.content_length)) return ParseResult::Error;
                }
                break;
            case 17:
                if (simd::eq_icase(name, "Transfer-Encoding") && header_has_token_icase(value, "chunked")) {
                    out.chunked = true;
                }
                break;
            default:
                break;
        }

        p = nl + 2;
    }

    if (out.chunked) {
        out.body = buf.substr(header_block_len);
        consumed = header_block_len;
        return ParseResult::Complete;
    }

    if (out.content_length > 0) {
        if (len < header_block_len + out.content_length) {
            return ParseResult::Incomplete;
        }
        out.body = buf.substr(header_block_len, out.content_length);
        consumed = header_block_len + out.content_length;
        return ParseResult::Complete;
    }

    consumed = header_block_len;
    return ParseResult::Complete;
}

ParseResult Http1Parser::decode_chunked(std::string_view src, char* dst, std::size_t dst_cap,
                                        std::size_t& out_decoded, std::size_t& out_consumed) noexcept {
    out_decoded = 0;
    out_consumed = 0;

    std::size_t pos = 0;
    while (pos < src.size()) {
        const char* cr = simd::find_byte(src.data() + pos, src.size() - pos, '\r');
        if (!cr || static_cast<std::size_t>((cr - src.data()) + 1) >= src.size() || cr[1] != '\n') {
            return ParseResult::Incomplete;
        }
        const std::size_t line_len = static_cast<std::size_t>(cr - (src.data() + pos));
        std::size_t chunk_size = 0;
        if (!parse_size_hex(src.substr(pos, line_len), chunk_size)) {
            return ParseResult::Error;
        }
        pos += line_len + 2;

        if (chunk_size == 0) {
            if (pos + 2 > src.size()) return ParseResult::Incomplete;
            if (src[pos] != '\r' || src[pos + 1] != '\n') return ParseResult::Error;
            out_consumed = pos + 2;
            return ParseResult::Complete;
        }

        if (pos + chunk_size + 2 > src.size()) return ParseResult::Incomplete;
        if (out_decoded + chunk_size > dst_cap) return ParseResult::Error;
        std::memcpy(dst + out_decoded, src.data() + pos, chunk_size);
        out_decoded += chunk_size;
        pos += chunk_size;
        if (src[pos] != '\r' || src[pos + 1] != '\n') return ParseResult::Error;
        pos += 2;
    }
    return ParseResult::Incomplete;
}

} // namespace chttp
