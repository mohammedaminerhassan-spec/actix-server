#pragma once

#include "chttp/core/config.hpp"
#include "chttp/core/simd.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace chttp::ws {

inline constexpr std::string_view kWsMagicGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

enum class Opcode : std::uint8_t {
    Continuation = 0x0,
    Text         = 0x1,
    Binary       = 0x2,
    Close        = 0x8,
    Ping         = 0x9,
    Pong         = 0xA
};

enum class DecodeStatus : std::int8_t {
    Complete   = 0,
    Incomplete = 1,
    Error      = -1
};

struct Frame {
    bool          fin         = true;
    bool          masked      = false;
    Opcode        opcode      = Opcode::Text;
    std::uint8_t  mask_key[4]{};
    std::uint8_t* payload     = nullptr;
    std::size_t   payload_len = 0;

    [[nodiscard]] std::string_view as_text() const noexcept {
        return {reinterpret_cast<const char*>(payload), payload_len};
    }
};

// ============================================================================
// RFC 6455 Handshake Key Computation (Built-in SHA-1 + Base64, Zero Deps!)
// ============================================================================
[[nodiscard]] std::string compute_accept_key(std::string_view sec_websocket_key) noexcept;

// Build HTTP 101 Switching Protocols response for server upgrade
std::size_t build_handshake_response(std::string_view sec_websocket_key, char* dst, std::size_t cap) noexcept;

// SIMD UTF-8 validation (uses simdjson::validate_utf8 at 10+ GB/s!)
[[nodiscard]] bool validate_utf8(std::string_view text) noexcept;

// ============================================================================
// Zero-Copy Frame Codec with AVX2/SSE2 Payload Masking
// ============================================================================
[[nodiscard]] DecodeStatus decode_frame(std::uint8_t* buf, std::size_t len,
                                        Frame& out, std::size_t& consumed,
                                        bool unmask_inplace = true) noexcept;

[[nodiscard]] std::size_t encode_frame(std::uint8_t* dst, std::size_t cap,
                                       Opcode opcode, const void* payload, std::size_t payload_len,
                                       bool fin = true, bool mask = false,
                                       const std::uint8_t mask_key[4] = nullptr) noexcept;

[[nodiscard]] inline std::size_t encode_text(std::uint8_t* dst, std::size_t cap, std::string_view text,
                                             bool mask = false, const std::uint8_t mask_key[4] = nullptr) noexcept {
    return encode_frame(dst, cap, Opcode::Text, text.data(), text.size(), true, mask, mask_key);
}

[[nodiscard]] inline std::size_t encode_binary(std::uint8_t* dst, std::size_t cap,
                                               const void* data, std::size_t len,
                                               bool mask = false, const std::uint8_t mask_key[4] = nullptr) noexcept {
    return encode_frame(dst, cap, Opcode::Binary, data, len, true, mask, mask_key);
}

// ============================================================================
// Pub/Sub BroadcastHub (uWebSockets-style Encode-Once, Fan-Out-Zero-Copy!)
// ----------------------------------------------------------------------------
// Serializes the WebSocket frame ONCE into a reusable scratch buffer and
// delivers the exact raw bytes to every subscriber on the topic.
// ============================================================================
class BroadcastHub {
public:
    using SendFn = void (*)(void* conn, const std::uint8_t* frame_bytes, std::size_t frame_len) noexcept;

    struct Subscriber {
        void*  conn = nullptr;
        SendFn send = nullptr;
    };

    void subscribe(std::string_view topic, void* conn, SendFn send_fn) {
        if (!conn || !send_fn) return;
        auto& list = topics_[std::string(topic)];
        for (const auto& s : list) {
            if (s.conn == conn) return;
        }
        list.push_back(Subscriber{conn, send_fn});
    }

    void unsubscribe(std::string_view topic, void* conn) noexcept {
        auto it = topics_.find(std::string(topic));
        if (it == topics_.end()) return;
        auto& list = it->second;
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (list[i].conn == conn) {
                list[i] = list.back();
                list.pop_back();
                return;
            }
        }
    }

    void unsubscribe_all(void* conn) noexcept {
        for (auto& [topic, list] : topics_) {
            (void)topic;
            for (std::size_t i = 0; i < list.size(); ) {
                if (list[i].conn == conn) {
                    list[i] = list.back();
                    list.pop_back();
                } else {
                    ++i;
                }
            }
        }
    }

    // Encode ONCE, fan-out to all subscribers! Returns number of subscribers notified.
    std::size_t publish(std::string_view topic, Opcode opcode, std::string_view payload) noexcept {
        auto it = topics_.find(std::string(topic));
        if (it == topics_.end() || it->second.empty()) return 0;

        const std::size_t need = payload.size() + 14;
        if (scratch_.size() < need) scratch_.resize(need);
        const std::size_t flen = encode_frame(scratch_.data(), scratch_.size(),
                                              opcode, payload.data(), payload.size(), true, false);
        if (flen == 0) return 0;

        const auto& list = it->second;
        for (const auto& s : list) {
            s.send(s.conn, scratch_.data(), flen);
        }
        return list.size();
    }

    [[nodiscard]] std::size_t subscriber_count(std::string_view topic) const noexcept {
        auto it = topics_.find(std::string(topic));
        return it == topics_.end() ? 0 : it->second.size();
    }

private:
    std::unordered_map<std::string, std::vector<Subscriber>> topics_;
    std::vector<std::uint8_t> scratch_;
};

} // namespace chttp::ws
