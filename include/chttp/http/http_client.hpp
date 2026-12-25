#pragma once

#include "chttp/core/config.hpp"
#include "chttp/core/socket.hpp"
#include "chttp/http/http1_builder.hpp"
#include "chttp/http/http1_parser.hpp"
#include "chttp/http/http_types.hpp"
#include "chttp/tls/tls_context.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace chttp {

struct ParsedUrl {
    bool          valid = false;
    bool          tls   = false;
    std::string   host;
    std::uint16_t port  = 80;
    std::string   path  = "/";
};

struct ClientResponse {
    bool        ok          = false;
    int         status_code = 0;
    std::string body;
    std::string content_type;
    std::string raw_headers;
};

// ============================================================================
// High-Performance Keep-Alive HTTP/1.1 + HTTPS (TLS 1.3) Client
// ----------------------------------------------------------------------------
// Reuses a persistent TCP/TLS connection to the same host:port for minimal
// latency and zero reconnect overhead across consecutive requests.
// ============================================================================
class HttpClient {
public:
    explicit HttpClient(std::uint32_t timeout_ms = 5000, bool verify_tls = true) noexcept
        : timeout_ms_(timeout_ms), verify_tls_(verify_tls) {}
    ~HttpClient() noexcept { disconnect(); }

    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;

    [[nodiscard]] static ParsedUrl parse_url(std::string_view url) noexcept;

    [[nodiscard]] ClientResponse request(HttpMethod method,
                                         std::string_view host,
                                         std::uint16_t port,
                                         std::string_view path,
                                         std::string_view body = {},
                                         std::string_view content_type = {},
                                         bool keep_alive = true,
                                         bool use_tls = false) noexcept;

    [[nodiscard]] ClientResponse get(std::string_view url) noexcept;
    [[nodiscard]] ClientResponse post(std::string_view url, std::string_view body,
                                      std::string_view content_type = "application/json") noexcept;

    void disconnect() noexcept;

private:
    bool ensure_connected(std::string_view host, std::uint16_t port, bool use_tls) noexcept;
    bool flush_tls_out() noexcept;
    bool send_bytes(const std::uint8_t* data, std::size_t len) noexcept;
    IoResult recv_bytes(std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept;

    std::uint32_t               timeout_ms_;
    bool                        verify_tls_;
    TcpSocket                   sock_;
    TlsContext                  tls_ctx_;
    std::unique_ptr<TlsSession> tls_session_;
    bool                        using_tls_      = false;
    std::string                 connected_host_;
    std::uint16_t               connected_port_ = 0;
    std::string                 recv_buf_;
};

} // namespace chttp
