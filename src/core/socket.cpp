#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif
#include "chttp/core/socket.hpp"

#include <chrono>
#include <cstring>
#include <string>

#if defined(CHTTP_PLATFORM_WINDOWS)
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
  static constexpr int kSockErrWouldBlock = WSAEWOULDBLOCK;
  static constexpr int kSockErrInProgress = WSAEINPROGRESS;
  static inline int last_sock_err() noexcept { return WSAGetLastError(); }
#else
  #include <arpa/inet.h>
  #include <cerrno>
  #include <csignal>
  #include <fcntl.h>
  #include <netdb.h>
  #include <netinet/in.h>
  #include <netinet/tcp.h>
  #include <poll.h>
  #include <sys/socket.h>
  #include <sys/time.h>
  #include <sys/types.h>
  #include <unistd.h>
  static constexpr int kSockErrWouldBlock = EAGAIN;
  static constexpr int kSockErrInProgress = EINPROGRESS;
  static inline int last_sock_err() noexcept { return errno; }
#endif

namespace chttp {

bool net_init() noexcept {
#if defined(CHTTP_PLATFORM_WINDOWS)
    WSADATA wsa{};
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
#else
    std::signal(SIGPIPE, SIG_IGN);
    return true;
#endif
}

void net_shutdown() noexcept {
#if defined(CHTTP_PLATFORM_WINDOWS)
    WSACleanup();
#endif
}

std::uint64_t steady_now_ms() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

std::uint64_t steady_now_ns() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

void TcpSocket::close() noexcept {
    if (fd_ == kInvalidSocket) return;
#if defined(CHTTP_PLATFORM_WINDOWS)
    ::closesocket(static_cast<SOCKET>(fd_));
#else
    ::close(fd_);
#endif
    fd_ = kInvalidSocket;
}

bool TcpSocket::set_nonblocking(bool enable) noexcept {
    if (!valid()) return false;
#if defined(CHTTP_PLATFORM_WINDOWS)
    u_long mode = enable ? 1UL : 0UL;
    return ::ioctlsocket(static_cast<SOCKET>(fd_), FIONBIO, &mode) == 0;
#else
    int flags = ::fcntl(fd_, F_GETFL, 0);
    if (flags < 0) return false;
    flags = enable ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
    return ::fcntl(fd_, F_SETFL, flags) == 0;
#endif
}

bool TcpSocket::set_nodelay(bool enable) noexcept {
    if (!valid()) return false;
    int v = enable ? 1 : 0;
#if defined(CHTTP_PLATFORM_WINDOWS)
    return ::setsockopt(static_cast<SOCKET>(fd_), IPPROTO_TCP, TCP_NODELAY,
                        reinterpret_cast<const char*>(&v), sizeof(v)) == 0;
#else
    return ::setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &v, sizeof(v)) == 0;
#endif
}

bool TcpSocket::set_reuse_addr(bool enable) noexcept {
    if (!valid()) return false;
    int v = enable ? 1 : 0;
#if defined(CHTTP_PLATFORM_WINDOWS)
    return ::setsockopt(static_cast<SOCKET>(fd_), SOL_SOCKET, SO_REUSEADDR,
                        reinterpret_cast<const char*>(&v), sizeof(v)) == 0;
#else
    return ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &v, sizeof(v)) == 0;
#endif
}

bool TcpSocket::set_reuse_port(bool enable) noexcept {
#if defined(SO_REUSEPORT) && !defined(CHTTP_PLATFORM_WINDOWS)
    if (!valid()) return false;
    int v = enable ? 1 : 0;
    return ::setsockopt(fd_, SOL_SOCKET, SO_REUSEPORT, &v, sizeof(v)) == 0;
#else
    (void)enable;
    return true;
#endif
}

