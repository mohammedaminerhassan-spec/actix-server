#pragma once

#include "chttp/core/config.hpp"
#include "chttp/core/date_cache.hpp"
#include "chttp/http/http_types.hpp"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>

namespace chttp {

// ============================================================================
// Ultra-Fast Zero-Allocation HTTP/1.1 Response & Request Builder
// ----------------------------------------------------------------------------
// Writes directly into a caller-provided flat buffer (e.g. RingBuffer or
// stack buffer) with zero heap allocations and fast std::to_chars integers.
// ============================================================================
class Http1Builder {
public:
    Http1Builder(char* dst, std::size_t cap) noexcept : dst_(dst), cap_(cap), pos_(0) {}

    CHTTP_FORCE_INLINE void reset() noexcept { pos_ = 0; }
    [[nodiscard]] CHTTP_FORCE_INLINE bool overflow() const noexcept { return overflow_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t size() const noexcept { return pos_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::string_view view() const noexcept { return {dst_, pos_}; }

    // GCC >=14 -Wstringop-overflow false positive at the word-copy store
    // below: the entry check `pos_ + n > cap_` proves dst[0..n) in-bounds,
    // but the analyzer cannot track pos_ across the inlined build_response
    // overflow-flag flow (reports offsets into err_buf in http_server.cpp).
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif
    CHTTP_FORCE_INLINE void write_raw(const char* s, std::size_t n) noexcept {
        if (CHTTP_UNLIKELY(pos_ + n > cap_)) {
            overflow_ = true;
            return;
        }
        char* dst = dst_ + pos_;
        // Small copies (headers/body in the hot path) inline as word stores;
        // a libc memcpy PLT call would dominate for n <= 64.
        if (CHTTP_LIKELY(n <= 64)) {
            std::size_t i = 0;
            for (; i + 8 <= n; i += 8) {
                std::uint64_t v = 0;
                std::memcpy(&v, s + i, 8);
                std::memcpy(dst + i, &v, 8);
            }
            for (; i < n; ++i) dst[i] = s[i];
        } else {
            std::memcpy(dst, s, n);
        }
        pos_ += n;
    }
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

    CHTTP_FORCE_INLINE void write_raw(std::string_view sv) noexcept {
        write_raw(sv.data(), sv.size());
    }

    CHTTP_FORCE_INLINE void write_uint(std::size_t v) noexcept {
        if (CHTTP_LIKELY(v < 100)) {
            if (CHTTP_UNLIKELY(pos_ + 2 > cap_)) { overflow_ = true; return; }
            if (v < 10) {
                dst_[pos_++] = static_cast<char>('0' + v);
            } else {
                const std::size_t q = v / 10;
                dst_[pos_++] = static_cast<char>('0' + q);
                dst_[pos_++] = static_cast<char>('0' + (v - q * 10));
            }
            return;
        }
        if (CHTTP_UNLIKELY(pos_ + 24 > cap_)) {
            overflow_ = true;
            return;
        }
        const auto [ptr, ec] = std::to_chars(dst_ + pos_, dst_ + cap_, v);
        if (ec == std::errc{}) {
            pos_ = static_cast<std::size_t>(ptr - dst_);
        } else {
            overflow_ = true;
        }
    }

    CHTTP_FORCE_INLINE void write_header(std::string_view name, std::string_view value) noexcept {
        write_raw(name);
        write_raw(": ", 2);
        write_raw(value);
        write_raw("\r\n", 2);
    }

    // Build a complete HTTP/1.1 response in a single pass
    CHTTP_FORCE_INLINE std::string_view build_response(int status_code,
                                                       std::string_view content_type,
                                                       std::string_view body,
                                                       bool keep_alive = true,
                                                       const Header* extra = nullptr,
                                                       std::size_t extra_count = 0,
                                                       std::optional<std::size_t> content_length_override = std::nullopt,
                                                       bool send_date = true) noexcept {
        reset();
        overflow_ = false;

        // Fast-path for 200 OK (95%+ of traffic) — fused prefix write.
        // No (optional) Server header and no redundant keep-alive header on
        // HTTP/1.1 (persistent by default, RFC 9112 §9.3): 170 B -> 130 B
        // for a plaintext response, less kernel/wrk byte copying per request.
        if (CHTTP_LIKELY(status_code == 200)) {
            write_raw("HTTP/1.1 200 OK\r\n", 17);
        } else {
            write_raw("HTTP/1.1 ", 9);
            write_uint(static_cast<std::size_t>(status_code));
            write_raw(" ", 1);
            write_raw(status_reason(status_code));
            write_raw("\r\n", 2);
        }

        if (CHTTP_LIKELY(send_date)) write_raw(DateCache::header_line());
        if (!content_type.empty()) {
            write_raw("Content-Type: ", 14);
            write_raw(content_type);
            write_raw("\r\nContent-Length: ", 18);
        } else {
            write_raw("Content-Length: ", 16);
        }
        write_uint(content_length_override.value_or(body.size()));

        if (CHTTP_LIKELY(keep_alive && extra_count == 0)) {
            write_raw("\r\n\r\n", 4);
            if (!body.empty()) write_raw(body);
            return overflow_ ? std::string_view{} : view();
        }

        // Ending the Content-Length line; only "close" needs signalling.
        if (keep_alive) {
            write_raw("\r\n", 2);
        } else {
            write_raw("\r\nConnection: close\r\n", 21);
        }

        for (std::size_t i = 0; i < extra_count; ++i) {
            write_header(extra[i].name, extra[i].value);
        }

        write_raw("\r\n", 2);
        if (!body.empty()) write_raw(body);
        return overflow_ ? std::string_view{} : view();
    }

    // Build a complete HTTP/1.1 client request
    CHTTP_FORCE_INLINE std::string_view build_request(HttpMethod method,
                                                      std::string_view path,
                                                      std::string_view host,
                                                      std::string_view body = {},
                                                      std::string_view content_type = {},
                                                      bool keep_alive = true,
                                                      const Header* extra = nullptr,
                                                      std::size_t extra_count = 0) noexcept {
        reset();
        overflow_ = false;

        write_raw(method_to_string(method));
        write_raw(" ", 1);
        write_raw(path.empty() ? std::string_view("/") : path);
        write_raw(" HTTP/1.1\r\nHost: ", 17);
        write_raw(host);
        write_raw("\r\n", 2);

        if (!content_type.empty()) {
            write_header("Content-Type", content_type);
        }
        if (!body.empty()) {
            write_raw("Content-Length: ", 16);
            write_uint(body.size());
            write_raw("\r\n", 2);
        }

        write_raw(keep_alive ? "Connection: keep-alive\r\n" : "Connection: close\r\n",
                  keep_alive ? 24 : 19);

        for (std::size_t i = 0; i < extra_count; ++i) {
            write_header(extra[i].name, extra[i].value);
        }

        write_raw("\r\n", 2);
        if (!body.empty()) write_raw(body);
        return overflow_ ? std::string_view{} : view();
    }

private:
    char*       dst_;
    std::size_t cap_;
    std::size_t pos_;
    bool        overflow_ = false;
};

} // namespace chttp
