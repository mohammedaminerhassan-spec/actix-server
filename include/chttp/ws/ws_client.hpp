#pragma once

#include "chttp/core/config.hpp"
#include "chttp/core/socket.hpp"
#include "chttp/ws/websocket.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace chttp::ws {

// ============================================================================
// High-Performance RFC 6455 WebSocket Client
// ----------------------------------------------------------------------------
// Performs HTTP/1.1 Upgrade handshake, verifies Sec-WebSocket-Accept, sends
// SIMD-masked client frames, and decodes server frames with minimal copies.
// ============================================================================
class WsClient {
public:
    explicit WsClient(std::uint32_t timeout_ms = 5000) noexcept : timeout_ms_(timeout_ms) {}
    ~WsClient() noexcept { close(); }

    WsClient(const WsClient&) = delete;
    WsClient& operator=(const WsClient&) = delete;

    // Connect to ws://host:port/path
    bool connect(std::string_view host, std::uint16_t port, std::string_view path = "/") noexcept;

    [[nodiscard]] bool is_open() const noexcept { return open_; }

    bool send_text(std::string_view text) noexcept;
    bool send_binary(const void* data, std::size_t len) noexcept;
    bool send_ping(std::string_view payload = {}) noexcept;

    // Receive next application frame (automatically replies to Ping with Pong)
    bool recv_message(Opcode& out_opcode, std::string& out_payload) noexcept;

    void close() noexcept;

private:
    bool send_raw_frame(Opcode op, const void* data, std::size_t len) noexcept;
    bool send_all(const std::uint8_t* data, std::size_t len) noexcept;

    std::uint32_t             timeout_ms_;
    TcpSocket                 sock_;
    bool                      open_ = false;
    std::vector<std::uint8_t> recv_buf_;
    std::size_t               recv_off_ = 0;
    std::vector<std::uint8_t> send_buf_;
    std::uint32_t             mask_seq_ = 0x13579BDFu;
};

} // namespace chttp::ws
