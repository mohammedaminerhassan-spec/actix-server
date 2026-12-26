#pragma once

#include "chttp/core/config.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#if defined(__AVX2__)
  #include <immintrin.h>
#elif defined(__SSE2__) || defined(_M_X64)
  #include <emmintrin.h>
#endif

namespace chttp::simd {

// ============================================================================
// Fast SIMD Byte Search (AVX2 -> SSE2 -> memchr fallback)
// ============================================================================
[[nodiscard]] CHTTP_FORCE_INLINE const char* find_byte(const char* ptr, std::size_t len, char target) noexcept {
    std::size_t i = 0;
#if defined(__AVX2__)
    if (CHTTP_LIKELY(len >= 32)) {
        const __m256i needle = _mm256_set1_epi8(target);
        while (i + 32 <= len) {
            const __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + i));
            const int mask = _mm256_movemask_epi8(_mm256_cmpeq_epi8(chunk, needle));
            if (mask != 0) {
                return ptr + i + static_cast<std::size_t>(std::countr_zero(static_cast<unsigned>(mask)));
            }
            i += 32;
        }
    }
#elif defined(__SSE2__) || defined(_M_X64)
    if (CHTTP_LIKELY(len >= 16)) {
        const __m128i needle = _mm_set1_epi8(target);
        while (i + 16 <= len) {
            const __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr + i));
            const int mask = _mm_movemask_epi8(_mm_cmpeq_epi8(chunk, needle));
            if (mask != 0) {
                return ptr + i + static_cast<std::size_t>(std::countr_zero(static_cast<unsigned>(mask)));
            }
            i += 16;
        }
    }
#else
    return static_cast<const char*>(std::memchr(ptr, target, len));
#endif
    // SWAR tail / small-input path: HTTP lines are usually <32 B, where a libc
    // memchr PLT call costs more than 1-3 word-at-a-time probes. The candidate
    // byte is verified before returning, so SWAR false positives cannot escape.
    const std::uint64_t broadcast = 0x0101010101010101ULL *
        static_cast<std::uint64_t>(static_cast<unsigned char>(target));
    while (i + 8 <= len) {
        std::uint64_t v = 0;
        std::memcpy(&v, ptr + i, 8);
        const std::uint64_t x = v ^ broadcast;
        const std::uint64_t hits = (x - 0x0101010101010101ULL) & ~x & 0x8080808080808080ULL;
        if (hits != 0) {
            const std::size_t idx = i + (static_cast<std::size_t>(std::countr_zero(hits)) >> 3);
            if (ptr[idx] == target) return ptr + idx;
            break; // false positive: rescan this word scalar-wise below
        }
        i += 8;
    }
    for (; i < len; ++i) {
        if (ptr[i] == target) return ptr + i;
    }
    return nullptr;
}

// ============================================================================
// Fast SIMD HTTP Header End Search ("\r\n\r\n")
// ============================================================================
[[nodiscard]] CHTTP_FORCE_INLINE const char* find_header_end(const char* ptr, std::size_t len) noexcept {
    if (len < 4) return nullptr;
    const char* p = ptr;
    const char* end = ptr + len - 3;
    while (p < end) {
        const char* cr = find_byte(p, static_cast<std::size_t>(end - p), '\r');
        if (!cr) return nullptr;
        if (cr[1] == '\n' && cr[2] == '\r' && cr[3] == '\n') {
            return cr;
        }
        p = cr + 1;
    }
    return nullptr;
}

// ============================================================================
// Fast Case-Insensitive ASCII Equality (for HTTP headers)
// ============================================================================
[[nodiscard]] CHTTP_FORCE_INLINE bool eq_icase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    const std::size_t n = a.size();
    for (std::size_t i = 0; i < n; ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca == cb) continue;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return false;
    }
    return true;
}

// Branch-minimal ASCII case-insensitive equality against a compile-time
// lowercase literal containing only [a-z-].
template <std::size_t N>
[[nodiscard]] CHTTP_FORCE_INLINE bool eq_icase_lower_lit(std::string_view a, const char (&lit)[N]) noexcept {
    if (a.size() != N - 1) return false;
    for (std::size_t i = 0; i < N - 1; ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(lit[i]);
        if (cb >= 'a' && cb <= 'z') {
            if ((ca | 0x20u) != cb) return false;
        } else if (ca != cb) {
            return false;
        }
    }
    return true;
}

// ============================================================================
// Fast ASCII Lowercase In-Place (AVX2 / SSE2 / scalar)
// ============================================================================
CHTTP_FORCE_INLINE void to_lower_inplace(char* data, std::size_t len) noexcept {
    std::size_t i = 0;
#if defined(__AVX2__)
    const __m256i a_minus_1 = _mm256_set1_epi8('A' - 1);
    const __m256i z_plus_1  = _mm256_set1_epi8('Z' + 1);
    const __m256i diff      = _mm256_set1_epi8(32);
    while (i + 32 <= len) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        __m256i gt_a = _mm256_cmpgt_epi8(v, a_minus_1);
        __m256i lt_z = _mm256_cmpgt_epi8(z_plus_1, v);
        __m256i is_upper = _mm256_and_si256(gt_a, lt_z);
        __m256i lowered = _mm256_add_epi8(v, _mm256_and_si256(is_upper, diff));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(data + i), lowered);
        i += 32;
    }
