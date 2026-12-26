#include "chttp/ws/websocket.hpp"

#include <cstring>

namespace chttp::ws {

// Zero-dependency RFC 3629 UTF-8 validator with AVX2/SWAR ASCII fast path.
// Keeps `simdjson` out of static HTTP/WS binaries that do not use json::Parser.
bool validate_utf8(std::string_view text) noexcept {
    const auto* p = reinterpret_cast<const std::uint8_t*>(text.data());
    const std::size_t n = text.size();
    std::size_t i = 0;

    while (i < n) {
#if defined(__AVX2__)
        while (i + 32 <= n) {
            const __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + i));
            if (_mm256_movemask_epi8(v) != 0) break;
            i += 32;
        }
#endif
        while (i + 8 <= n) {
            std::uint64_t w = 0;
            std::memcpy(&w, p + i, 8);
            if ((w & 0x8080808080808080ULL) != 0) break;
            i += 8;
        }
        while (i < n && p[i] < 0x80) ++i;
        if (i >= n) return true;

        const std::uint8_t b0 = p[i];
        if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 >= n || (p[i + 1] & 0xC0) != 0x80) return false;
            i += 2;
        } else if (b0 >= 0xE0 && b0 <= 0xEF) {
            if (i + 2 >= n) return false;
            const std::uint8_t b1 = p[i + 1];
            const std::uint8_t b2 = p[i + 2];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
            if (b0 == 0xE0 && b1 < 0xA0) return false; // overlong
            if (b0 == 0xED && b1 > 0x9F) return false; // UTF-16 surrogate
            i += 3;
        } else if (b0 >= 0xF0 && b0 <= 0xF4) {
            if (i + 3 >= n) return false;
            const std::uint8_t b1 = p[i + 1];
            const std::uint8_t b2 = p[i + 2];
            const std::uint8_t b3 = p[i + 3];
            if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
            if (b0 == 0xF0 && b1 < 0x90) return false; // overlong
            if (b0 == 0xF4 && b1 > 0x8F) return false; // > U+10FFFF
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

namespace {

CHTTP_FORCE_INLINE std::uint32_t rotl32(std::uint32_t v, unsigned bits) noexcept {
    return (v << bits) | (v >> (32u - bits));
}

// Minimal, fast RFC 3174 SHA-1 strictly for RFC 6455 Sec-WebSocket-Accept
void sha1(const std::uint8_t* data, std::size_t len, std::uint8_t digest[20]) noexcept {
    std::uint32_t h0 = 0x67452301u;
    std::uint32_t h1 = 0xEFCDAB89u;
    std::uint32_t h2 = 0x98BADCFEu;
    std::uint32_t h3 = 0x10325476u;
    std::uint32_t h4 = 0xC3D2E1F0u;

    const std::size_t padded_len = ((len + 9 + 63) / 64) * 64;
    std::uint8_t stack_buf[256];
    std::string heap_buf;
    std::uint8_t* buf = stack_buf;
    if (padded_len > sizeof(stack_buf)) {
        heap_buf.resize(padded_len, 0);
        buf = reinterpret_cast<std::uint8_t*>(heap_buf.data());
    } else {
        std::memset(stack_buf, 0, padded_len);
    }

    if (len > 0) std::memcpy(buf, data, len);
    buf[len] = 0x80;

    const std::uint64_t bit_len = static_cast<std::uint64_t>(len) * 8ULL;
    for (int i = 0; i < 8; ++i) {
        buf[padded_len - 1 - i] = static_cast<std::uint8_t>((bit_len >> (i * 8)) & 0xFF);
    }

    for (std::size_t offset = 0; offset < padded_len; offset += 64) {
        std::uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            const std::uint8_t* p = buf + offset + i * 4;
            w[i] = (static_cast<std::uint32_t>(p[0]) << 24) |
                   (static_cast<std::uint32_t>(p[1]) << 16) |
                   (static_cast<std::uint32_t>(p[2]) << 8)  |
                    static_cast<std::uint32_t>(p[3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }

        std::uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            std::uint32_t f = 0, k = 0;
            if (i < 20)      { f = (b & c) | ((~b) & d);           k = 0x5A827999u; }
            else if (i < 40) { f = b ^ c ^ d;                      k = 0x6ED9EBA1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d);    k = 0x8F1BBCDCu; }
            else             { f = b ^ c ^ d;                      k = 0xCA62C1D6u; }

            const std::uint32_t temp = rotl32(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rotl32(b, 30); b = a; a = temp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }

    auto put32 = [](std::uint8_t* p, std::uint32_t v) {
        p[0] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
        p[1] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
        p[2] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
        p[3] = static_cast<std::uint8_t>(v & 0xFF);
    };
    put32(digest,      h0);
    put32(digest + 4,  h1);
    put32(digest + 8,  h2);
    put32(digest + 12, h3);
    put32(digest + 16, h4);
}

std::string base64_encode(const std::uint8_t* src, std::size_t len) noexcept {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (std::size_t i = 0; i < len; i += 3) {
        const std::uint32_t a = src[i];
        const std::uint32_t b = (i + 1 < len) ? src[i + 1] : 0;
        const std::uint32_t c = (i + 2 < len) ? src[i + 2] : 0;
        const std::uint32_t n = (a << 16) | (b << 8) | c;
        out.push_back(kTable[(n >> 18) & 0x3F]);
        out.push_back(kTable[(n >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTable[(n >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kTable[n & 0x3F] : '=');
    }
    return out;
}

} // namespace

std::string compute_accept_key(std::string_view sec_websocket_key) noexcept {
    std::string combined;
    combined.reserve(sec_websocket_key.size() + kWsMagicGuid.size());
    combined.append(sec_websocket_key);
    combined.append(kWsMagicGuid);

    std::uint8_t digest[20]{};
    sha1(reinterpret_cast<const std::uint8_t*>(combined.data()), combined.size(), digest);
    return base64_encode(digest, sizeof(digest));
}

std::size_t build_handshake_response(std::string_view sec_websocket_key, char* dst, std::size_t cap) noexcept {
    const std::string accept = compute_accept_key(sec_websocket_key);
    static constexpr std::string_view kPrefix =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: ";
    static constexpr std::string_view kSuffix = "\r\n\r\n";

    const std::size_t total = kPrefix.size() + accept.size() + kSuffix.size();
    if (total > cap) return 0;

    std::memcpy(dst, kPrefix.data(), kPrefix.size());
    std::memcpy(dst + kPrefix.size(), accept.data(), accept.size());
    std::memcpy(dst + kPrefix.size() + accept.size(), kSuffix.data(), kSuffix.size());
    return total;
}

DecodeStatus decode_frame(std::uint8_t* buf, std::size_t len,
                          Frame& out, std::size_t& consumed,
                          bool unmask_inplace) noexcept {
    consumed = 0;
    if (len < 2) return DecodeStatus::Incomplete;

    const std::uint8_t b0 = buf[0];
    const std::uint8_t b1 = buf[1];

    // RFC 6455 §5.2: RSV1/RSV2/RSV3 must be 0 when no extension is negotiated.
    if (CHTTP_UNLIKELY((b0 & 0x70) != 0)) return DecodeStatus::Error;

    out.fin    = (b0 & 0x80) != 0;
    const std::uint8_t op = b0 & 0x0F;
    // Reject reserved opcodes (0x3-0x7, 0xB-0xF).
    const bool is_data    = (op == 0x0 || op == 0x1 || op == 0x2);
    const bool is_control = (op == 0x8 || op == 0x9 || op == 0xA);
    if (CHTTP_UNLIKELY(!is_data && !is_control)) return DecodeStatus::Error;
    out.opcode = static_cast<Opcode>(op);
    out.masked = (b1 & 0x80) != 0;

    std::uint64_t payload_len = b1 & 0x7F;
    std::size_t pos = 2;

    if (is_control && (!out.fin || payload_len > 125)) {
        return DecodeStatus::Error; // RFC 6455 §5.5
    }

    if (payload_len == 126) {
        if (len < pos + 2) return DecodeStatus::Incomplete;
        payload_len = (static_cast<std::uint64_t>(buf[pos]) << 8) |
                       static_cast<std::uint64_t>(buf[pos + 1]);
        if (CHTTP_UNLIKELY(payload_len < 126)) return DecodeStatus::Error; // non-minimal length
        pos += 2;
    } else if (payload_len == 127) {
        if (len < pos + 8) return DecodeStatus::Incomplete;
        if (buf[pos] & 0x80) return DecodeStatus::Error; // MSB must be 0 per RFC 6455
        payload_len = 0;
        for (int i = 0; i < 8; ++i) {
            payload_len = (payload_len << 8) | buf[pos + i];
        }
        if (CHTTP_UNLIKELY(payload_len <= 65535)) return DecodeStatus::Error; // non-minimal length
        pos += 8;
    }

    if (out.masked) {
        if (len < pos + 4) return DecodeStatus::Incomplete;
        std::memcpy(out.mask_key, buf + pos, 4);
        pos += 4;
    }

    if (len - pos < payload_len) return DecodeStatus::Incomplete;

    out.payload = buf + pos;
    out.payload_len = static_cast<std::size_t>(payload_len);

    if (out.masked && unmask_inplace && out.payload_len > 0) {
        simd::ws_xor_mask(out.payload, out.payload_len, out.mask_key);
    }

    // RFC 6455 §5.5.1 / §7.4: Close payload must be 0 or >= 2 bytes with valid code & UTF-8 reason.
    if (out.opcode == Opcode::Close && out.payload_len > 0) {
        if (out.payload_len == 1) return DecodeStatus::Error;
        const std::uint16_t code =
            (static_cast<std::uint16_t>(out.payload[0]) << 8) | out.payload[1];
        const bool valid_code = (code >= 1000 && code <= 1003) ||
                                (code >= 1007 && code <= 1011) ||
                                (code >= 3000 && code <= 4999);
        if (!valid_code) return DecodeStatus::Error;
        if (out.payload_len > 2 &&
            !validate_utf8({reinterpret_cast<const char*>(out.payload + 2), out.payload_len - 2})) {
            return DecodeStatus::Error;
        }
    }

    consumed = pos + out.payload_len;
    return DecodeStatus::Complete;
}

std::size_t encode_frame(std::uint8_t* dst, std::size_t cap,
                         Opcode opcode, const void* payload, std::size_t payload_len,
                         bool fin, bool mask, const std::uint8_t mask_key[4]) noexcept {
    std::size_t header_len = 2;
    if (payload_len <= 125) {
        header_len = 2;
    } else if (payload_len <= 65535) {
        header_len = 4;
    } else {
        header_len = 10;
    }
    if (mask) header_len += 4;

    if (header_len + payload_len > cap) return 0;

    dst[0] = static_cast<std::uint8_t>((fin ? 0x80 : 0x00) | (static_cast<std::uint8_t>(opcode) & 0x0F));
    std::size_t pos = 2;

    if (payload_len <= 125) {
        dst[1] = static_cast<std::uint8_t>((mask ? 0x80 : 0x00) | payload_len);
    } else if (payload_len <= 65535) {
        dst[1] = static_cast<std::uint8_t>((mask ? 0x80 : 0x00) | 126);
        dst[2] = static_cast<std::uint8_t>((payload_len >> 8) & 0xFF);
        dst[3] = static_cast<std::uint8_t>(payload_len & 0xFF);
        pos = 4;
    } else {
        dst[1] = static_cast<std::uint8_t>((mask ? 0x80 : 0x00) | 127);
        for (int i = 0; i < 8; ++i) {
            dst[2 + i] = static_cast<std::uint8_t>((static_cast<std::uint64_t>(payload_len) >> ((7 - i) * 8)) & 0xFF);
        }
        pos = 10;
    }

    if (mask) {
        std::uint8_t key[4] = {0x12, 0x34, 0x56, 0x78};
        if (mask_key) std::memcpy(key, mask_key, 4);
        std::memcpy(dst + pos, key, 4);
        pos += 4;
        if (payload_len > 0) {
            std::memcpy(dst + pos, payload, payload_len);
            simd::ws_xor_mask(dst + pos, payload_len, key);
        }
    } else if (payload_len > 0) {
        std::memcpy(dst + pos, payload, payload_len);
    }

    return pos + payload_len;
}

} // namespace chttp::ws