bool TcpSocket::set_recv_buf(int bytes) noexcept {
    if (!valid()) return false;
#if defined(CHTTP_PLATFORM_WINDOWS)
    return ::setsockopt(static_cast<SOCKET>(fd_), SOL_SOCKET, SO_RCVBUF,
                        reinterpret_cast<const char*>(&bytes), sizeof(bytes)) == 0;
#else
    return ::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes)) == 0;
#endif
}

bool TcpSocket::set_recv_timeout_ms(std::uint32_t ms) noexcept {
    if (!valid()) return false;
#if defined(CHTTP_PLATFORM_WINDOWS)
    return ::setsockopt(static_cast<SOCKET>(fd_), SOL_SOCKET, SO_RCVTIMEO,
                        reinterpret_cast<const char*>(&ms), sizeof(ms)) == 0;
#else
    struct timeval tv{};
    tv.tv_sec = static_cast<time_t>(ms / 1000);
    tv.tv_usec = static_cast<suseconds_t>(ms % 1000) * 1000;
    return ::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0;
#endif
}

bool TcpSocket::set_send_timeout_ms(std::uint32_t ms) noexcept {
    if (!valid()) return false;
#if defined(CHTTP_PLATFORM_WINDOWS)
    return ::setsockopt(static_cast<SOCKET>(fd_), SOL_SOCKET, SO_SNDTIMEO,
                        reinterpret_cast<const char*>(&ms), sizeof(ms)) == 0;
#else
    struct timeval tv{};
    tv.tv_sec = static_cast<time_t>(ms / 1000);
    tv.tv_usec = static_cast<suseconds_t>(ms % 1000) * 1000;
    return ::setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0;
#endif
}

bool TcpSocket::set_busy_poll(int usec) noexcept {
    if (!valid()) return false;
#if defined(CHTTP_PLATFORM_WINDOWS)
    (void)usec;
    return false;
#else
    int v = usec;
    return ::setsockopt(fd_, SOL_SOCKET, SO_BUSY_POLL, &v, sizeof(v)) == 0;
#endif
}

bool TcpSocket::set_send_buf(int bytes) noexcept {
    if (!valid()) return false;
#if defined(CHTTP_PLATFORM_WINDOWS)
    return ::setsockopt(static_cast<SOCKET>(fd_), SOL_SOCKET, SO_SNDBUF,
                        reinterpret_cast<const char*>(&bytes), sizeof(bytes)) == 0;
#else
    return ::setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes)) == 0;
#endif
}

namespace {

// Numeric IPv4 fast path: the overwhelmingly common "127.0.0.1"/"0.0.0.0"
// cases never touch getaddrinfo/NSS. Besides startup latency this keeps
// statically linked binaries free of glibc's getaddrinfo link warning when
// the client path (the only other getaddrinfo user) is garbage-collected.
bool resolve_ipv4(std::string_view host, std::uint16_t port, bool passive_any,
                  sockaddr_storage& out, socklen_t& out_len) noexcept {
    sockaddr_in ain{};
    ain.sin_family = AF_INET;
    ain.sin_port = htons(port);
    if (CHTTP_UNLIKELY(host.empty() || host == "0.0.0.0")) {
        if (!passive_any) return false;
        ain.sin_addr.s_addr = INADDR_ANY;
    } else {
        const std::string hs(host);
        if (::inet_pton(AF_INET, hs.c_str(), &ain.sin_addr) != 1) return false;
    }
    std::memcpy(&out, &ain, sizeof(ain));
    out_len = static_cast<socklen_t>(sizeof(ain));
    return true;
}

// DNS fallback via getaddrinfo (dynamic builds keep full hostname support).
bool resolve_via_getaddrinfo(std::string_view host, std::uint16_t port, bool passive,
                             sockaddr_storage& out, socklen_t& out_len) noexcept {
    const std::string host_str(host);
    const std::string port_str = std::to_string(port);
    addrinfo hints{};
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (passive) hints.ai_flags = AI_PASSIVE;
    addrinfo* res = nullptr;
    const char* node = (passive && (host_str.empty() || host_str == "0.0.0.0")) ? nullptr : host_str.c_str();
    if (::getaddrinfo(node, port_str.c_str(), &hints, &res) != 0 || !res) return false;
    if (res->ai_addrlen > sizeof(out)) {
        ::freeaddrinfo(res);
        return false;
    }
    std::memcpy(&out, res->ai_addr, res->ai_addrlen);
    out_len = static_cast<socklen_t>(res->ai_addrlen);
    ::freeaddrinfo(res);
    return true;
}

} // namespace

