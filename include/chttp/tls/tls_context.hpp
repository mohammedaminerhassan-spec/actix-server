#pragma once

#include "chttp/core/config.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace chttp {

enum class TlsRole : std::uint8_t {
    Server = 0,
    Client = 1
};

enum class TlsStatus : std::uint8_t {
    Ok = 0,
    WantRead,
    WantWrite,
    Closed,
    Error
};

// ============================================================================
// TLS Context & Connection (OpenSSL 3/4 + TLS 1.3 + ALPN h2/http/1.1)
// ----------------------------------------------------------------------------
// Uses non-blocking Memory BIOs so encrypted/plaintext bytes stay under
// framework control (ready for zero-copy ring buffers & Linux kTLS offload).
// ============================================================================
class TlsContext {
public:
    TlsContext() noexcept = default;
    ~TlsContext() noexcept;

    TlsContext(const TlsContext&) = delete;
    TlsContext& operator=(const TlsContext&) = delete;

    // Initialize server TLS context with PEM cert/key and optional ALPN ("h2", "http/1.1")
    bool init_server(std::string_view cert_pem_path, std::string_view key_pem_path,
                     bool enable_alpn_h2 = true) noexcept;

    // Initialize client TLS context (optionally verify peer against system CAs)
    bool init_client(bool verify_peer = true, bool enable_alpn_h2 = true) noexcept;

    // Check if OpenSSL was compiled in
    [[nodiscard]] static bool is_supported() noexcept;

    [[nodiscard]] bool valid() const noexcept { return ctx_ != nullptr; }
    [[nodiscard]] void* native_handle() const noexcept { return ctx_; }
    [[nodiscard]] TlsRole role() const noexcept { return role_; }

private:
    void*   ctx_  = nullptr; // SSL_CTX*
    TlsRole role_ = TlsRole::Server;
};

class TlsSession {
public:
    TlsSession() noexcept = default;
    explicit TlsSession(const TlsContext& ctx, std::string_view sni_host = {}) noexcept;
    ~TlsSession() noexcept;

    TlsSession(const TlsSession&) = delete;
    TlsSession& operator=(const TlsSession&) = delete;

    TlsSession(TlsSession&& other) noexcept;
    TlsSession& operator=(TlsSession&& other) noexcept;

    [[nodiscard]] bool valid() const noexcept { return ssl_ != nullptr; }
    [[nodiscard]] bool handshake_done() const noexcept { return handshake_done_; }
    [[nodiscard]] std::string_view negotiated_alpn() const noexcept;

    // Feed raw encrypted bytes received from TCP socket into TLS engine
    std::size_t feed_encrypted(const std::uint8_t* data, std::size_t len) noexcept;

    // Drain raw encrypted bytes produced by TLS engine to send over TCP socket
    std::size_t drain_encrypted(std::uint8_t* dst, std::size_t cap) noexcept;

    // Advance handshake (non-blocking)
    TlsStatus do_handshake() noexcept;

    // Read decrypted application data
    TlsStatus read(std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept;

    // Write plaintext application data (produces encrypted bytes in out BIO)
    TlsStatus write(const std::uint8_t* src, std::size_t len, std::size_t& out_written) noexcept;

    void shutdown() noexcept;

private:
    void* ssl_            = nullptr; // SSL*
    // Unused in TLS-disabled builds (stub impl) — silence clang's
    // -Wunused-private-field there; used normally when TLS is on.
    [[maybe_unused]] void* rbio_           = nullptr; // BIO* (network -> SSL)
    [[maybe_unused]] void* wbio_           = nullptr; // BIO* (SSL -> network)
    bool  handshake_done_ = false;
    [[maybe_unused]] char  alpn_buf_[16]{};
    [[maybe_unused]] std::size_t alpn_len_ = 0;
};

} // namespace chttp
