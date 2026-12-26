#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif
#include "chttp/http/http_server.hpp"

#include <bit>
#include <cstring>

#if defined(__AVX2__)
  #include <immintrin.h>
#endif

#if defined(CHTTP_PLATFORM_WINDOWS)
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <netinet/in.h>
  #include <poll.h>
  #include <sys/socket.h>
  #if defined(CHTTP_PLATFORM_LINUX)
    #include <pthread.h>
    #include <sched.h>
    #if defined(__GLIBC__)
      #include <malloc.h> // malloc_trim
    #endif
  #endif
#endif

namespace chttp {

namespace {

void pin_current_thread_to_core(std::size_t worker_id) noexcept {
#if defined(CHTTP_PLATFORM_LINUX)
    const unsigned int hw = std::thread::hardware_concurrency();
    if (hw == 0) return;
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(worker_id % hw, &cpuset);
    pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
#else
    (void)worker_id;
#endif
}

// Inline small copy: word stores for n<=64 avoid a libc memcpy PLT call.
CHTTP_FORCE_INLINE void copy_bytes(char* dst, const char* src, std::size_t n) noexcept {
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        std::uint64_t v = 0;
        std::memcpy(&v, src + i, 8);
        std::memcpy(dst + i, &v, 8);
    }
    for (; i < n; ++i) dst[i] = src[i];
}

// Word-at-a-time copy for the ~100 B template prefix: straight-line 8-byte
// loads/stores plus one overlapping tail word beat a libc memcpy PLT call.
// Buffers are always distinct (template -> cork), so overlap is safe.
CHTTP_FORCE_INLINE void copy_words(char* dst, const char* src, std::size_t n) noexcept {
    if (CHTTP_UNLIKELY(n < 16)) { copy_bytes(dst, src, n); return; }
    std::size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        std::uint64_t v = 0;
        std::memcpy(&v, src + i, 8);
        std::memcpy(dst + i, &v, 8);
    }
    if (i < n) {
        std::uint64_t v = 0;
        std::memcpy(&v, src + n - 8, 8);
        std::memcpy(dst + n - 8, &v, 8);
    }
}

CHTTP_FORCE_INLINE void add_relaxed(std::atomic<std::uint64_t>& ctr, std::uint64_t delta) noexcept {
    ctr.store(ctr.load(std::memory_order_relaxed) + delta, std::memory_order_relaxed);
}

// Overlapping-word inline copy for short bodies (0..64 B): zero byte loop for >=8 B.
CHTTP_FORCE_INLINE void copy_small(char* dst, const char* src, std::size_t n) noexcept {
    if (n <= 8) {
        if (n >= 4) {
            std::uint32_t a = 0, b = 0;
            std::memcpy(&a, src, 4);
            std::memcpy(&b, src + n - 4, 4);
            std::memcpy(dst, &a, 4);
            std::memcpy(dst + n - 4, &b, 4);
        } else if (n > 0) {
            dst[0] = src[0];
            if (n >= 2) dst[1] = src[1];
            if (n == 3) dst[2] = src[2];
        }
        return;
    }
    if (n <= 16) {
        std::uint64_t a = 0, b = 0;
        std::memcpy(&a, src, 8);
        std::memcpy(&b, src + n - 8, 8);
        std::memcpy(dst, &a, 8);
        std::memcpy(dst + n - 8, &b, 8);
        return;
    }
    if (n <= 32) {
        std::uint64_t a = 0, b = 0, c = 0, d = 0;
        std::memcpy(&a, src, 8);
        std::memcpy(&b, src + 8, 8);
        std::memcpy(&c, src + n - 16, 8);
        std::memcpy(&d, src + n - 8, 8);
        std::memcpy(dst, &a, 8);
        std::memcpy(dst + 8, &b, 8);
        std::memcpy(dst + n - 16, &c, 8);
        std::memcpy(dst + n - 8, &d, 8);
        return;
    }
    std::memcpy(dst, src, n);
}

// Fast copy for Worker::tmpl_prefix (160 B buffer, len <= 128).
// Caller ensures dst has at least 128 writable bytes when using the AVX2 path.
CHTTP_FORCE_INLINE void copy_prefix_fast(char* dst, const char* src, std::size_t n) noexcept {
#if defined(__AVX2__)
    if (CHTTP_LIKELY(n <= 128)) {
        const __m256i v0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src));
        const __m256i v1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + 32));
        const __m256i v2 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + 64));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), v0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + 32), v1);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + 64), v2);
        if (n > 96) {
            const __m256i v3 = _mm256_load_si256(reinterpret_cast<const __m256i*>(src + 96));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + 96), v3);
        }
        return;
    }
#endif
    copy_words(dst, src, n);
}

CHTTP_FORCE_INLINE bool header_has_token_icase(std::string_view val, std::string_view token) noexcept {
    while (!val.empty()) {
        const char* comma = simd::find_byte(val.data(), val.size(), ',');
        std::string_view part = comma ? val.substr(0, static_cast<std::size_t>(comma - val.data())) : val;
        while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) part.remove_prefix(1);
        while (!part.empty() && (part.back() == ' ' || part.back() == '\t')) part.remove_suffix(1);
        if (simd::eq_icase(part, token)) return true;
        if (!comma) break;
        val.remove_prefix(static_cast<std::size_t>(comma - val.data()) + 1);
    }
    return false;
}

// Word-at-a-time equality of a string_view against a string literal.
template <std::size_t N>
CHTTP_FORCE_INLINE bool ct_eq(std::string_view sv, const char (&lit)[N]) noexcept {
    if (CHTTP_UNLIKELY(sv.size() != N - 1)) return false;
    std::size_t i = 0;
    for (; i + 8 <= N - 1; i += 8) {
        std::uint64_t a = 0, b = 0;
        std::memcpy(&a, sv.data() + i, 8);
        std::memcpy(&b, lit + i, 8);
        if (a != b) return false;
    }
    for (; i < N - 1; ++i) {
        if (sv[i] != lit[i]) return false;
    }
    return true;
}

} // namespace

HttpServer::HttpServer(ServerConfig cfg) noexcept
    : cfg_(std::move(cfg)) {
    if (cfg_.threads == 0) cfg_.threads = 1;
    workers_.reserve(cfg_.threads);
    for (std::size_t i = 0; i < cfg_.threads; ++i) {
        workers_.push_back(std::make_unique<Worker>(this, i, cfg_));
    }
}

HttpServer::~HttpServer() noexcept {
    stop();
}

void HttpServer::on_websocket(std::string_view path, WsMessageHandler handler) {
    ws_path_ = std::string(path);
    ws_handler_ = std::move(handler);
}

bool HttpServer::enable_tls(std::string_view cert_pem, std::string_view key_pem) noexcept {
    tls_enabled_ = tls_ctx_.init_server(cert_pem, key_pem, true);
    return tls_enabled_;
}

bool HttpServer::bind() noexcept {
    if (listen_sock_.valid()) return true;
    net_init();
    listen_sock_ = TcpSocket::listen_tcp(cfg_.host, cfg_.port, cfg_.backlog, true);
    if (!listen_sock_.valid()) return false;

    sockaddr_in addr{};
    socklen_t alen = sizeof(addr);
#if defined(CHTTP_PLATFORM_WINDOWS)
    if (::getsockname(static_cast<SOCKET>(listen_sock_.native_handle()),
                      reinterpret_cast<sockaddr*>(&addr), &alen) == 0) {
        bound_port_ = ntohs(addr.sin_port);
    }
#else
    if (::getsockname(listen_sock_.native_handle(),
                      reinterpret_cast<sockaddr*>(&addr), &alen) == 0) {
        bound_port_ = ntohs(addr.sin_port);
    }
#endif
#if defined(CHTTP_PLATFORM_LINUX) && defined(__GLIBC__)
    // Return transient startup heap pages (router registration, worker
    // construction churn) to the OS before serving: lower idle RSS.
    ::malloc_trim(0);
#endif
    return true;
}

void HttpServer::spawn_worker(Worker* w, bool own_listen_sock) noexcept {
    w->thread = std::thread([this, w, own_listen_sock]() {
        if (cfg_.pin_threads) pin_current_thread_to_core(w->id);
        chttp_socket_t lfd = listen_sock_.native_handle();
#if defined(CHTTP_PLATFORM_LINUX)
        if (own_listen_sock && cfg_.threads > 1 && bound_port_ > 0) {
            w->listen_sock = TcpSocket::listen_tcp(cfg_.host, bound_port_, cfg_.backlog, true);
            if (w->listen_sock.valid()) lfd = w->listen_sock.native_handle();
        }
#else
        (void)own_listen_sock;
#endif
        w->loop.add(lfd, kEvRead, &HttpServer::on_accept_ev, w);
        serve_worker(w);
        w->loop.remove(lfd);
        w->listen_sock.close();
    });
}

