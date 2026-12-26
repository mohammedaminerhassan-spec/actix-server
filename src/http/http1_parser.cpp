#include "chttp/http/http1_parser.hpp"
#include "chttp/core/simd.hpp"

#include <charconv>
#include <cstring>
#include <limits>

namespace chttp {

namespace {

CHTTP_FORCE_INLINE std::string_view trim_ows(std::string_view sv) noexcept {
    if (CHTTP_LIKELY(!sv.empty() && sv.front() == ' ')) {
        sv.remove_prefix(1);
        if (CHTTP_LIKELY(sv.empty() || (sv.front() != ' ' && sv.front() != '\t' &&
                                        sv.back() != ' ' && sv.back() != '\t'))) {
            return sv;
        }
    }
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
    return sv;
}

CHTTP_FORCE_INLINE bool has_invalid_header_name_char(std::string_view name) noexcept {
    for (char ch : name) {
        const auto c = static_cast<unsigned char>(ch);
        // `:` is impossible inside `name` (split at first colon by find_char_fast).
        if (CHTTP_UNLIKELY(c <= 0x20 || c >= 0x7F)) return true;
    }
    return false;
}

CHTTP_FORCE_INLINE bool is_host_colon(const char* p) noexcept {
    if constexpr (std::endian::native == std::endian::little) {
        std::uint32_t w = 0;
        std::memcpy(&w, p, 4);
        return (w | 0x20202020u) == 0x74736F68u && p[4] == ':'; // "host:"
    } else {
        return ((static_cast<unsigned char>(p[0]) | 0x20u) == 'h') &&
               ((static_cast<unsigned char>(p[1]) | 0x20u) == 'o') &&
               ((static_cast<unsigned char>(p[2]) | 0x20u) == 's') &&
               ((static_cast<unsigned char>(p[3]) | 0x20u) == 't') &&
               p[4] == ':';
    }
}

CHTTP_FORCE_INLINE const char* find_cr_fast(const char* p, const char* end) noexcept {
    return simd::find_byte(p, static_cast<std::size_t>(end - p), '\r');
}

CHTTP_FORCE_INLINE const char* find_char_fast(const char* p, const char* end, char target) noexcept {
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

CHTTP_FORCE_INLINE bool is_chunked_encoding(std::string_view val) noexcept {
    // Reject ambiguous/stacked encodings (RFC 9112 smuggling guard):
    // accept only a single "chunked" transfer coding.
    return simd::eq_icase_lower_lit(trim_ows(val), "chunked");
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

    // 1. Parse request line: METHOD SP TARGET SP HTTP/1.x\r\n
    // AVX2 fast path: one 32-byte load yields CR/SP/? masks for the whole
    // line (the common case). Any doubt falls back to the generic path
    // below, which reproduces every Error/Incomplete outcome exactly.
    const char* p = nullptr;
    bool line_parsed_fast = false;
#if defined(__AVX2__)
    if (len >= 32) {
        const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data));
        const int cr_mask = _mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, _mm256_set1_epi8('\r')));
        if (cr_mask != 0) {
            const std::size_t cr_pos = static_cast<std::size_t>(std::countr_zero(static_cast<unsigned>(cr_mask)));
            const int sp_mask = _mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, _mm256_set1_epi8(' ')));
            const unsigned sp_before = static_cast<unsigned>(sp_mask) &
                                       (cr_pos >= 32 ? 0xFFFFFFFFu : ((1u << cr_pos) - 1u));
            if (cr_pos + 1 < len && data[cr_pos + 1] == '\n' && std::popcount(sp_before) >= 2) {
                const std::size_t sp1_pos = static_cast<std::size_t>(std::countr_zero(sp_before));
                const unsigned sp_rest = sp_before & (sp_before - 1u);
                // countr_zero(sp_rest) is already the absolute bit offset from `data`.
                const std::size_t sp2_pos = static_cast<std::size_t>(std::countr_zero(sp_rest));
                const std::size_t target_len = sp2_pos - sp1_pos - 1;
                const std::size_t ver_off = sp2_pos + 1;
                const std::size_t ver_len = cr_pos - ver_off;
                const HttpMethod m = (sp1_pos == 3 && data[0] == 'G' && data[1] == 'E' && data[2] == 'T')
                                         ? HttpMethod::GET
                                         : parse_method({data, sp1_pos});
                const bool is11 = ver_len == 8 && std::memcmp(data + ver_off, "HTTP/1.1", 8) == 0;
                const bool is10 = ver_len == 8 && std::memcmp(data + ver_off, "HTTP/1.0", 8) == 0;
                if (m != HttpMethod::UNKNOWN && target_len > 0 && target_len <= kMaxUriLength && (is11 || is10)) {
                    out.method = m;
                    out.target = {data + sp1_pos + 1, target_len};
                    const int q_mask = _mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, _mm256_set1_epi8('?')));
                    const unsigned q_bits = static_cast<unsigned>(q_mask) & sp_before;
                    if (q_bits != 0) {
                        const std::size_t q_pos = static_cast<std::size_t>(std::countr_zero(q_bits));
                        if (q_pos > sp1_pos && q_pos < sp2_pos) {
                            const std::size_t qrel = q_pos - (sp1_pos + 1);
                            out.path  = out.target.substr(0, qrel);
                            out.query = out.target.substr(qrel + 1);
                        } else {
                            out.path = out.target;
                        }
                    } else {
                        out.path = out.target;
                    }
                    out.minor_version = is11 ? 1 : 0;
                    out.keep_alive    = is11;
                    p = data + cr_pos + 2;
                    line_parsed_fast = true;
                }
            }
        }
    }
