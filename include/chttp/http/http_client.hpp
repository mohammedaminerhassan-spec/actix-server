#pragma once

#include "chttp/core/config.hpp"
#include "chttp/core/socket.hpp"
#include "chttp/http/http1_builder.hpp"
#include "chttp/http/http1_parser.hpp"
#include "chttp/http/http_types.hpp"
#include "chttp/tls/tls_context.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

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
    std::string raw_headers; // status line + header block, through the blank line
    std::string location;    // Location header value (redirects), empty if none
};

// ============================================================================
// High-Performance Thread-Safe HTTP/1.1 + HTTPS (TLS 1.3) Client
// ----------------------------------------------------------------------------
// - Connection pool keyed by (host, port, tls): keep-alive connections are
//   reused across requests and across threads (one HttpClient can be shared).
// - Stale pooled connections (closed by the peer while idle) are retried
//   once transparently for idempotent methods when no response bytes arrived.
// - Optional redirect following (301/302/303/307/308, max 5) with method
//   rewriting per RFC 9110; custom request headers via request() extras.
// - Connect/send/recv timeouts from timeout_ms (0 = infinite).
// ============================================================================
class HttpClient {
public:
    explicit HttpClient(std::uint32_t timeout_ms = 5000, bool verify_tls = true,
                        bool follow_redirects = false) noexcept
        : timeout_ms_(timeout_ms), verify_tls_(verify_tls), follow_redirects_(follow_redirects) {}
    ~HttpClient() { disconnect(); }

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
                                         bool use_tls = false,
                                         const Header* extra = nullptr,
                                         std::size_t extra_count = 0) noexcept;

    [[nodiscard]] ClientResponse get(std::string_view url) noexcept;
    [[nodiscard]] ClientResponse post(std::string_view url, std::string_view body,
                                      std::string_view content_type = "application/json") noexcept;
    [[nodiscard]] ClientResponse put(std::string_view url, std::string_view body,
                                     std::string_view content_type = "application/json") noexcept;
    [[nodiscard]] ClientResponse head(std::string_view url) noexcept;
    [[nodiscard]] ClientResponse del(std::string_view url) noexcept;

    void set_follow_redirects(bool follow) noexcept { follow_redirects_.store(follow, std::memory_order_relaxed); }

    // Close all pooled connections.
    void disconnect() noexcept;

    [[nodiscard]] std::size_t pooled_connections() const noexcept {
        std::size_t total = 0;
        for (const auto& sh : shards_) {
            std::lock_guard<std::mutex> lk(sh.mu);
            total += sh.idle.size();
        }
        return total;
    }

private:
    struct Conn {
        TcpSocket                   sock;
        std::unique_ptr<TlsSession> tls;
        bool                        use_tls = false;
        std::string                 host;
        std::uint16_t               port = 0;
        std::string                 recv_buf;
    };

    struct Attempt {
        ClientResponse resp;
        bool           reusable      = false; // conn may return to the pool
        bool           got_any_bytes = false; // any response bytes arrived
    };

    struct alignas(kCacheLineSize) PoolShard {
        mutable std::mutex                 mu;
        std::vector<std::unique_ptr<Conn>> idle;
    };

    bool open_conn(Conn& c, std::string_view host, std::uint16_t port, bool use_tls) noexcept;
    void close_conn(Conn& c) noexcept;
    bool flush_tls_out(Conn& c) noexcept;
    bool send_bytes(Conn& c, const std::uint8_t* data, std::size_t len) noexcept;
    IoResult recv_bytes(Conn& c, std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept;
    Attempt try_request(Conn& c, HttpMethod method, std::string_view host, std::uint16_t port,
                        std::string_view path, std::string_view body, std::string_view content_type,
                        bool keep_alive, bool use_tls, const Header* extra, std::size_t extra_count) noexcept;
    std::unique_ptr<Conn> acquire_conn(std::string_view host, std::uint16_t port, bool use_tls,
                                       bool& was_pooled) noexcept;
    void release_conn(std::unique_ptr<Conn> c) noexcept;

    static constexpr std::size_t kPoolShards      = 16;
    static constexpr std::size_t kMaxIdlePerShard = 8;

    static std::size_t thread_shard_index() noexcept;

    std::uint32_t     timeout_ms_;
    bool              verify_tls_;
    std::atomic<bool> follow_redirects_;
    std::atomic<bool> tls_ready_{false};
    std::mutex        tls_mutex_;
    TlsContext        tls_ctx_;
    PoolShard         shards_[kPoolShards];
};

} // namespace chttp
