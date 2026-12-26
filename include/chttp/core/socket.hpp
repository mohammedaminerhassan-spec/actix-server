#pragma once

#include "chttp/core/config.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

#if defined(CHTTP_PLATFORM_WINDOWS)
  using chttp_socket_t = std::uintptr_t;
  inline constexpr chttp_socket_t kInvalidSocket = ~static_cast<std::uintptr_t>(0);
#else
  using chttp_socket_t = int;
  inline constexpr chttp_socket_t kInvalidSocket = -1;
#endif

namespace chttp {

enum class IoResult : std::uint8_t {
    Ok = 0,
    WouldBlock,
    Eof,
    Error
};

// Initialize/cleanup OS networking (WSAStartup on Windows, SIGPIPE ignore on POSIX)
bool net_init() noexcept;
void net_shutdown() noexcept;

// High-performance monotonic clock in milliseconds / nanoseconds
[[nodiscard]] std::uint64_t steady_now_ms() noexcept;
[[nodiscard]] std::uint64_t steady_now_ns() noexcept;

// Low-level tuned TCP socket helpers
class TcpSocket {
public:
    TcpSocket() noexcept = default;
    explicit TcpSocket(chttp_socket_t fd) noexcept : fd_(fd) {}
    ~TcpSocket() noexcept { close(); }

    TcpSocket(const TcpSocket&) = delete;
    TcpSocket& operator=(const TcpSocket&) = delete;

    TcpSocket(TcpSocket&& other) noexcept : fd_(other.fd_) { other.fd_ = kInvalidSocket; }
    TcpSocket& operator=(TcpSocket&& other) noexcept {
        if (this != &other) {
            close();
            fd_ = other.fd_;
            other.fd_ = kInvalidSocket;
        }
        return *this;
    }

    [[nodiscard]] bool valid() const noexcept { return fd_ != kInvalidSocket; }
    [[nodiscard]] chttp_socket_t native_handle() const noexcept { return fd_; }
    [[nodiscard]] chttp_socket_t release() noexcept {
        chttp_socket_t old = fd_;
        fd_ = kInvalidSocket;
        return old;
    }

    void close() noexcept;

    // Tuning flags for ultra-low latency & max RPS
    bool set_nonblocking(bool enable = true) noexcept;
    bool set_nodelay(bool enable = true) noexcept;
    bool set_reuse_addr(bool enable = true) noexcept;
    bool set_reuse_port(bool enable = true) noexcept;
    bool set_recv_buf(int bytes) noexcept;
    bool set_send_buf(int bytes) noexcept;
    // SO_RCVTIMEO/SO_SNDTIMEO (0 = infinite). Blocking sockets only.
    bool set_recv_timeout_ms(std::uint32_t ms) noexcept;
    bool set_send_timeout_ms(std::uint32_t ms) noexcept;
    // SO_BUSY_POLL budget in microseconds (Linux; no-op elsewhere / on EPERM).
    bool set_busy_poll(int usec) noexcept;

    // Server bind + listen
    static TcpSocket listen_tcp(std::string_view host, std::uint16_t port, int backlog = 4096,
                                  bool reuse_port = true) noexcept;

    // Non-blocking accept
    [[nodiscard]] TcpSocket accept_one() noexcept;

    // Client connect (blocking with timeout_ms or non-blocking if timeout_ms == 0)
    static TcpSocket connect_tcp(std::string_view host, std::uint16_t port,
                                   std::uint32_t timeout_ms = 5000, bool nonblocking = true) noexcept;

    // Zero-copy raw read/write
    IoResult recv_some(std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept;
    IoResult send_some(const std::uint8_t* src, std::size_t len, std::size_t& out_sent) noexcept;

private:
    chttp_socket_t fd_ = kInvalidSocket;
};

} // namespace chttp