#endif
    if (!line_parsed_fast) {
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
        p = line_end + 2;
    }

    // 2. Parse headers line-by-line until empty CRLF line (single pass!)
    std::size_t header_block_len = 0;
    bool has_content_length = false;
    bool has_transfer_encoding = false;
    bool has_host = false;
    for (;;) {
        if (CHTTP_UNLIKELY(p >= end)) return ParseResult::Incomplete;

        // Fast empty-line check ("\r\n")
        if (p[0] == '\r') {
            if (CHTTP_UNLIKELY(p + 1 >= end)) return ParseResult::Incomplete;
            if (CHTTP_UNLIKELY(p[1] != '\n')) return ParseResult::Error;
            header_block_len = static_cast<std::size_t>((p + 2) - data);
            break;
        }

        // Reject obs-fold (leading SP/HTAB) per RFC 9112 §5.2
        if (CHTTP_UNLIKELY(p[0] == ' ' || p[0] == '\t')) return ParseResult::Error;

        const char* nl = find_cr_fast(p, end);
        if (CHTTP_UNLIKELY(!nl)) {
            return len > (kMaxUriLength + 16384) ? ParseResult::Error : ParseResult::Incomplete;
        }
        if (CHTTP_UNLIKELY(nl + 1 >= end)) return ParseResult::Incomplete;
        if (CHTTP_UNLIKELY(nl[1] != '\n')) return ParseResult::Error;

        // Ultra-fast path for "Host: ..." (present in virtually every HTTP/1.1 request).
        // `nl` is the first '\r' from `p`, so the header value is guaranteed CR-free.
        if (CHTTP_LIKELY(nl - p >= 5 && is_host_colon(p))) {
            const std::string_view value = trim_ows({p + 5, static_cast<std::size_t>(nl - (p + 5))});
            if (CHTTP_UNLIKELY(!out.headers.push_back(Header{{p, 4}, value}))) {
                return ParseResult::Error;
            }
            has_host = true;
            p = nl + 2;
            continue;
        }

        const char* colon = find_char_fast(p, nl, ':');
        if (CHTTP_UNLIKELY(!colon)) return ParseResult::Error;

        const std::string_view name(p, static_cast<std::size_t>(colon - p));
        if (CHTTP_UNLIKELY(name.empty() || has_invalid_header_name_char(name))) return ParseResult::Error;
        // `nl` is the first '\r' from `p`, so the value cannot contain '\r'.
        const std::string_view value = trim_ows({colon + 1, static_cast<std::size_t>(nl - (colon + 1))});

        if (CHTTP_UNLIKELY(!out.headers.push_back(Header{name, value}))) {
            return ParseResult::Error; // Reject header flood (> kMaxHeaders)
        }

        // Switch on header name length (branch-minimal lowercase literal compare!)
        switch (name.size()) {
            case 4:
                if (simd::eq_icase_lower_lit(name, "host")) {
                    has_host = true;
                }
                break;
            case 7:
                if (simd::eq_icase_lower_lit(name, "upgrade") &&
                    simd::eq_icase_lower_lit(value, "websocket")) {
                    out.is_websocket = true;
                }
                break;
            case 10:
                if (simd::eq_icase_lower_lit(name, "connection")) {
                    if (header_has_token_icase(value, "close")) out.keep_alive = false;
                    else if (header_has_token_icase(value, "keep-alive")) out.keep_alive = true;
                }
                break;
            case 14:
                if (simd::eq_icase_lower_lit(name, "content-length")) {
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
                if (simd::eq_icase_lower_lit(name, "transfer-encoding")) {
                    if (CHTTP_UNLIKELY(has_transfer_encoding || !is_chunked_encoding(value))) {
                        return ParseResult::Error; // Reject duplicate or non-chunked TE
                    }
                    has_transfer_encoding = true;
                    out.chunked = true;
                }
                break;
            default:
                break;
        }

        p = nl + 2;
    }

    // RFC 9112 §3.2: HTTP/1.1 requests MUST include Host
    if (CHTTP_UNLIKELY(out.minor_version == 1 && !has_host)) {
        return ParseResult::Error;
    }

    // Reject ANY Content-Length + Transfer-Encoding combination (RFC 9112 §6.3)
    if (CHTTP_UNLIKELY(has_transfer_encoding && has_content_length)) {
        return ParseResult::Error;
    }

    // 3. Extract body (overflow-safe subtraction check)
    if (CHTTP_UNLIKELY(out.chunked)) {
        out.body = buf.substr(header_block_len);
        consumed = header_block_len;
        return ParseResult::Complete;
    }

    if (CHTTP_UNLIKELY(out.content_length > 0)) {
        if (len - header_block_len < out.content_length) {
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
                                        std::size_t& consumed, bool head_only) noexcept {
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
    bool has_content_length = false;
    bool has_transfer_encoding = false;
    for (;;) {
        if (CHTTP_UNLIKELY(p >= end)) return ParseResult::Incomplete;
        if (p[0] == '\r') {
            if (CHTTP_UNLIKELY(p + 1 >= end)) return ParseResult::Incomplete;
            if (CHTTP_UNLIKELY(p[1] != '\n')) return ParseResult::Error;
            header_block_len = static_cast<std::size_t>((p + 2) - data);
            break;
        }

        if (CHTTP_UNLIKELY(p[0] == ' ' || p[0] == '\t')) return ParseResult::Error;

        const char* nl = find_cr_fast(p, end);
        if (CHTTP_UNLIKELY(!nl)) {
            return len > 65536 ? ParseResult::Error : ParseResult::Incomplete;
        }
        if (CHTTP_UNLIKELY(nl + 1 >= end)) return ParseResult::Incomplete;
        if (CHTTP_UNLIKELY(nl[1] != '\n')) return ParseResult::Error;

        const char* colon = find_char_fast(p, nl, ':');
        if (CHTTP_UNLIKELY(!colon)) return ParseResult::Error;

        const std::string_view name(p, static_cast<std::size_t>(colon - p));
        if (CHTTP_UNLIKELY(name.empty() || has_invalid_header_name_char(name))) return ParseResult::Error;
        // `nl` is the first '\r' from `p`, so the value cannot contain '\r'.
        const std::string_view value = trim_ows({colon + 1, static_cast<std::size_t>(nl - (colon + 1))});

        if (CHTTP_UNLIKELY(!out.headers.push_back(Header{name, value}))) {
            return ParseResult::Error;
        }

        switch (name.size()) {
            case 10:
                if (simd::eq_icase_lower_lit(name, "connection")) {
                    if (header_has_token_icase(value, "close")) out.keep_alive = false;
                    else if (header_has_token_icase(value, "keep-alive")) out.keep_alive = true;
                }
                break;
            case 14:
                if (simd::eq_icase_lower_lit(name, "content-length")) {
                    std::size_t cl = 0;
                    if (!parse_size_dec(value, cl)) return ParseResult::Error;
                    if (has_content_length && cl != out.content_length) return ParseResult::Error;
                    has_content_length = true;
                    out.content_length = cl;
                }
                break;
            case 17:
                if (simd::eq_icase_lower_lit(name, "transfer-encoding")) {
                    if (has_transfer_encoding) return ParseResult::Error;
                    has_transfer_encoding = true;
                    if (is_chunked_encoding(value)) out.chunked = true;
                    else return ParseResult::Error;
                }
                break;
            default:
                break;
        }

        p = nl + 2;
    }

    if (CHTTP_UNLIKELY(has_transfer_encoding && has_content_length)) {
        return ParseResult::Error;
    }

    if (head_only || out.status_code == 204 || out.status_code == 304 ||
        (out.status_code >= 100 && out.status_code < 200)) {
        consumed = header_block_len;
        return ParseResult::Complete;
    }

    if (out.chunked) {
        out.body = buf.substr(header_block_len);
        consumed = header_block_len;
        return ParseResult::Complete;
    }

    if (out.content_length > 0) {
        if (len - header_block_len < out.content_length) {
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
            // Skip optional RFC 9112 trailing header fields until empty CRLF line.
            for (;;) {
                if (src.size() - pos < 2) return ParseResult::Incomplete;
                if (src[pos] == '\r' && src[pos + 1] == '\n') {
                    out_consumed = pos + 2;
                    return ParseResult::Complete;
                }
                const char* tcr = simd::find_byte(src.data() + pos, src.size() - pos, '\r');
                if (!tcr || static_cast<std::size_t>((tcr - src.data()) + 1) >= src.size() || tcr[1] != '\n') {
                    return ParseResult::Incomplete;
                }
                pos = static_cast<std::size_t>(tcr - src.data()) + 2;
            }
        }

        // Overflow-safe bounds checks.
        if (src.size() - pos < 2 || chunk_size > src.size() - pos - 2) return ParseResult::Incomplete;
        if (chunk_size > dst_cap - out_decoded) return ParseResult::Error;
        std::memcpy(dst + out_decoded, src.data() + pos, chunk_size);
        out_decoded += chunk_size;
        pos += chunk_size;
        if (src[pos] != '\r' || src[pos + 1] != '\n') return ParseResult::Error;
        pos += 2;
    }
    return ParseResult::Incomplete;
}

} // namespace chttp