bool HttpServer::run() noexcept {
    if (!listen_sock_.valid() && !bind()) return false;
    running_.store(true, std::memory_order_release);

    // Spawn secondary workers if threads > 1
    for (std::size_t i = 1; i < workers_.size(); ++i) {
        spawn_worker(workers_[i].get(), true);
    }

    // Primary worker runs on caller thread
    Worker* main_w = workers_[0].get();
    if (cfg_.pin_threads) pin_current_thread_to_core(main_w->id);
    main_w->loop.add(listen_sock_.native_handle(), kEvRead, &HttpServer::on_accept_ev, main_w);
    serve_worker(main_w);
    main_w->loop.remove(listen_sock_.native_handle());

    for (std::size_t i = 1; i < workers_.size(); ++i) {
        if (workers_[i]->thread.joinable()) workers_[i]->thread.join();
    }
    return true;
}

bool HttpServer::start_async() noexcept {
    if (!listen_sock_.valid() && !bind()) return false;
    if (running_.load(std::memory_order_acquire)) return true;

    running_.store(true, std::memory_order_release);
    for (auto& wp : workers_) {
        spawn_worker(wp.get(), wp->id > 0);
    }
    return true;
}

void HttpServer::stop() noexcept {
    const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
    for (auto& wp : workers_) {
        wp->loop.stop();
    }
    if (was_running) {
        for (auto& wp : workers_) {
            if (wp->thread.joinable()) wp->thread.join();
        }
    }
    listen_sock_.close();
}

ServerStats HttpServer::stats() const noexcept {
    ServerStats s;
    s.conn_struct_size = sizeof(Connection);
    for (const auto& wp : workers_) {
        s.total_requests  += wp->total_requests.load(std::memory_order_relaxed);
        s.total_bytes_in  += wp->total_bytes_in.load(std::memory_order_relaxed);
        s.total_bytes_out += wp->total_bytes_out.load(std::memory_order_relaxed);
        s.active_conns    += wp->active_conns.load(std::memory_order_relaxed);
        s.pool_bytes      += wp->conn_pool.bytes_reserved();
        s.ws_messages_in  += wp->ws_messages_in.load(std::memory_order_relaxed);
        s.ws_messages_out += wp->ws_messages_out.load(std::memory_order_relaxed);
    }
    return s;
}

void HttpServer::on_accept_ev(chttp_socket_t, std::uint32_t events, void* ud) noexcept {
    if (events & kEvRead) {
        auto* w = static_cast<Worker*>(ud);
        w->server->handle_accept(w);
    }
}

void HttpServer::on_client_ev(chttp_socket_t, std::uint32_t events, void* ud) noexcept {
    auto* conn = static_cast<Connection*>(ud);
    conn->worker->server->handle_client_io(conn, events);
}

void HttpServer::on_idle_timeout(void* ud) noexcept {
    auto* conn = static_cast<Connection*>(ud);
    conn->idle_timer = nullptr;
    conn->worker->server->close_conn(conn);
}

void HttpServer::on_ws_ping_timeout(void* ud) noexcept {
    auto* conn = static_cast<Connection*>(ud);
    conn->ws_ping_timer = nullptr;
    Worker* w = conn->worker;
    HttpServer* srv = w->server;
    if (srv->cfg_.ws_ping_interval_ms == 0 || conn->state != ConnState::WebSocket) return;
    if (conn->ws_awaiting_pong) {
        srv->close_conn(conn); // peer ignored the previous ping: dead conn
        return;
    }
    std::uint8_t ping_frame[4];
    const std::size_t n = ws::encode_frame(ping_frame, sizeof(ping_frame), ws::Opcode::Ping, nullptr, 0);
    srv->write_or_queue(conn, ping_frame, n);
    conn->ws_awaiting_pong = true;
    conn->ws_ping_timer = w->loop.timers().schedule(
        srv->cfg_.ws_ping_interval_ms, &HttpServer::on_ws_ping_timeout, conn,
        w->now_ms ? w->now_ms : steady_now_ms());
}

void HttpServer::arm_idle_timer(Worker* w, Connection* conn) noexcept {
    if (cfg_.idle_timeout_ms > 0) {
        conn->last_active_ms = w->now_ms ? w->now_ms : steady_now_ms();
        conn->idle_timer = w->loop.timers().schedule(
            cfg_.idle_timeout_ms, &HttpServer::on_idle_timeout, conn, conn->last_active_ms);
    }
}

