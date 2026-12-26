#pragma once

#include "chttp/core/config.hpp"
#include "chttp/core/simd.hpp"

#include "simdjson.h"

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace chttp::json {

// ============================================================================
// High-Performance JSON Parser (Powered by simdjson On-Demand API)
// ----------------------------------------------------------------------------
// Reuses one thread-local simdjson::ondemand::parser per thread so steady-state
// parsing performs ZERO heap allocations and runs at multiple GB/s!
// ============================================================================
class Parser {
public:
    Parser() noexcept = default;

    // Parse a padded_string or raw JSON view (simdjson requires SIMDJSON_PADDING).
    // Fast helper pads into caller's reusable padded buffer only if needed.
    [[nodiscard]] simdjson::simdjson_result<simdjson::ondemand::document>
    parse(const simdjson::padded_string& padded) noexcept {
        return parser_.iterate(padded);
    }

    // Zero-copy parse when caller's buffer already includes SIMDJSON_PADDING slack.
    [[nodiscard]] simdjson::simdjson_result<simdjson::ondemand::document>
    parse_padded(const char* data, std::size_t len, std::size_t capacity) noexcept {
        return parser_.iterate(data, len, capacity);
    }

    [[nodiscard]] simdjson::simdjson_result<simdjson::ondemand::document>
    parse(std::string_view raw) noexcept {
        // Reuse internal padded buffer to avoid malloc on every request;
        // reclaim oversized buffer after rare huge payloads.
        if (CHTTP_UNLIKELY(raw.empty())) {
            static constexpr char kEmpty[simdjson::SIMDJSON_PADDING]{};
            return parser_.iterate(kEmpty, 0, sizeof(kEmpty));
        }
        if (padded_buf_.size() < raw.size()) {
            padded_buf_ = simdjson::padded_string(raw.data(), raw.size());
        } else {
            if (CHTTP_UNLIKELY(padded_buf_.size() > 65536 && raw.size() <= 16384)) {
                padded_buf_ = simdjson::padded_string(raw.data(), raw.size());
            } else {
                std::memcpy(padded_buf_.data(), raw.data(), raw.size());
                std::memset(padded_buf_.data() + raw.size(), 0, simdjson::SIMDJSON_PADDING);
            }
        }
        return parser_.iterate(padded_buf_.data(), raw.size(), padded_buf_.size() + simdjson::SIMDJSON_PADDING);
    }

    // Thread-local reusable parser for zero-overhead hot-path handlers
    static Parser& thread_local_instance() noexcept {
        thread_local Parser instance;
        return instance;
    }

    // Owning return: simdjson's name() returns a temporary std::string, so a
    // const char* into it would dangle (clang -Wreturn-stack-address caught
    // this). Callers use .c_str() on the returned temporary.
    [[nodiscard]] static std::string active_implementation() {
        return simdjson::get_active_implementation()->name();
    }

private:
    simdjson::ondemand::parser parser_;
    simdjson::padded_string    padded_buf_;
};

// ============================================================================
// Ultra-Fast Zero-Allocation JSON Serializer (JsonWriter)
// ----------------------------------------------------------------------------
// Writes JSON directly into a flat buffer (stack, Arena, or send buffer) using:
//  - SIMD AVX2 escape detection (copies unescaped strings in one memcpy!)
//  - std::to_chars for integers & floats (zero locale, zero sprintf overhead)
// ============================================================================
class JsonWriter {
public:
    JsonWriter(char* dst, std::size_t cap) noexcept : dst_(dst), cap_(cap), pos_(0) {}

    CHTTP_FORCE_INLINE void reset() noexcept { pos_ = 0; comma_ = false; overflow_ = false; }
    [[nodiscard]] CHTTP_FORCE_INLINE bool overflow() const noexcept { return overflow_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t size() const noexcept { return pos_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::string_view view() const noexcept { return {dst_, pos_}; }

    CHTTP_FORCE_INLINE void begin_object() noexcept { maybe_comma(); put_char('{'); comma_ = false; }
    CHTTP_FORCE_INLINE void end_object() noexcept   { put_char('}'); comma_ = true; }
    CHTTP_FORCE_INLINE void begin_array() noexcept  { maybe_comma(); put_char('['); comma_ = false; }
    CHTTP_FORCE_INLINE void end_array() noexcept    { put_char(']'); comma_ = true; }

    CHTTP_FORCE_INLINE void key(std::string_view k) noexcept {
        maybe_comma();
        write_escaped_string(k);
        put_char(':');
        comma_ = false;
    }

    // Fast path for trusted literal keys containing no quote/backslash/control chars.
    CHTTP_FORCE_INLINE void key_raw(std::string_view k) noexcept {
        maybe_comma();
        put_char('"');
        if (!k.empty()) put_raw(k.data(), k.size());
        put_raw("\":", 2);
        comma_ = false;
    }

    CHTTP_FORCE_INLINE void val_string(std::string_view v) noexcept {
        maybe_comma();
        write_escaped_string(v);
        comma_ = true;
    }

    CHTTP_FORCE_INLINE void val_string_raw(std::string_view v) noexcept {
        maybe_comma();
        put_char('"');
        if (!v.empty()) put_raw(v.data(), v.size());
        put_char('"');
        comma_ = true;
    }

    CHTTP_FORCE_INLINE void write_raw_json(std::string_view json_fragment) noexcept {
        maybe_comma();
        if (!json_fragment.empty()) put_raw(json_fragment.data(), json_fragment.size());
        comma_ = true;
    }

    CHTTP_FORCE_INLINE void val_bool(bool v) noexcept {
        maybe_comma();
        if (v) put_raw("true", 4);
        else   put_raw("false", 5);
        comma_ = true;
    }

    CHTTP_FORCE_INLINE void val_null() noexcept {
        maybe_comma();
        put_raw("null", 4);
        comma_ = true;
    }

    CHTTP_FORCE_INLINE void val_int(std::int64_t v) noexcept {
        maybe_comma();
        if (CHTTP_LIKELY(v >= 0 && v < 100)) {
            if (CHTTP_UNLIKELY(pos_ + 2 > cap_)) { overflow_ = true; return; }
            if (v < 10) {
                dst_[pos_++] = static_cast<char>('0' + v);
            } else {
                const std::int64_t q = v / 10;
                dst_[pos_++] = static_cast<char>('0' + q);
                dst_[pos_++] = static_cast<char>('0' + (v - q * 10));
            }
            comma_ = true;
            return;
        }
        if (CHTTP_UNLIKELY(pos_ + 24 > cap_)) { overflow_ = true; return; }
        const auto [ptr, ec] = std::to_chars(dst_ + pos_, dst_ + cap_, v);
        if (ec == std::errc{}) pos_ = static_cast<std::size_t>(ptr - dst_);
        else overflow_ = true;
        comma_ = true;
    }

    CHTTP_FORCE_INLINE void val_uint(std::uint64_t v) noexcept {
        maybe_comma();
        if (CHTTP_LIKELY(v < 100)) {
            if (CHTTP_UNLIKELY(pos_ + 2 > cap_)) { overflow_ = true; return; }
            if (v < 10) {
                dst_[pos_++] = static_cast<char>('0' + v);
            } else {
                const std::uint64_t q = v / 10;
                dst_[pos_++] = static_cast<char>('0' + q);
                dst_[pos_++] = static_cast<char>('0' + (v - q * 10));
            }
            comma_ = true;
            return;
        }
        if (CHTTP_UNLIKELY(pos_ + 24 > cap_)) { overflow_ = true; return; }
        const auto [ptr, ec] = std::to_chars(dst_ + pos_, dst_ + cap_, v);
        if (ec == std::errc{}) pos_ = static_cast<std::size_t>(ptr - dst_);
        else overflow_ = true;
        comma_ = true;
    }

    CHTTP_FORCE_INLINE void val_double(double v) noexcept {
        if (CHTTP_UNLIKELY(!std::isfinite(v))) { val_null(); return; }
        maybe_comma();
        if (CHTTP_UNLIKELY(pos_ + 32 > cap_)) { overflow_ = true; return; }
        const auto [ptr, ec] = std::to_chars(dst_ + pos_, dst_ + cap_, v);
        if (ec == std::errc{}) pos_ = static_cast<std::size_t>(ptr - dst_);
        else overflow_ = true;
        comma_ = true;
    }

    // Convenience key-value pairs
    CHTTP_FORCE_INLINE void kv(std::string_view k, std::string_view v) noexcept { key(k); val_string(v); }
    CHTTP_FORCE_INLINE void kv(std::string_view k, const char* v) noexcept      { key(k); val_string(v ? std::string_view(v) : std::string_view{}); }
    CHTTP_FORCE_INLINE void kv(std::string_view k, bool v) noexcept             { key(k); val_bool(v); }
    CHTTP_FORCE_INLINE void kv(std::string_view k, std::int64_t v) noexcept     { key(k); val_int(v); }
    CHTTP_FORCE_INLINE void kv(std::string_view k, int v) noexcept              { key(k); val_int(v); }
    CHTTP_FORCE_INLINE void kv(std::string_view k, std::uint64_t v) noexcept    { key(k); val_uint(v); }
    CHTTP_FORCE_INLINE void kv(std::string_view k, double v) noexcept           { key(k); val_double(v); }

    // Unescaped-key convenience pairs for compile-time literal keys.
    CHTTP_FORCE_INLINE void kv_raw(std::string_view k, std::string_view v) noexcept { key_raw(k); val_string(v); }
    CHTTP_FORCE_INLINE void kv_raw(std::string_view k, const char* v) noexcept      { key_raw(k); val_string(v ? std::string_view(v) : std::string_view{}); }
    CHTTP_FORCE_INLINE void kv_raw(std::string_view k, bool v) noexcept             { key_raw(k); val_bool(v); }
    CHTTP_FORCE_INLINE void kv_raw(std::string_view k, std::int64_t v) noexcept     { key_raw(k); val_int(v); }
    CHTTP_FORCE_INLINE void kv_raw(std::string_view k, int v) noexcept              { key_raw(k); val_int(v); }
    CHTTP_FORCE_INLINE void kv_raw(std::string_view k, std::uint64_t v) noexcept    { key_raw(k); val_uint(v); }
    CHTTP_FORCE_INLINE void kv_raw(std::string_view k, double v) noexcept           { key_raw(k); val_double(v); }

private:
    CHTTP_FORCE_INLINE void put_char(char c) noexcept {
        if (CHTTP_UNLIKELY(pos_ + 1 > cap_)) { overflow_ = true; return; }
        dst_[pos_++] = c;
    }

    CHTTP_FORCE_INLINE void put_raw(const char* s, std::size_t n) noexcept {
        if (CHTTP_UNLIKELY(pos_ + n > cap_)) { overflow_ = true; return; }
        char* dst = dst_ + pos_;
        // Overlapping-word inline copy for short keys/values (zero byte loop for >=4 B).
        if (CHTTP_LIKELY(n <= 32)) {
            if (n <= 8) {
                if (n >= 4) {
                    std::uint32_t a = 0, b = 0;
                    std::memcpy(&a, s, 4);
                    std::memcpy(&b, s + n - 4, 4);
                    std::memcpy(dst, &a, 4);
                    std::memcpy(dst + n - 4, &b, 4);
                } else if (n > 0) {
                    dst[0] = s[0];
                    if (n >= 2) dst[1] = s[1];
                    if (n == 3) dst[2] = s[2];
                }
            } else if (n <= 16) {
                std::uint64_t a = 0, b = 0;
                std::memcpy(&a, s, 8);
                std::memcpy(&b, s + n - 8, 8);
                std::memcpy(dst, &a, 8);
                std::memcpy(dst + n - 8, &b, 8);
            } else {
                std::uint64_t a = 0, b = 0, c = 0, d = 0;
                std::memcpy(&a, s, 8);
                std::memcpy(&b, s + 8, 8);
                std::memcpy(&c, s + n - 16, 8);
                std::memcpy(&d, s + n - 8, 8);
                std::memcpy(dst, &a, 8);
                std::memcpy(dst + 8, &b, 8);
                std::memcpy(dst + n - 16, &c, 8);
                std::memcpy(dst + n - 8, &d, 8);
            }
        } else {
            std::memcpy(dst, s, n);
        }
        pos_ += n;
    }

    CHTTP_FORCE_INLINE void maybe_comma() noexcept {
        if (comma_) put_char(',');
    }

    CHTTP_FORCE_INLINE void write_escaped_string(std::string_view sv) noexcept {
        put_char('"');
        const char* data = sv.data();
        const std::size_t len = sv.size();
        const std::size_t first_esc = simd::find_json_escape_needed(data, len);
        if (CHTTP_LIKELY(first_esc == len)) {
            if (len > 0) put_raw(data, len);
            put_char('"');
            return;
        }
        // Slow path: copy safe prefix then escape remaining chars
        if (first_esc > 0) put_raw(data, first_esc);
        write_escaped_slow(data + first_esc, len - first_esc);
        put_char('"');
    }

    CHTTP_NOINLINE void write_escaped_slow(const char* data, std::size_t len) noexcept {
        for (std::size_t i = 0; i < len; ++i) {
            const unsigned char c = static_cast<unsigned char>(data[i]);
            switch (c) {
                case '"':  put_raw("\\\"", 2); break;
                case '\\': put_raw("\\\\", 2); break;
                case '\b': put_raw("\\b", 2);  break;
                case '\f': put_raw("\\f", 2);  break;
                case '\n': put_raw("\\n", 2);  break;
                case '\r': put_raw("\\r", 2);  break;
                case '\t': put_raw("\\t", 2);  break;
                default:
                    if (c < 0x20) {
                        static constexpr char kHex[] = "0123456789abcdef";
                        char esc[6] = {'\\', 'u', '0', '0', kHex[(c >> 4) & 0xF], kHex[c & 0xF]};
                        put_raw(esc, 6);
                    } else {
                        put_char(static_cast<char>(c));
                    }
                    break;
            }
        }
    }

    char*       dst_;
    std::size_t cap_;
    std::size_t pos_;
    bool        comma_    = false;
    bool        overflow_ = false;
};

} // namespace chttp::json