#elif defined(__SSE2__) || defined(_M_X64)
    const __m128i a_minus_1 = _mm_set1_epi8('A' - 1);
    const __m128i z_plus_1  = _mm_set1_epi8('Z' + 1);
    const __m128i diff      = _mm_set1_epi8(32);
    while (i + 16 <= len) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
        __m128i gt_a = _mm_cmpgt_epi8(v, a_minus_1);
        __m128i lt_z = _mm_cmpgt_epi8(z_plus_1, v);
        __m128i is_upper = _mm_and_si128(gt_a, lt_z);
        __m128i lowered = _mm_add_epi8(v, _mm_and_si128(is_upper, diff));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(data + i), lowered);
        i += 16;
    }
#endif
    for (; i < len; ++i) {
        auto c = static_cast<unsigned char>(data[i]);
        if (c >= 'A' && c <= 'Z') data[i] = static_cast<char>(c + 32);
    }
}

// ============================================================================
// SIMD WebSocket Payload XOR Masking / Unmasking (RFC 6455)
// Runs at 20-40+ GB/s on AVX2 CPUs!
// ============================================================================
CHTTP_FORCE_INLINE void ws_xor_mask(std::uint8_t* data, std::size_t len, const std::uint8_t mask[4]) noexcept {
    std::uint32_t m32 = 0;
    std::memcpy(&m32, mask, 4);
    std::size_t i = 0;

#if defined(__AVX2__)
    const __m256i mvec = _mm256_set1_epi32(static_cast<int>(m32));
    while (i + 32 <= len) {
        __m256i chunk = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        chunk = _mm256_xor_si256(chunk, mvec);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(data + i), chunk);
        i += 32;
    }
#elif defined(__SSE2__) || defined(_M_X64)
    const __m128i mvec = _mm_set1_epi32(static_cast<int>(m32));
    while (i + 16 <= len) {
        __m128i chunk = _mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i));
        chunk = _mm_xor_si128(chunk, mvec);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(data + i), chunk);
        i += 16;
    }
#endif
    while (i + 8 <= len) {
        std::uint64_t m64 = static_cast<std::uint64_t>(m32) | (static_cast<std::uint64_t>(m32) << 32);
        std::uint64_t v = 0;
        std::memcpy(&v, data + i, 8);
        v ^= m64;
        std::memcpy(data + i, &v, 8);
        i += 8;
    }
    for (; i < len; ++i) {
        data[i] ^= mask[i & 3];
    }
}

// ============================================================================
// Fast JSON Escaping Scanner (checks if string needs any escaping in SIMD)
// ============================================================================
[[nodiscard]] CHTTP_FORCE_INLINE std::size_t find_json_escape_needed(const char* ptr, std::size_t len) noexcept {
    std::size_t i = 0;
#if defined(__AVX2__)
    const __m256i quote = _mm256_set1_epi8('"');
    const __m256i slash = _mm256_set1_epi8('\\');
    const __m256i ctrl  = _mm256_set1_epi8(0x20);
    while (i + 32 <= len) {
        const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(ptr + i));
        const __m256i eq_q = _mm256_cmpeq_epi8(v, quote);
        const __m256i eq_s = _mm256_cmpeq_epi8(v, slash);
        // unsigned < 0x20  <=>  signed < 0x20 && signed >= 0
        const __m256i is_ctrl = _mm256_and_si256(_mm256_cmpgt_epi8(ctrl, v), _mm256_cmpgt_epi8(v, _mm256_set1_epi8(-1)));
        const __m256i hit = _mm256_or_si256(_mm256_or_si256(eq_q, eq_s), is_ctrl);
        const int mask = _mm256_movemask_epi8(hit);
        if (mask != 0) {
            return i + static_cast<std::size_t>(std::countr_zero(static_cast<unsigned>(mask)));
        }
        i += 32;
    }
#endif
    // SWAR tail / small-input path (JSON keys/values are usually <32 B):
    // quote, backslash, and control bytes (<0x20) in one word probe.
    // The candidate byte is verified, so SWAR borrow false-positives
    // (only possible above a true match) cannot escape.
    const std::uint64_t ones = 0x0101010101010101ULL;
    const std::uint64_t highs = 0x8080808080808080ULL;
    const std::uint64_t bq = ones * static_cast<std::uint64_t>(static_cast<unsigned char>('"'));
    const std::uint64_t bs = ones * static_cast<std::uint64_t>(static_cast<unsigned char>('\\'));
    const std::uint64_t bctrl = ones * 0x20ULL;
    while (i + 8 <= len) {
        std::uint64_t v = 0;
        std::memcpy(&v, ptr + i, 8);
        const std::uint64_t xq = v ^ bq;
        const std::uint64_t xs = v ^ bs;
        const std::uint64_t hits = ((xq - ones) & ~xq & highs) |
                                   ((xs - ones) & ~xs & highs) |
                                   ((v - bctrl) & ~v & highs);
        if (hits != 0) {
            const std::size_t idx = i + (static_cast<std::size_t>(std::countr_zero(hits)) >> 3);
            const auto c = static_cast<unsigned char>(ptr[idx]);
            if (c == '"' || c == '\\' || c < 0x20) return idx;
            break; // false positive: rescan this word scalar-wise below
        }
        i += 8;
    }
    for (; i < len; ++i) {
        const auto c = static_cast<unsigned char>(ptr[i]);
        if (c == '"' || c == '\\' || c < 0x20) return i;
    }
    return len;
}

} // namespace chttp::simd