TcpSocket TcpSocket::listen_tcp(std::string_view host, std::uint16_t port, int backlog, bool reuse_port) noexcept {
    sockaddr_storage addr{};
    socklen_t addrlen = 0;
    if (!resolve_ipv4(host, port, true, addr, addrlen) &&
        !resolve_via_getaddrinfo(host, port, true, addr, addrlen)) {
        return {};
    }
    const int family = addr.ss_family != 0 ? addr.ss_family : AF_INET;

#if defined(CHTTP_PLATFORM_WINDOWS)
    SOCKET s = ::socket(family, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return {};
    TcpSocket sock(static_cast<chttp_socket_t>(s));
#else
    int s = ::socket(family, SOCK_STREAM, 0);
    if (s < 0) return {};
    TcpSocket sock(s);
#endif

    sock.set_reuse_addr(true);
    if (reuse_port) sock.set_reuse_port(true);
    sock.set_nodelay(true);
    sock.set_nonblocking(true);

#if defined(CHTTP_PLATFORM_WINDOWS)
    const int br = ::bind(static_cast<SOCKET>(sock.native_handle()),
                          reinterpret_cast<sockaddr*>(&addr), static_cast<int>(addrlen));
#else
    const int br = ::bind(sock.native_handle(), reinterpret_cast<sockaddr*>(&addr), addrlen);
#endif

    if (br != 0) return {};

#if defined(CHTTP_PLATFORM_WINDOWS)
    if (::listen(static_cast<SOCKET>(sock.native_handle()), backlog) != 0) return {};
#else
    if (::listen(sock.native_handle(), backlog) != 0) return {};
#endif
    return sock;
}

TcpSocket TcpSocket::accept_one() noexcept {
    if (!valid()) return {};
    sockaddr_storage ss{};
    socklen_t len = sizeof(ss);
#if defined(CHTTP_PLATFORM_WINDOWS)
    SOCKET c = ::accept(static_cast<SOCKET>(fd_), reinterpret_cast<sockaddr*>(&ss), &len);
    if (c == INVALID_SOCKET) return {};
    TcpSocket client(static_cast<chttp_socket_t>(c));
    client.set_nonblocking(true);
#elif defined(CHTTP_PLATFORM_LINUX)
    int c = ::accept4(fd_, reinterpret_cast<sockaddr*>(&ss), &len, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (c < 0) return {};
    TcpSocket client(c);
#else
    int c = ::accept(fd_, reinterpret_cast<sockaddr*>(&ss), &len);
    if (c < 0) return {};
    TcpSocket client(c);
    client.set_nonblocking(true);
#endif
#if !defined(CHTTP_PLATFORM_LINUX)
    // On Linux, TCP_NODELAY is inherited from the listening socket (set in listen_tcp).
    client.set_nodelay(true);
#endif
    return client;
}

TcpSocket TcpSocket::connect_tcp(std::string_view host, std::uint16_t port,
                                 std::uint32_t timeout_ms, bool nonblocking) noexcept {
    sockaddr_storage addr{};
    socklen_t addrlen = 0;
    if (!resolve_ipv4(host, port, false, addr, addrlen) &&
        !resolve_via_getaddrinfo(host, port, false, addr, addrlen)) {
        return {};
    }
    const int family = addr.ss_family != 0 ? addr.ss_family : AF_INET;

#if defined(CHTTP_PLATFORM_WINDOWS)
    SOCKET s = ::socket(family, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return {};
    TcpSocket sock(static_cast<chttp_socket_t>(s));
#else
    int s = ::socket(family, SOCK_STREAM, 0);
    if (s < 0) return {};
    TcpSocket sock(s);
#endif

    sock.set_nodelay(true);
    sock.set_nonblocking(true);

#if defined(CHTTP_PLATFORM_WINDOWS)
    int cr = ::connect(static_cast<SOCKET>(sock.native_handle()),
                       reinterpret_cast<sockaddr*>(&addr), static_cast<int>(addrlen));
#else
    int cr = ::connect(sock.native_handle(), reinterpret_cast<sockaddr*>(&addr), addrlen);
#endif

    if (cr != 0) {
        const int err = last_sock_err();
        if (err != kSockErrWouldBlock && err != kSockErrInProgress) {
            return {};
        }
        if (timeout_ms > 0) {
#if defined(CHTTP_PLATFORM_WINDOWS)
            WSAPOLLFD pfd{};
            pfd.fd = static_cast<SOCKET>(sock.native_handle());
            pfd.events = POLLOUT;
            int pr = ::WSAPoll(&pfd, 1, static_cast<INT>(timeout_ms));
#else
            struct pollfd pfd{};
            pfd.fd = sock.native_handle();
            pfd.events = POLLOUT;
            int pr = ::poll(&pfd, 1, static_cast<int>(timeout_ms));
#endif
            if (pr <= 0) return {};
            int so_err = 0;
            socklen_t sl = sizeof(so_err);
#if defined(CHTTP_PLATFORM_WINDOWS)
            if (::getsockopt(static_cast<SOCKET>(sock.native_handle()), SOL_SOCKET, SO_ERROR,
                             reinterpret_cast<char*>(&so_err), &sl) != 0) return {};
#else
            if (::getsockopt(sock.native_handle(), SOL_SOCKET, SO_ERROR, &so_err, &sl) != 0) return {};
#endif
            if (so_err != 0) return {};
        }
    }

    if (!nonblocking) sock.set_nonblocking(false);
    return sock;
}

IoResult TcpSocket::recv_some(std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept {
    out_read = 0;
    if (!valid() || cap == 0) return IoResult::Error;
#if defined(CHTTP_PLATFORM_WINDOWS)
    const int n = ::recv(static_cast<SOCKET>(fd_), reinterpret_cast<char*>(dst), static_cast<int>(cap), 0);
#else
    const ssize_t n = ::recv(fd_, dst, cap, 0);
#endif
    if (n > 0) {
        out_read = static_cast<std::size_t>(n);
        return IoResult::Ok;
    }
    if (n == 0) return IoResult::Eof;
    const int err = last_sock_err();
#if defined(CHTTP_PLATFORM_WINDOWS)
    if (err == WSAEWOULDBLOCK) return IoResult::WouldBlock;
#else
    if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR) return IoResult::WouldBlock;
#endif
    return IoResult::Error;
}

IoResult TcpSocket::send_some(const std::uint8_t* src, std::size_t len, std::size_t& out_sent) noexcept {
    out_sent = 0;
    if (!valid() || len == 0) return IoResult::Error;
#if defined(CHTTP_PLATFORM_WINDOWS)
    const int n = ::send(static_cast<SOCKET>(fd_), reinterpret_cast<const char*>(src), static_cast<int>(len), 0);
#else
    const ssize_t n = ::send(fd_, src, len, MSG_NOSIGNAL);
#endif
    if (n > 0) {
        out_sent = static_cast<std::size_t>(n);
        return IoResult::Ok;
    }
    if (n == 0) return IoResult::WouldBlock;
    const int err = last_sock_err();
#if defined(CHTTP_PLATFORM_WINDOWS)
    if (err == WSAEWOULDBLOCK) return IoResult::WouldBlock;
#else
    if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR) return IoResult::WouldBlock;
#endif
    return IoResult::Error;
}

} // namespace chttp