HttpServer::Connection* HttpServer::setup_accepted(Worker* w, TcpSocket client, bool& pool_exhausted) noexcept {
    pool_exhausted = false;
    Connection* conn = w->conn_pool.acquire();
    if (CHTTP_UNLIKELY(!conn)) {
        pool_exhausted = true;
        return nullptr; // client closes via TcpSocket destruction
    }
    add_relaxed(w->active_conns, 1);
    conn->sock   = std::move(client);
    conn->worker = w;
    if (cfg_.busy_poll_us > 0) conn->sock.set_busy_poll(cfg_.busy_poll_us); // best-effort (EPERM ignored)
    if (tls_enabled_) {
        conn->tls = new (std::nothrow) TlsSession(tls_ctx_);
        if (!conn->tls || !conn->tls->valid()) {
            w->conn_pool.release(conn);
            w->active_conns.store(w->active_conns.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
            return nullptr;
        }
        conn->state = ConnState::TlsHandshake;
    } else {
        conn->state = ConnState::Http;
    }
    return conn;
}

void HttpServer::handle_accept(Worker* w) noexcept {
    TcpSocket& lsock = w->listen_sock.valid() ? w->listen_sock : listen_sock_;
    // Drain accept queue completely until WouldBlock (required for Linux EPOLLET)
    for (;;) {
        TcpSocket client = lsock.accept_one();
        if (!client.valid()) break;

        bool pool_exhausted = false;
        Connection* conn = setup_accepted(w, std::move(client), pool_exhausted);
        if (CHTTP_UNLIKELY(!conn)) {
            if (pool_exhausted) break;
            continue;
        }

        if (!w->loop.add(conn->sock.native_handle(), kEvRead, &HttpServer::on_client_ev, conn)) {
            w->conn_pool.release(conn);
            w->active_conns.store(w->active_conns.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
            continue;
        }
        arm_idle_timer(w, conn);
    }
}

void HttpServer::serve_worker(Worker* w) noexcept {
    // Initialize cached clock BEFORE entering the poll loop so the first 63
    // busy polls can never underflow `w->now_ms - conn->last_active_ms`.
    w->now_ms = steady_now_ms();
    w->last_date_ms = w->now_ms;
    DateCache::refresh();
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    if (cfg_.use_io_uring && init_uring(w)) {
        uring_loop(w);
        return;
    }
#endif
    while (running_.load(std::memory_order_acquire)) {
        // Refresh the cached clock only on timeout or every 64th busy poll:
        // timers/date have >=50 ms / 1 s granularity, and this removes a
        // vDSO clock read from almost every hot batch.
        const int nev = w->loop.poll_once(50, w->now_ms);
        if (nev <= 0 || (++w->poll_tick & 63u) == 0) {
            w->now_ms = steady_now_ms();
            if (CHTTP_UNLIKELY(w->now_ms - w->last_date_ms >= 1000)) {
                w->last_date_ms = w->now_ms;
                DateCache::refresh();
            }
        }
    }
}

void HttpServer::conn_want_write(Connection* conn) noexcept {
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    Worker* w = conn->worker;
    if (w->uring_mode) {
        if (!conn->uring_poll_pending) uring_submit_poll(w, conn);
        return;
    }
#endif
    conn->worker->loop.modify(conn->sock.native_handle(), kEvRead | kEvWrite);
}

void HttpServer::process_read_data(Connection* conn, std::uint8_t* data, std::size_t len) noexcept {
    if (CHTTP_UNLIKELY(conn->partial_rx != nullptr)) {
        if (conn->partial_rx->size() + len > cfg_.max_body_size + cfg_.max_header_size) {
            conn->state = ConnState::Closing;
            return;
        }
        conn->partial_rx->append(reinterpret_cast<const char*>(data), len);
        auto* ptr = reinterpret_cast<std::uint8_t*>(conn->partial_rx->data());
        const std::size_t plen = conn->partial_rx->size();
        if (conn->state == ConnState::Http) process_http(conn, ptr, plen);
        else if (conn->state == ConnState::WebSocket) process_ws(conn, ptr, plen);
    } else {
        if (conn->state == ConnState::Http) process_http(conn, data, len);
        else if (conn->state == ConnState::WebSocket) process_ws(conn, data, len);
    }
}

// Returns true when the connection must close (handshake/decrypt failure).
bool HttpServer::feed_tls(Connection* conn, const std::uint8_t* data, std::size_t len) noexcept {
    Worker* w = conn->worker;
    bool closed = false;
    conn->tls->feed_encrypted(data, len);
    if (conn->state == ConnState::TlsHandshake) {
        TlsStatus hs = conn->tls->do_handshake();
        drain_tls_tx(conn);
        if (hs == TlsStatus::Ok) {
            if (conn->tls->negotiated_alpn() == "h2") {
                conn->h2 = new (std::nothrow) h2::Session(h2::Session::Role::Server);
                if (!conn->h2) return true;
                conn->h2->set_request_handler([this, w](std::uint32_t, const HttpRequest& req, Response& resp) {
                    RouteParamList params;
                    const RouteEntry* entry = router_.match_entry(req.method, req.path, params);
                    HttpRequest rcopy = req;
                    rcopy.params = params;
                    router_.dispatch(entry, rcopy, resp);
                    if (req.method == HttpMethod::HEAD) {
                        resp.body_owned.clear();
                        resp.body_view = {};
                    }
                    add_relaxed(w->total_requests, 1);
                });
                conn->h2->start();
                if (conn->h2->out_size() > 0) {
                    write_or_queue(conn, conn->h2->out_data(), conn->h2->out_size());
                    conn->h2->consume_out(conn->h2->out_size());
                }
                conn->state = ConnState::Http2;
            } else {
                conn->state = ConnState::Http;
            }
        } else if (hs == TlsStatus::Error || hs == TlsStatus::Closed) {
            return true;
        } else {
            return false; // WantRead/WantWrite: needs more encrypted bytes
        }
    }
    // Decrypt all available TLS records
    std::uint8_t plain[16384];
    while (conn->state != ConnState::Closing) {
        std::size_t dn = 0;
        TlsStatus st = conn->tls->read(plain, sizeof(plain), dn);
        if (st == TlsStatus::Ok && dn > 0) {
            if (CHTTP_UNLIKELY(conn->partial_rx != nullptr)) {
                if (conn->partial_rx->size() + dn > cfg_.max_body_size + cfg_.max_header_size) {
                    conn->state = ConnState::Closing;
                    break;
                }
                conn->partial_rx->append(reinterpret_cast<const char*>(plain), dn);
                auto* ptr = reinterpret_cast<std::uint8_t*>(conn->partial_rx->data());
                const std::size_t plen = conn->partial_rx->size();
                if (conn->state == ConnState::Http) process_http(conn, ptr, plen);
                else if (conn->state == ConnState::Http2) process_h2(conn, ptr, plen);
                else if (conn->state == ConnState::WebSocket) process_ws(conn, ptr, plen);
            } else {
                if (conn->state == ConnState::Http) process_http(conn, plain, dn);
                else if (conn->state == ConnState::Http2) process_h2(conn, plain, dn);
                else if (conn->state == ConnState::WebSocket) process_ws(conn, plain, dn);
            }
        } else if (st == TlsStatus::WantRead || st == TlsStatus::WantWrite) {
            if (!drain_tls_tx(conn)) closed = true;
            break;
        } else {
            closed = true;
            break;
        }
    }
    return closed;
}

bool HttpServer::drain_tls_tx(Connection* conn) noexcept {
    if (!conn->tls) return true;
    std::uint8_t enc_buf[16384];
    for (;;) {
        const std::size_t n = conn->tls->drain_encrypted(enc_buf, sizeof(enc_buf));
        if (n == 0) break;
        if (!write_raw_or_queue(conn, enc_buf, n)) return false;
    }
    return true;
}

bool HttpServer::write_raw_or_queue(Connection* conn, const void* data, std::size_t len) noexcept {
    if (len == 0) return true;
    Worker* w = conn->worker;

#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    // Preserve strict TCP byte order: if an IORING_OP_SEND is already in flight
    // (or backpressure data is queued), append to pending_tx and drain on completion.
    if (w->uring_mode && conn->uring_send_pending) {
        if (!conn->pending_tx) conn->pending_tx = new (std::nothrow) std::string();
        if (CHTTP_UNLIKELY(!conn->pending_tx ||
                           conn->pending_tx->size() - conn->tx_offset + len > cfg_.max_pending_tx)) {
            conn->state = ConnState::Closing;
            return false;
        }
        conn->pending_tx->append(static_cast<const char*>(data), len);
        return true;
    }
#endif

    // If there is already queued backpressure data, append to pending_tx
    if (CHTTP_UNLIKELY(conn->pending_tx != nullptr && !conn->pending_tx->empty())) {
        if (CHTTP_UNLIKELY(conn->pending_tx->size() - conn->tx_offset + len > cfg_.max_pending_tx)) {
            conn->state = ConnState::Closing;
            return false;
        }
        conn->pending_tx->append(static_cast<const char*>(data), len);
        return true;
    }

#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    // Batched io_uring send fast path: copies into a lazily-touched slab slice
    // and rides the same io_uring_enter as recv/accept/timeout (zero extra syscall!).
    if (w->uring_mode && conn->tls == nullptr && !conn->uring_deferred &&
        len <= static_cast<std::size_t>(UringState::kTxSliceSize)) {
        if (uring_submit_send(w, conn, data, len)) return true;
        // Fall through to synchronous send if tx slab or SQ is momentarily exhausted.
    }
#endif

    // Fast path: direct non-blocking send with ZERO allocation!
    const auto* ptr = static_cast<const std::uint8_t*>(data);
    std::size_t sent_total = 0;
    while (sent_total < len) {
        std::size_t nsent = 0;
        IoResult r = conn->sock.send_some(ptr + sent_total, len - sent_total, nsent);
        if (r == IoResult::Ok) {
            sent_total += nsent;
            add_relaxed(w->total_bytes_out, nsent);
        } else if (r == IoResult::WouldBlock) {
            const std::size_t rem = len - sent_total;
            if (CHTTP_UNLIKELY(rem > cfg_.max_pending_tx)) {
                conn->state = ConnState::Closing;
                return false;
            }
            // Allocate pending_tx ON DEMAND only when socket buffer is full!
            if (!conn->pending_tx) conn->pending_tx = new (std::nothrow) std::string();
            if (CHTTP_UNLIKELY(!conn->pending_tx)) {
                conn->state = ConnState::Closing;
                return false;
            }
            conn->pending_tx->assign(reinterpret_cast<const char*>(ptr + sent_total), rem);
            conn->tx_offset = 0;
            conn_want_write(conn);
            return true;
        } else {
            conn->state = ConnState::Closing;
            return false;
        }
    }
    return true;
}

bool HttpServer::write_or_queue(Connection* conn, const void* data, std::size_t len) noexcept {
    if (len == 0) return true;
    if (CHTTP_UNLIKELY(conn->tls != nullptr)) {
        const auto* ptr = static_cast<const std::uint8_t*>(data);
        std::size_t off = 0;
        while (off < len) {
            std::size_t nw = 0;
            TlsStatus st = conn->tls->write(ptr + off, len - off, nw);
            if (!drain_tls_tx(conn)) {
                conn->state = ConnState::Closing;
                return false;
            }
            if (st == TlsStatus::Ok) {
                off += nw;
            } else if (st == TlsStatus::WantWrite || st == TlsStatus::WantRead) {
                if (st == TlsStatus::WantRead) return true; // await more TLS record bytes
                continue;
            } else {
                conn->state = ConnState::Closing;
                return false;
            }
        }
        return true;
    }
    return write_raw_or_queue(conn, data, len);
}

void HttpServer::flush_pending(Connection* conn) noexcept {
    if (!conn->pending_tx || conn->pending_tx->empty()) return;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    if (conn->worker->uring_mode && conn->uring_send_pending) return;
#endif
    Worker* w = conn->worker;
    const auto* base = reinterpret_cast<const std::uint8_t*>(conn->pending_tx->data());
    const std::size_t total = conn->pending_tx->size();

    while (conn->tx_offset < total) {
        std::size_t nsent = 0;
        IoResult r = conn->sock.send_some(base + conn->tx_offset, total - conn->tx_offset, nsent);
        if (r == IoResult::Ok) {
            conn->tx_offset += static_cast<std::uint32_t>(nsent);
            add_relaxed(w->total_bytes_out, nsent);
        } else if (r == IoResult::WouldBlock) {
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
            if (w->uring_mode) conn_want_write(conn); // re-arm POLLOUT (epoll ET re-arms via modify in write path)
#endif
            return;
        } else {
            conn->state = ConnState::Closing;
            return;
        }
    }
    // Reclaim heap memory immediately once drained to keep idle RAM tiny!
    delete conn->pending_tx;
    conn->pending_tx = nullptr;
    conn->tx_offset = 0;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    if (w->uring_mode) {
        if (conn->state == ConnState::Closing) close_conn(conn);
        return;
    }
#endif
    w->loop.modify(conn->sock.native_handle(), kEvRead);
}

void HttpServer::handle_client_io(Connection* conn, std::uint32_t events) noexcept {
    if (events & (kEvError | kEvHup)) {
        close_conn(conn);
        return;
    }

    Worker* w = conn->worker;

    if (events & kEvRead) {
        bool closed = false;
        // Loop until WouldBlock so Linux EPOLLET never stalls on large bursts
        for (;;) {
            std::size_t nread = 0;
            IoResult r = conn->sock.recv_some(w->recv_buf.data(), w->recv_buf.size(), nread);
            if (r == IoResult::Ok) {
                add_relaxed(w->total_bytes_in, nread);

                // Coalesce idle-timer updates to at most once per second (underflow-safe)
                if (cfg_.idle_timeout_ms > 0 && w->now_ms >= conn->last_active_ms &&
                    w->now_ms - conn->last_active_ms >= 1000) {
                    conn->last_active_ms = w->now_ms;
                    if (conn->idle_timer) w->loop.timers().cancel(conn->idle_timer);
                    conn->idle_timer = w->loop.timers().schedule(
                        cfg_.idle_timeout_ms, &HttpServer::on_idle_timeout, conn, w->now_ms);
                }

                if (CHTTP_UNLIKELY(conn->tls != nullptr)) {
                    if (feed_tls(conn, w->recv_buf.data(), nread)) closed = true;
                    if (closed || conn->state == ConnState::Closing) break;
                    continue;
                }

                process_read_data(conn, w->recv_buf.data(), nread);
                if (conn->state == ConnState::Closing) break;
                // If kernel returned less than buffer size, we already drained it — skip redundant recv()!
                if (nread < w->recv_buf.size()) break;
            } else if (r == IoResult::WouldBlock) {
                break;
            } else {
                closed = true;
                break;
            }
        }

        if (closed && (!conn->pending_tx || conn->pending_tx->empty())) {
            close_conn(conn);
            return;
        }
    }

    if (events & kEvWrite) {
        flush_pending(conn);
    }

    if (conn->state == ConnState::Closing && (!conn->pending_tx || conn->pending_tx->empty())) {
        close_conn(conn);
    }
}

void HttpServer::process_http(Connection* conn, std::uint8_t* data, std::size_t len) noexcept {
    Worker* w = conn->worker;
    std::size_t offset = 0;

    // Fast response batching (corking) into worker's shared send_buf!
    std::size_t cork_pos = 0;
    const std::size_t cork_cap = w->send_buf.size();
    HttpRequest req;
    Response resp;
    const char* buf_end = reinterpret_cast<const char*>(data) + len;

    while (offset < len && conn->state == ConnState::Http) {
        std::string_view view(reinterpret_cast<const char*>(data + offset), len - offset);
        std::size_t consumed = 0;
        ParseResult pr = Http1Parser::parse_request(view, req, consumed);

        if (pr == ParseResult::Incomplete) {
            // Enforce max_header_size when headers aren't terminated yet (slowloris guard).
            const std::size_t cap = view.find("\r\n\r\n") == std::string_view::npos
                                        ? cfg_.max_header_size
                                        : (cfg_.max_body_size + cfg_.max_header_size);
            if (CHTTP_UNLIKELY(view.size() > cap)) {
                char err_buf[256];
                Http1Builder b(err_buf, sizeof(err_buf));
                const int code = (cap == cfg_.max_header_size) ? 431 : 413;
                auto resp_sv = b.build_response(code, "text/plain",
                                                code == 431 ? "Request Header Fields Too Large" : "Payload Too Large",
                                                false);
                if (cork_pos > 0) write_or_queue(conn, w->send_buf.data(), cork_pos);
                write_or_queue(conn, resp_sv.data(), resp_sv.size());
                conn->state = ConnState::Closing;
                return;
            }
            if (!conn->partial_rx) {
                conn->partial_rx = new (std::nothrow) std::string(view);
            } else if (offset > 0) {
                conn->partial_rx->erase(0, offset);
            }
            if (cork_pos > 0) write_or_queue(conn, w->send_buf.data(), cork_pos);
            return;
        }

        if (CHTTP_UNLIKELY(req.content_length > cfg_.max_body_size)) {
            char err_buf[256];
            Http1Builder b(err_buf, sizeof(err_buf));
            auto resp_sv = b.build_response(413, "text/plain", "Payload Too Large", false);
            if (cork_pos > 0) write_or_queue(conn, w->send_buf.data(), cork_pos);
            write_or_queue(conn, resp_sv.data(), resp_sv.size());
            conn->state = ConnState::Closing;
            break;
        }

        if (pr == ParseResult::Error) {
            char err_buf[256];
            Http1Builder b(err_buf, sizeof(err_buf));
            auto resp_sv = b.build_response(400, "text/plain", "Bad Request", false);
            if (cork_pos > 0) write_or_queue(conn, w->send_buf.data(), cork_pos);
            write_or_queue(conn, resp_sv.data(), resp_sv.size());
            conn->state = ConnState::Closing;
            break;
        }

        // WebSocket Upgrade (RFC 6455)
        if (CHTTP_UNLIKELY(req.is_websocket && !ws_path_.empty() && req.path == ws_path_)) {
            const std::string_view key  = req.get_header("Sec-WebSocket-Key");
            const std::string_view ver  = req.get_header("Sec-WebSocket-Version");
            const std::string_view conn_hdr = req.get_header("Connection");
            const bool valid_ws = req.method == HttpMethod::GET &&
                                  key.size() >= 16 &&
                                  (ver.empty() || ver == "13") &&
                                  header_has_token_icase(conn_hdr, "upgrade");
            if (valid_ws) {
                if (cork_pos > 0) {
                    write_or_queue(conn, w->send_buf.data(), cork_pos);
                    cork_pos = 0;
                }
                char hs_buf[512];
                std::size_t n = ws::build_handshake_response(key, hs_buf, sizeof(hs_buf));
                if (n > 0) {
                    write_or_queue(conn, hs_buf, n);
                    conn->state = ConnState::WebSocket;
                    if (cfg_.ws_ping_interval_ms > 0) {
                        conn->ws_ping_timer = w->loop.timers().schedule(
                            cfg_.ws_ping_interval_ms, &HttpServer::on_ws_ping_timeout, conn,
                            w->now_ms ? w->now_ms : steady_now_ms());
                    }
                    offset += consumed;
                    // Process any pipelined WS frames right away (erase HTTP prefix first so partial_rx stays aligned!)
                    if (offset < len) {
                        if (CHTTP_UNLIKELY(conn->partial_rx != nullptr)) {
                            conn->partial_rx->erase(0, offset);
                            process_ws(conn, reinterpret_cast<std::uint8_t*>(conn->partial_rx->data()),
                                       conn->partial_rx->size());
                        } else {
                            process_ws(conn, data + offset, len - offset);
                        }
                        return;
                    }
                    break;
                }
            }
        }

        // Reset per-request arena BEFORE chunked decoding so decoded body stays valid.
        w->arena.reset();
        if (CHTTP_UNLIKELY(req.chunked)) {
            const std::size_t avail = req.body.size();
            const std::size_t cap = avail < cfg_.max_body_size ? avail : cfg_.max_body_size;
            char* dec_buf = cap > 0 ? w->arena.alloc_chars(cap) : nullptr;
            std::size_t dlen = 0, dcons = 0;
            const ParseResult cr = Http1Parser::decode_chunked(req.body, dec_buf, cap, dlen, dcons);
            if (cr == ParseResult::Incomplete) {
                if (CHTTP_UNLIKELY(view.size() > cfg_.max_body_size + cfg_.max_header_size)) {
                    char err_buf[256];
                    Http1Builder b(err_buf, sizeof(err_buf));
                    auto resp_sv = b.build_response(413, "text/plain", "Payload Too Large", false);
                    if (cork_pos > 0) write_or_queue(conn, w->send_buf.data(), cork_pos);
                    write_or_queue(conn, resp_sv.data(), resp_sv.size());
                    conn->state = ConnState::Closing;
                    return;
                }
                if (!conn->partial_rx) conn->partial_rx = new (std::nothrow) std::string(view);
                else if (offset > 0) conn->partial_rx->erase(0, offset);
                if (cork_pos > 0) write_or_queue(conn, w->send_buf.data(), cork_pos);
                return;
            }
            if (cr == ParseResult::Error) {
                char err_buf[256];
                Http1Builder b(err_buf, sizeof(err_buf));
                auto resp_sv = b.build_response(400, "text/plain", "Bad Request", false);
                if (cork_pos > 0) write_or_queue(conn, w->send_buf.data(), cork_pos);
                write_or_queue(conn, resp_sv.data(), resp_sv.size());
                conn->state = ConnState::Closing;
                break;
            }
            req.body = dec_buf ? std::string_view(dec_buf, dlen) : std::string_view{};
            req.content_length = dlen;
            consumed += dcons;
        }

        // Route & invoke handler. Static routes (<=16 B paths) hit the per-worker
        // word-key cache, masked to exact path length so query strings / trailing
        // bytes never cause misses or cache thrashing.
        resp.reset();
        const RouteEntry* entry = nullptr;
        if (CHTTP_LIKELY(req.path.size() <= 16 && req.path.data() + 16 <= buf_end &&
                         std::endian::native == std::endian::little)) {
            const std::size_t plen = req.path.size();
            std::uint64_t lo = 0, hi = 0;
            std::memcpy(&lo, req.path.data(), 8);
            if (plen < 8) {
                lo &= (plen == 0) ? 0ULL : ((1ULL << (plen * 8)) - 1ULL);
            } else if (plen > 8) {
                std::memcpy(&hi, req.path.data() + 8, 8);
                if (plen < 16) hi &= ((1ULL << ((plen - 8) * 8)) - 1ULL);
            }
            auto& slot = w->route_cache[(lo ^ (lo >> 32) ^ plen) & 7];
            if (CHTTP_LIKELY(slot.valid && slot.method == req.method && slot.len == plen &&
                             slot.lo == lo && slot.hi == hi)) {
                entry = slot.entry;
            } else {
                entry = router_.match_entry(req.method, req.path, req.params);
                if (entry != nullptr && req.params.empty()) {
                    slot.lo = lo; slot.hi = hi; slot.len = plen;
                    slot.entry = entry; slot.method = req.method; slot.valid = true;
                }
            }
        } else {
            entry = router_.match_entry(req.method, req.path, req.params);
        }

        // Inline fast path: no middleware + stateless raw handler pointer.
        if (CHTTP_LIKELY(!router_.has_middleware() && entry != nullptr && entry->raw != nullptr)) {
            entry->raw(req, resp);
        } else {
            router_.dispatch(entry, req, resp);
        }

        // HEAD: Content-Length announces the would-be body size, no body sent.
        const bool head_request = req.method == HttpMethod::HEAD;
        // Materialize a direct body_writer into owned storage with a growing
        // heap buffer. Writer must be pure/idempotent (it may be re-called).
        // Used on fallback paths (HEAD / non-200 / extra headers / cork overflow).
        auto materialize_writer = [&]() noexcept {
            constexpr std::size_t kMaxWriterBody = 64u << 20;
            std::size_t cap2 = 8192;
            for (;;) {
                resp.body_owned.resize(cap2);
                std::size_t wlen = 0;
                resp.body_writer(resp.body_writer_ctx, resp.body_owned.data(), cap2, wlen);
                if (wlen <= cap2) { resp.body_owned.resize(wlen); break; }
                if (cap2 >= kMaxWriterBody) { resp.body_owned.clear(); break; }
                std::size_t next = cap2 * 2;
                if (wlen > next && wlen <= kMaxWriterBody) next = wlen;
                cap2 = next;
            }
            resp.body_view = resp.body_owned;
            resp.body_writer = nullptr;
            resp.body_writer_ctx = nullptr;
        };
        if (CHTTP_UNLIKELY(resp.body_writer != nullptr &&
                           (head_request || resp.status_code != 200 || !resp.extra_headers.empty() ||
                            resp.content_length_override.has_value()))) {
            materialize_writer();
        }
        std::string_view full_body = resp.body();
        std::string_view body = head_request ? std::string_view{} : full_body;
        const std::optional<std::size_t> cl_override =
            resp.content_length_override.has_value()
                ? resp.content_length_override
                : (head_request ? std::optional<std::size_t>(full_body.size()) : std::nullopt);
        bool built_fast = false;

        // Template fast path: 200 + known content-type + no extra headers.
        // Header prefix/suffix are strictly synced to DateCache::current_sec().
        if (CHTTP_LIKELY(resp.status_code == 200 && resp.extra_headers.empty() &&
                         !head_request && !cl_override.has_value())) {
            int kind = (resp.content_type.data() == resp.ct_ptr_) ? static_cast<int>(resp.ct_kind_) : -1;
            if (CHTTP_UNLIKELY(kind < 0)) {
                kind = ct_eq(resp.content_type, "text/plain; charset=utf-8") ? 0
                     : ct_eq(resp.content_type, "application/json")        ? 1 : -1;
            } else if (kind > 1) {
                kind = -1;
            }
            if (CHTTP_LIKELY(kind >= 0)) {
                const std::int64_t date_sec = cfg_.send_date_header ? DateCache::current_sec() : 0;
                if (CHTTP_UNLIKELY(kind != w->tmpl_kind || w->tmpl_keep_alive != req.keep_alive ||
                                   date_sec != w->tmpl_date_sec)) {
                    Http1Builder tb(w->tmpl_prefix, sizeof(w->tmpl_prefix));
                    tb.write_raw("HTTP/1.1 200 OK\r\n", 17);
                    if (cfg_.send_date_header) tb.write_raw(DateCache::header_line());
                    tb.write_raw("Content-Type: ", 14);
                    tb.write_raw(resp.content_type);
                    tb.write_raw("\r\nContent-Length: ", 18);
                    w->tmpl_prefix_len = tb.size();
                    w->tmpl_suffix_len = req.keep_alive ? 4 : 23;
                    if (req.keep_alive) {
                        std::memcpy(w->tmpl_suffix, "\r\n\r\n", 4);
                    } else {
                        std::memcpy(w->tmpl_suffix, "\r\nConnection: close\r\n\r\n", 23);
                    }
                    w->tmpl_kind          = kind;
                    w->tmpl_keep_alive    = req.keep_alive;
                    w->tmpl_date_sec      = date_sec;
                    w->tmpl_full_body_len = static_cast<std::size_t>(-1);
                }
                if (CHTTP_UNLIKELY(resp.body_writer != nullptr)) {
                    // Zero-copy direct-to-send_buf writer (e.g. JsonWriter straight into cork buffer).
                    const std::size_t hdr_base = w->tmpl_prefix_len + 2 + w->tmpl_suffix_len;
                    if (cork_pos + hdr_base + 128 > cork_cap && cork_pos > 0) {
                        write_or_queue(conn, w->send_buf.data(), cork_pos);
                        cork_pos = 0;
                    }
                    if (cork_pos + hdr_base + 128 <= cork_cap) {
                        char* base = w->send_buf.data() + cork_pos;
                        copy_prefix_fast(base, w->tmpl_prefix, w->tmpl_prefix_len);
                        char* len_dst = base + w->tmpl_prefix_len;
                        char* suf_dst = len_dst + 2;
                        if (CHTTP_LIKELY(w->tmpl_suffix_len == 4)) {
                            std::memcpy(suf_dst, "\r\n\r\n", 4);
                        } else {
                            copy_bytes(suf_dst, w->tmpl_suffix, w->tmpl_suffix_len);
                        }
                        char* body_dst = suf_dst + w->tmpl_suffix_len;
                        const std::size_t body_cap = cork_cap - (cork_pos + hdr_base);
                        std::size_t blen = 0;
                        resp.body_writer(resp.body_writer_ctx, body_dst, body_cap, blen);
                        if (CHTTP_LIKELY(blen <= body_cap)) {
                            if (CHTTP_LIKELY(blen >= 10 && blen < 100)) {
                                // Common small JSON payload (10..99 B): patch 2 digits in place, zero shift!
                                const std::size_t q = blen / 10;
                                len_dst[0] = static_cast<char>('0' + q);
                                len_dst[1] = static_cast<char>('0' + (blen - q * 10));
                                cork_pos += hdr_base + blen;
                                built_fast = true;
                            } else if (blen < 10) {
                                len_dst[0] = static_cast<char>('0' + blen);
                                std::memmove(len_dst + 1, suf_dst, w->tmpl_suffix_len + blen);
                                cork_pos += w->tmpl_prefix_len + 1 + w->tmpl_suffix_len + blen;
                                built_fast = true;
                            } else {
                                char numbuf[24];
                                const auto [np, ec] = std::to_chars(numbuf, numbuf + sizeof(numbuf), blen);
                                (void)ec;
                                const std::size_t numlen = static_cast<std::size_t>(np - numbuf);
                                const std::size_t shift = numlen - 2;
                                if (cork_pos + hdr_base + blen + shift <= cork_cap) {
                                    std::memmove(suf_dst + shift, suf_dst, w->tmpl_suffix_len + blen);
                                    copy_bytes(len_dst, numbuf, numlen);
                                    cork_pos += hdr_base + blen + shift;
                                    built_fast = true;
                                }
                            }
                        }
                    }
                    if (!built_fast) {
                        // Direct write did not fit the cork: materialize owned
                        // and let the generic builder path below send it.
                        materialize_writer();
                        full_body = resp.body();
                        body = head_request ? std::string_view{} : full_body;
                    }
                } else {
                    const std::size_t blen = body.size();
                    if (CHTTP_LIKELY(blen == w->tmpl_full_body_len &&
                                     cork_pos + w->tmpl_full_len + blen <= cork_cap &&
                                     cork_pos + 128 <= cork_cap)) {
                        // Ultra-hot path: 1 AVX2 header copy + 1 inline body copy (0 digit formatting!).
                        char* dst = w->send_buf.data() + cork_pos;
                        copy_prefix_fast(dst, w->tmpl_full_hdr, w->tmpl_full_len);
                        dst += w->tmpl_full_len;
                        if (CHTTP_LIKELY(blen <= 64)) {
                            copy_small(dst, body.data(), blen);
                        } else {
                            std::memcpy(dst, body.data(), blen);
                        }
                        cork_pos += w->tmpl_full_len + blen;
                        built_fast = true;
                    } else {
                        const std::size_t max_est = w->tmpl_prefix_len + 24 + w->tmpl_suffix_len + blen;
                        if (CHTTP_LIKELY(cork_pos + max_est <= cork_cap && cork_pos + 128 <= cork_cap)) {
                            char* dst = w->send_buf.data() + cork_pos;
                            copy_prefix_fast(dst, w->tmpl_prefix, w->tmpl_prefix_len);
                            dst += w->tmpl_prefix_len;
                            if (CHTTP_LIKELY(blen < 100)) {
                                if (blen < 10) {
                                    *dst++ = static_cast<char>('0' + blen);
                                } else {
                                    const std::size_t q = blen / 10;
                                    dst[0] = static_cast<char>('0' + q);
                                    dst[1] = static_cast<char>('0' + (blen - q * 10));
                                    dst += 2;
                                }
                            } else {
                                const auto [p, ec] = std::to_chars(dst, dst + 24, blen);
                                dst = p;
                                (void)ec;
                            }
                            if (CHTTP_LIKELY(w->tmpl_suffix_len == 4)) {
                                std::memcpy(dst, "\r\n\r\n", 4);
                                dst += 4;
                            } else {
                                copy_bytes(dst, w->tmpl_suffix, w->tmpl_suffix_len);
                                dst += w->tmpl_suffix_len;
                            }
                            const std::size_t hdr_len = static_cast<std::size_t>(dst - (w->send_buf.data() + cork_pos));
                            if (CHTTP_LIKELY(hdr_len <= sizeof(w->tmpl_full_hdr))) {
                                std::memcpy(w->tmpl_full_hdr, w->send_buf.data() + cork_pos, hdr_len);
                                w->tmpl_full_len      = hdr_len;
                                w->tmpl_full_body_len = blen;
                            }
                            if (CHTTP_LIKELY(blen <= 64)) {
                                copy_small(dst, body.data(), blen);
                            } else {
                                std::memcpy(dst, body.data(), blen);
                            }
                            cork_pos += hdr_len + blen;
                            built_fast = true;
                        }
                    }
                }
            }
        }

        if (built_fast) {
            // Response already corked via the template fast path above.
        } else {
            const std::size_t est_size = body.size() + 256 + resp.extra_headers.size() * 64;
            if (CHTTP_LIKELY(cork_pos + est_size <= cork_cap)) {
                Http1Builder builder(w->send_buf.data() + cork_pos, cork_cap - cork_pos);
                auto wire = builder.build_response(
                    resp.status_code, resp.content_type, body,
                    req.keep_alive, resp.extra_headers.data(), resp.extra_headers.size(),
                    cl_override, cfg_.send_date_header);
                cork_pos += wire.size();
            } else {
                if (cork_pos > 0) {
                    write_or_queue(conn, w->send_buf.data(), cork_pos);
                    cork_pos = 0;
                }
                if (est_size <= cork_cap) {
                    Http1Builder builder(w->send_buf.data(), cork_cap);
                    auto wire = builder.build_response(
                        resp.status_code, resp.content_type, body,
                        req.keep_alive, resp.extra_headers.data(), resp.extra_headers.size(),
                        cl_override, cfg_.send_date_header);
                    cork_pos = wire.size();
                } else {
                    char* out_ptr = w->arena.alloc_chars(est_size);
                    Http1Builder builder(out_ptr, est_size);
                    auto wire = builder.build_response(
                        resp.status_code, resp.content_type, body,
                        req.keep_alive, resp.extra_headers.data(), resp.extra_headers.size(),
                        cl_override, cfg_.send_date_header);
                    if (!wire.empty()) write_or_queue(conn, wire.data(), wire.size());
                    // Immediately reclaim large overflow blocks instead of pinning until next request.
                    if (w->arena.has_overflow()) w->arena.reset();
                }
            }
        }

        offset += consumed;
        add_relaxed(w->total_requests, 1);

        if (!req.keep_alive) {
            conn->state = ConnState::Closing;
            break;
        }
    }

    if (cork_pos > 0) {
        write_or_queue(conn, w->send_buf.data(), cork_pos);
    }

    if (CHTTP_UNLIKELY(conn->partial_rx != nullptr)) {
        delete conn->partial_rx;
        conn->partial_rx = nullptr;
    }
}

void HttpServer::process_h2(Connection* conn, std::uint8_t* data, std::size_t len) noexcept {
    if (!conn->h2) {
        conn->state = ConnState::Closing;
        return;
    }
    if (!conn->h2->feed(data, len)) {
        if (conn->h2->out_size() > 0) {
            write_or_queue(conn, conn->h2->out_data(), conn->h2->out_size());
            conn->h2->consume_out(conn->h2->out_size());
        }
        conn->state = ConnState::Closing;
        return;
    }
    if (conn->h2->out_size() > 0) {
        write_or_queue(conn, conn->h2->out_data(), conn->h2->out_size());
        conn->h2->consume_out(conn->h2->out_size());
    }
}

void HttpServer::process_ws(Connection* conn, std::uint8_t* data, std::size_t len) noexcept {
    Worker* w = conn->worker;
    std::size_t offset = 0;

    while (offset < len && conn->state == ConnState::WebSocket) {
        ws::Frame frame;
        std::size_t consumed = 0;
        ws::DecodeStatus st = ws::decode_frame(data + offset, len - offset, frame, consumed, true);

        if (st == ws::DecodeStatus::Incomplete) {
            std::string_view rem(reinterpret_cast<const char*>(data + offset), len - offset);
            if (!conn->partial_rx) conn->partial_rx = new (std::nothrow) std::string(rem);
            else if (offset > 0) conn->partial_rx->erase(0, offset);
            return;
        }
        if (st == ws::DecodeStatus::Error || !frame.masked) {
            // RFC 6455: client->server frames MUST be masked
            conn->state = ConnState::Closing;
            break;
        }

        add_relaxed(w->ws_messages_in, 1);

        // Deliver one complete (possibly reassembled) data message.
        auto deliver = [&](ws::Opcode op, std::string_view payload) -> bool {
            if (cfg_.validate_ws_utf8 && op == ws::Opcode::Text &&
                CHTTP_UNLIKELY(!ws::validate_utf8(payload))) {
                conn->state = ConnState::Closing;
                return false;
            }
            if (ws_handler_) {
                std::string& reply = w->ws_reply_scratch;
                reply.clear();
                ws::Opcode reply_op = op;
                ws_handler_(op, payload, reply, reply_op);
                if (!reply.empty()) {
                    const std::size_t need = reply.size() + 16;
                    std::string encoded;
                    std::uint8_t* dst = nullptr;
                    std::size_t cap = 0;
                    if (need <= w->send_buf.size()) {
                        dst = reinterpret_cast<std::uint8_t*>(w->send_buf.data());
                        cap = w->send_buf.size();
                    } else {
                        encoded.resize(need);
                        dst = reinterpret_cast<std::uint8_t*>(encoded.data());
                        cap = need;
                    }
                    const std::size_t n = ws::encode_frame(dst, cap, reply_op, reply.data(), reply.size(), true, false);
                    if (n > 0) {
                        write_or_queue(conn, dst, n);
                        add_relaxed(w->ws_messages_out, 1);
                    }
                }
                if (CHTTP_UNLIKELY(reply.capacity() > 65536)) {
                    std::string{}.swap(reply);
                }
            }
            return true;
        };

        if (frame.opcode == ws::Opcode::Close) {
            std::uint8_t close_frame[4];
            std::size_t n = ws::encode_frame(close_frame, sizeof(close_frame), ws::Opcode::Close, nullptr, 0);
            write_or_queue(conn, close_frame, n);
            conn->state = ConnState::Closing;
            break;
        } else if (frame.opcode == ws::Opcode::Ping) {
            std::uint8_t pong_buf[132];
            std::size_t n = ws::encode_frame(pong_buf, sizeof(pong_buf), ws::Opcode::Pong,
                                             frame.payload, frame.payload_len < 125 ? frame.payload_len : 125);
            write_or_queue(conn, pong_buf, n);
        } else if (frame.opcode == ws::Opcode::Pong) {
            conn->ws_awaiting_pong = false;
        } else if (frame.opcode == ws::Opcode::Continuation) {
            if (CHTTP_UNLIKELY(conn->ws_frag == nullptr ||
                               conn->ws_frag->size() > cfg_.max_body_size ||
                               frame.payload_len > cfg_.max_body_size - conn->ws_frag->size())) {
                conn->state = ConnState::Closing;
                break;
            }
            conn->ws_frag->append(reinterpret_cast<const char*>(frame.payload), frame.payload_len);
            if (frame.fin) {
                const ws::Opcode msg_op = conn->ws_frag_opcode;
                std::string* frag = conn->ws_frag;
                conn->ws_frag = nullptr;
                const bool ok = deliver(msg_op, *frag);
                delete frag;
                if (CHTTP_UNLIKELY(!ok)) break;
            }
        } else if (frame.opcode == ws::Opcode::Text || frame.opcode == ws::Opcode::Binary) {
            if (CHTTP_UNLIKELY(conn->ws_frag != nullptr)) {
                // New data frame while a fragmented message is incomplete.
                conn->state = ConnState::Closing;
                break;
            }
            if (!frame.fin) {
                if (CHTTP_UNLIKELY(frame.payload_len > cfg_.max_body_size)) {
                    conn->state = ConnState::Closing;
                    break;
                }
                conn->ws_frag = new (std::nothrow) std::string(frame.as_text());
                if (CHTTP_UNLIKELY(conn->ws_frag == nullptr)) {
                    conn->state = ConnState::Closing;
                    break;
                }
                conn->ws_frag_opcode = frame.opcode;
            } else if (CHTTP_UNLIKELY(!deliver(frame.opcode, frame.as_text()))) {
                break;
            }
        }
        offset += consumed;
    }

    if (CHTTP_UNLIKELY(conn->partial_rx != nullptr)) {
        delete conn->partial_rx;
        conn->partial_rx = nullptr;
    }
}

void HttpServer::close_conn(Connection* conn) noexcept {
    if (!conn) return;
    Worker* w = conn->worker;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    if (w->uring_mode) {
        if (conn->uring_deferred) return; // release happens at last CQE
        if (conn->uring_in_wait && w->uring) {
            auto& wr = w->uring->wait_recv;
            for (std::size_t i = w->uring->wait_head; i < wr.size(); ++i) {
                if (wr[i] == conn) { wr[i] = nullptr; break; }
            }
            conn->uring_in_wait = false;
        }
        if (conn->uring_ops > 0) {
            conn->uring_deferred = true;
            w->deferred.push_back(conn);
            w->ws_hub.unsubscribe_all(conn);
            if (conn->idle_timer) { w->loop.timers().cancel(conn->idle_timer); conn->idle_timer = nullptr; }
            if (conn->ws_ping_timer) { w->loop.timers().cancel(conn->ws_ping_timer); conn->ws_ping_timer = nullptr; }
            conn->ws_awaiting_pong = false;
            ::shutdown(conn->sock.native_handle(), SHUT_RDWR);
            conn->state = ConnState::Closing;
            return;
        }
    }
#endif
    w->ws_hub.unsubscribe_all(conn);
    if (conn->idle_timer) {
        w->loop.timers().cancel(conn->idle_timer);
        conn->idle_timer = nullptr;
    }
    if (conn->ws_ping_timer) {
        w->loop.timers().cancel(conn->ws_ping_timer);
        conn->ws_ping_timer = nullptr;
    }
    conn->ws_awaiting_pong = false;
    w->loop.remove(conn->sock.native_handle());
    conn->sock.close();
    w->conn_pool.release(conn);
    w->active_conns.store(w->active_conns.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
}

#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)

// ============================================================================
// io_uring backend: batched receives AND sends across connections with ONE
// io_uring_enter per batch (vs ~2 syscalls/req under epoll).
// TLS and oversized writes fall back cleanly to synchronous send while
// keeping strict TCP byte ordering. Any setup failure falls back to epoll.
// ============================================================================

bool HttpServer::init_uring(Worker* w) noexcept {
    static_assert(alignof(Connection) >= 8, "io_uring user_data uses low 3 tag bits");
    if (w->uring) return w->uring_mode;
    auto u = std::make_unique<UringState>();
    if (::io_uring_queue_init(1024, &u->ring, 0) != 0 &&
        ::io_uring_queue_init(512, &u->ring, 0) != 0) {
        return false;
    }
    u->slices = static_cast<std::uint8_t*>(
        aligned_alloc_bytes(static_cast<std::size_t>(UringState::kSliceCount) * UringState::kSliceSize, kCacheLineSize));
    u->tx_slices = static_cast<std::uint8_t*>(
        aligned_alloc_bytes(static_cast<std::size_t>(UringState::kTxSliceCount) * UringState::kTxSliceSize, kCacheLineSize));
    if (!u->slices || !u->tx_slices) {
        ::io_uring_queue_exit(&u->ring);
        if (u->slices) { aligned_free_bytes(u->slices); u->slices = nullptr; }
        if (u->tx_slices) { aligned_free_bytes(u->tx_slices); u->tx_slices = nullptr; }
        return false;
    }
    for (int i = UringState::kSliceCount - 1; i >= 0; --i) u->free_slices[u->free_count++] = i;
    for (int i = UringState::kTxSliceCount - 1; i >= 0; --i) u->free_tx[u->free_tx_count++] = i;
    u->initialized = true;
    w->uring = std::move(u);
    w->uring_mode = true;
    return true;
}

bool HttpServer::uring_submit_send(Worker* w, Connection* conn, const void* data, std::size_t len) noexcept {
    UringState& u = *w->uring;
    if (CHTTP_UNLIKELY(u.free_tx_count == 0)) return false;
    io_uring_sqe* sqe = ::io_uring_get_sqe(&u.ring);
    if (CHTTP_UNLIKELY(!sqe)) return false;
    const int slot = u.free_tx[--u.free_tx_count];
    std::uint8_t* dst = u.tx_slices + static_cast<std::size_t>(slot) * UringState::kTxSliceSize;
    std::memcpy(dst, data, len);
    u.tx_ops[slot] = UringState::TxOp{conn, 0, len};
    ::io_uring_prep_send(sqe, conn->sock.native_handle(), dst, len, MSG_NOSIGNAL);
    // slot+1: slot 0 would encode ud==2, colliding with the timeout sentinel.
    ::io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(((static_cast<std::uintptr_t>(slot) + 1) << 3) | 2u));
    conn->uring_send_pending = true;
    ++conn->uring_ops;
    return true;
}

void HttpServer::maybe_release_deferred(Worker* w, Connection* conn) noexcept {
    if (!conn->uring_deferred || conn->uring_ops != 0) return;
    conn->uring_deferred = false;
    auto& vec = w->deferred;
    for (std::size_t i = 0; i < vec.size(); ++i) {
        if (vec[i] == conn) { vec[i] = vec.back(); vec.pop_back(); break; }
    }
    w->conn_pool.release(conn);
    w->active_conns.store(w->active_conns.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
}

void HttpServer::uring_submit_recv(Worker* w, Connection* conn) noexcept {
    if (conn->uring_deferred || conn->state == ConnState::Closing ||
        conn->uring_slice >= 0 || conn->uring_in_wait) return;
    UringState& u = *w->uring;
    if (u.free_count == 0) {
        conn->uring_in_wait = true;
        u.wait_recv.push_back(conn);
        return;
    }
    io_uring_sqe* sqe = ::io_uring_get_sqe(&u.ring);
    if (!sqe) {
        ::io_uring_submit(&u.ring);
        sqe = ::io_uring_get_sqe(&u.ring);
        if (!sqe) {
            conn->uring_in_wait = true;
            u.wait_recv.push_back(conn);
            return;
        }
    }
    const int slice = u.free_slices[--u.free_count];
    conn->uring_slice = slice;
    ::io_uring_prep_recv(sqe, conn->sock.native_handle(),
                         u.slices + static_cast<std::size_t>(slice) * UringState::kSliceSize,
                         UringState::kSliceSize, 0);
    ::io_uring_sqe_set_data(sqe, conn);
    ++conn->uring_ops;
}

void HttpServer::uring_submit_poll(Worker* w, Connection* conn) noexcept {
    UringState& u = *w->uring;
    io_uring_sqe* sqe = ::io_uring_get_sqe(&u.ring);
    if (!sqe) {
        ::io_uring_submit(&u.ring);
        sqe = ::io_uring_get_sqe(&u.ring);
        if (!sqe) return;
    }
    ::io_uring_prep_poll_add(sqe, conn->sock.native_handle(), POLLOUT);
    ::io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(conn) | 1u));
    conn->uring_poll_pending = true;
    ++conn->uring_ops;
}

void HttpServer::uring_loop(Worker* w) noexcept {
    UringState& u = *w->uring;
    io_uring& ring = u.ring;

    auto recycle_slice = [&u](Connection* conn) noexcept {
        if (conn->uring_slice >= 0) {
            u.free_slices[u.free_count++] = conn->uring_slice;
            conn->uring_slice = -1;
        }
    };
    auto submit_accept = [&]() noexcept {
        if (u.accept_pending) return;
        TcpSocket& ls = w->listen_sock.valid() ? w->listen_sock : listen_sock_;
        if (!ls.valid()) return;
        io_uring_sqe* sqe = ::io_uring_get_sqe(&ring);
        if (!sqe) { ::io_uring_submit(&ring); sqe = ::io_uring_get_sqe(&ring); if (!sqe) return; }
        ::io_uring_prep_accept(sqe, ls.native_handle(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        ::io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(static_cast<std::uintptr_t>(1)));
        u.accept_pending = true;
    };
    auto submit_timeout = [&]() noexcept {
        if (u.timeout_pending) return;
        io_uring_sqe* sqe = ::io_uring_get_sqe(&ring);
        if (!sqe) { ::io_uring_submit(&ring); sqe = ::io_uring_get_sqe(&ring); if (!sqe) return; }
        ::io_uring_prep_timeout(sqe, &u.timeout_ts, 0, 0);
        ::io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(static_cast<std::uintptr_t>(2)));
        u.timeout_pending = true;
    };
    auto enqueue_wait_recv = [&u](Connection* c) noexcept {
        if (!c->uring_in_wait && !c->uring_deferred && c->state != ConnState::Closing) {
            c->uring_in_wait = true;
            u.wait_recv.push_back(c);
        }
    };
    auto drain_wait_recv = [&]() noexcept {
        while (u.wait_head < u.wait_recv.size() && u.free_count > 0) {
            Connection* c = u.wait_recv[u.wait_head++];
            if (!c) continue; // removed by close_conn()
            c->uring_in_wait = false;
            if (c->uring_deferred || c->state == ConnState::Closing) {
                maybe_release_deferred(w, c);
                continue;
            }
            uring_submit_recv(w, c);
        }
        if (u.wait_head >= u.wait_recv.size()) {
            u.wait_recv.clear();
            u.wait_head = 0;
        }
    };

    auto can_close_now = [](Connection* c) noexcept {
        return !c->uring_send_pending && (!c->pending_tx || c->pending_tx->empty());
    };
    bool had_events = false;
    while (running_.load(std::memory_order_acquire)) {
        submit_accept();
        submit_timeout();
        drain_wait_recv();

        struct io_uring_cqe* cqe = nullptr;
        if (!had_events && ::io_uring_sq_ready(&ring) > 0) {
            // Submit queued ops AND wait in one single io_uring_enter syscall.
            if (::io_uring_submit_and_wait(&ring, 1) < 0) continue;
            if (::io_uring_peek_cqe(&ring, &cqe) != 0) continue;
        } else {
            // Always flush queued sends/recvs before peeking or spinning.
            ::io_uring_submit(&ring);
            int rc = ::io_uring_peek_cqe(&ring, &cqe);
            if (rc != 0) {
                if (had_events && cfg_.epoll_spin_iters > 0) {
                    for (int s = 0; s < cfg_.epoll_spin_iters; ++s) {
                        if (::io_uring_peek_cqe(&ring, &cqe) == 0) break;
                        ::sched_yield();
                    }
                }
                if (!cqe && ::io_uring_wait_cqe_nr(&ring, &cqe, 1) != 0) continue;
            }
        }

        int data_cqes = 0;
        while (cqe != nullptr) {
            void* ud = ::io_uring_cqe_get_data(cqe);
            const auto ud_val = reinterpret_cast<std::uintptr_t>(ud);
            const int res = cqe->res;
            if (ud_val == 1u) {
                u.accept_pending = false;
                if (res >= 0) {
                    bool exhausted = false;
                    Connection* conn = setup_accepted(w, TcpSocket(res), exhausted);
                    if (conn) {
                        arm_idle_timer(w, conn);
                        uring_submit_recv(w, conn);
                    }
                    // Drain any additional queued accepts in this same wakeup.
                    if (!exhausted) {
                        TcpSocket& ls = w->listen_sock.valid() ? w->listen_sock : listen_sock_;
                        for (;;) {
                            TcpSocket extra = ls.accept_one();
                            if (!extra.valid()) break;
                            bool ex2 = false;
                            Connection* c2 = setup_accepted(w, std::move(extra), ex2);
                            if (!c2) { if (ex2) break; continue; }
                            arm_idle_timer(w, c2);
                            uring_submit_recv(w, c2);
                        }
                    }
                }
            } else if (ud_val == 2u) {
                u.timeout_pending = false;
            } else if ((ud_val & 7u) == 2u && (ud_val >> 3) >= 1 &&
                       (ud_val >> 3) <= static_cast<std::uintptr_t>(UringState::kTxSliceCount)) {
                // Batched IORING_OP_SEND completion (slot encoded as slot+1).
                const int slot = static_cast<int>(ud_val >> 3) - 1;
                UringState::TxOp& op = u.tx_ops[slot];
                Connection* conn = op.conn;
                --conn->uring_ops;
                conn->uring_send_pending = false;
                if (conn->uring_deferred) {
                    op.conn = nullptr;
                    u.free_tx[u.free_tx_count++] = slot;
                    maybe_release_deferred(w, conn);
                } else if (res > 0) {
                    add_relaxed(w->total_bytes_out, static_cast<std::uint64_t>(res));
                    const std::size_t nsent = static_cast<std::size_t>(res);
                    if (CHTTP_UNLIKELY(nsent < op.len)) {
                        // Partial send: re-submit the remaining bytes from the same slice.
                        op.off += nsent;
                        op.len -= nsent;
                        io_uring_sqe* sqe = ::io_uring_get_sqe(&ring);
                        if (sqe) {
                            std::uint8_t* ptr = u.tx_slices +
                                static_cast<std::size_t>(slot) * UringState::kTxSliceSize + op.off;
                            ::io_uring_prep_send(sqe, conn->sock.native_handle(), ptr, op.len, MSG_NOSIGNAL);
                            ::io_uring_sqe_set_data(sqe, ud);
                            conn->uring_send_pending = true;
                            ++conn->uring_ops;
                        } else {
                            // Fallback: prepend unsent tail to pending_tx and arm POLLOUT.
                            const char* ptr = reinterpret_cast<const char*>(
                                u.tx_slices + static_cast<std::size_t>(slot) * UringState::kTxSliceSize + op.off);
                            if (!conn->pending_tx) conn->pending_tx = new (std::nothrow) std::string(ptr, op.len);
                            else conn->pending_tx->insert(conn->tx_offset, ptr, op.len);
                            op.conn = nullptr;
                            u.free_tx[u.free_tx_count++] = slot;
                            if (CHTTP_UNLIKELY(!conn->pending_tx)) { conn->state = ConnState::Closing; close_conn(conn); }
                            else conn_want_write(conn);
                        }
                    } else {
                        op.conn = nullptr;
                        u.free_tx[u.free_tx_count++] = slot;
                        if (CHTTP_UNLIKELY(conn->pending_tx && !conn->pending_tx->empty())) {
                            flush_pending(conn);
                        }
                        if (conn->state == ConnState::Closing && can_close_now(conn)) {
                            close_conn(conn);
                        }
                    }
                } else if (res == -EAGAIN) {
                    const char* ptr = reinterpret_cast<const char*>(
                        u.tx_slices + static_cast<std::size_t>(slot) * UringState::kTxSliceSize + op.off);
                    if (!conn->pending_tx) conn->pending_tx = new (std::nothrow) std::string(ptr, op.len);
                    else conn->pending_tx->insert(conn->tx_offset, ptr, op.len);
                    op.conn = nullptr;
                    u.free_tx[u.free_tx_count++] = slot;
                    if (CHTTP_UNLIKELY(!conn->pending_tx)) { conn->state = ConnState::Closing; close_conn(conn); }
                    else conn_want_write(conn);
                } else {
                    op.conn = nullptr;
                    u.free_tx[u.free_tx_count++] = slot;
                    conn->state = ConnState::Closing;
                    close_conn(conn);
                }
            } else if ((ud_val & 7u) == 1u) {
                Connection* conn = reinterpret_cast<Connection*>(ud_val & ~static_cast<std::uintptr_t>(7));
                --conn->uring_ops;
                conn->uring_poll_pending = false;
                if (conn->uring_deferred) maybe_release_deferred(w, conn);
                else {
                    flush_pending(conn);
                    if (conn->state == ConnState::Closing && can_close_now(conn)) close_conn(conn);
                }
            } else {
                Connection* conn = static_cast<Connection*>(ud);
                --conn->uring_ops;
                ++data_cqes;
                if (conn->uring_deferred) {
                    recycle_slice(conn);
                    maybe_release_deferred(w, conn);
                } else if (res > 0) {
                    add_relaxed(w->total_bytes_in, static_cast<std::uint64_t>(res));
                    if (cfg_.idle_timeout_ms > 0 && w->now_ms >= conn->last_active_ms &&
                        w->now_ms - conn->last_active_ms >= 1000) {
                        conn->last_active_ms = w->now_ms;
                        if (conn->idle_timer) w->loop.timers().cancel(conn->idle_timer);
                        conn->idle_timer = w->loop.timers().schedule(
                            cfg_.idle_timeout_ms, &HttpServer::on_idle_timeout, conn, w->now_ms);
                    }
                    std::uint8_t* data = u.slices +
                        static_cast<std::size_t>(conn->uring_slice) * UringState::kSliceSize;
                    bool closing = false;
                    if (conn->tls != nullptr) {
                        closing = feed_tls(conn, data, static_cast<std::size_t>(res));
                    } else {
                        process_read_data(conn, data, static_cast<std::size_t>(res));
                    }
                    recycle_slice(conn);
                    if (closing || conn->state == ConnState::Closing) {
                        conn->state = ConnState::Closing;
                        if (can_close_now(conn)) close_conn(conn);
                        else if (!conn->uring_send_pending) conn_want_write(conn);
                    } else if (u.wait_head < u.wait_recv.size()) {
                        // Fair FIFO: do not starve queued connections behind active ones.
                        enqueue_wait_recv(conn);
                    } else {
                        uring_submit_recv(w, conn);
                    }
                } else if (res == 0 || res == -ECONNRESET) {
                    recycle_slice(conn);
                    conn->state = ConnState::Closing;
                    if (can_close_now(conn)) close_conn(conn);
                    else if (!conn->uring_send_pending) conn_want_write(conn);
                } else {
                    recycle_slice(conn);
                    if (res == -EAGAIN && conn->state != ConnState::Closing) {
                        enqueue_wait_recv(conn);
                    } else {
                        conn->state = ConnState::Closing;
                        if (can_close_now(conn)) close_conn(conn);
                        else if (!conn->uring_send_pending) conn_want_write(conn);
                    }
                }
            }
            ::io_uring_cqe_seen(&ring, cqe);
            cqe = nullptr;
            if (::io_uring_peek_cqe(&ring, &cqe) != 0) cqe = nullptr;
        }

        had_events = data_cqes > 0;
        if (data_cqes <= 0 || (++w->poll_tick & 63u) == 0) {
            w->now_ms = steady_now_ms();
            if (CHTTP_UNLIKELY(w->now_ms - w->last_date_ms >= 1000)) {
                w->last_date_ms = w->now_ms;
                DateCache::refresh();
            }
        }
        w->loop.timers().tick(w->now_ms);
    }

    ::io_uring_queue_exit(&ring);
    u.initialized = false;
    w->uring_mode = false;
}

#endif // defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)

} // namespace chttp
