#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif
#include "chttp/http/http_server.hpp"

#include <cstring>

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

bool HttpServer::run() noexcept {
    if (!listen_sock_.valid() && !bind()) return false;
    running_.store(true, std::memory_order_release);

    // Spawn secondary workers if threads > 1
    for (std::size_t i = 1; i < workers_.size(); ++i) {
        Worker* w = workers_[i].get();
        w->thread = std::thread([this, w]() {
            if (cfg_.pin_threads) pin_current_thread_to_core(w->id);
            chttp_socket_t lfd = listen_sock_.native_handle();
#if defined(CHTTP_PLATFORM_LINUX)
            if (cfg_.threads > 1 && bound_port_ > 0) {
                w->listen_sock = TcpSocket::listen_tcp(cfg_.host, bound_port_, cfg_.backlog, true);
                if (w->listen_sock.valid()) lfd = w->listen_sock.native_handle();
            }
#endif
            w->loop.add(lfd, kEvRead, &HttpServer::on_accept_ev, w);
            serve_worker(w);
            w->loop.remove(lfd);
            w->listen_sock.close();
        });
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
        Worker* w = wp.get();
        w->thread = std::thread([this, w]() {
            if (cfg_.pin_threads) pin_current_thread_to_core(w->id);
            chttp_socket_t lfd = listen_sock_.native_handle();
#if defined(CHTTP_PLATFORM_LINUX)
            if (w->id > 0 && cfg_.threads > 1 && bound_port_ > 0) {
                w->listen_sock = TcpSocket::listen_tcp(cfg_.host, bound_port_, cfg_.backlog, true);
                if (w->listen_sock.valid()) lfd = w->listen_sock.native_handle();
            }
#endif
            w->loop.add(lfd, kEvRead, &HttpServer::on_accept_ev, w);
            serve_worker(w);
            w->loop.remove(lfd);
            w->listen_sock.close();
        });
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
        s.total_requests  += wp->total_requests;
        s.total_bytes_in  += wp->total_bytes_in;
        s.total_bytes_out += wp->total_bytes_out;
        s.active_conns    += wp->conn_pool.active();
        s.pool_bytes      += wp->conn_pool.bytes_reserved();
        s.ws_messages_in  += wp->ws_messages_in;
        s.ws_messages_out += wp->ws_messages_out;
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
        srv->cfg_.ws_ping_interval_ms, &HttpServer::on_ws_ping_timeout, conn, steady_now_ms());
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
    conn->sock   = std::move(client);
    conn->worker = w;
    if (tls_enabled_) {
        conn->tls = new (std::nothrow) TlsSession(tls_ctx_);
        if (!conn->tls || !conn->tls->valid()) {
            w->conn_pool.release(conn);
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
            continue;
        }
        arm_idle_timer(w, conn);
    }
}

void HttpServer::serve_worker(Worker* w) noexcept {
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
                    ++w->total_requests;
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
    for (;;) {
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
            drain_tls_tx(conn);
            break;
        } else {
            closed = true;
            break;
        }
    }
    return closed;
}

void HttpServer::drain_tls_tx(Connection* conn) noexcept {
    if (!conn->tls) return;
    std::uint8_t enc_buf[16384];
    for (;;) {
        const std::size_t n = conn->tls->drain_encrypted(enc_buf, sizeof(enc_buf));
        if (n == 0) break;
        if (!write_raw_or_queue(conn, enc_buf, n)) break;
    }
}

bool HttpServer::write_raw_or_queue(Connection* conn, const void* data, std::size_t len) noexcept {
    if (len == 0) return true;
    Worker* w = conn->worker;

    // If there is already queued backpressure data, append to pending_tx
    if (CHTTP_UNLIKELY(conn->pending_tx != nullptr && !conn->pending_tx->empty())) {
        if (CHTTP_UNLIKELY(conn->pending_tx->size() - conn->tx_offset + len > cfg_.max_pending_tx)) {
            conn->state = ConnState::Closing;
            return false;
        }
        conn->pending_tx->append(static_cast<const char*>(data), len);
        return true;
    }

    // Fast path: direct non-blocking send with ZERO allocation!
    const auto* ptr = static_cast<const std::uint8_t*>(data);
    std::size_t sent_total = 0;
    while (sent_total < len) {
        std::size_t nsent = 0;
        IoResult r = conn->sock.send_some(ptr + sent_total, len - sent_total, nsent);
        if (r == IoResult::Ok) {
            sent_total += nsent;
            w->total_bytes_out += nsent;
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
            drain_tls_tx(conn);
            if (st == TlsStatus::Ok) {
                off += nw;
            } else if (st == TlsStatus::WantWrite) {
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
    Worker* w = conn->worker;
    const auto* base = reinterpret_cast<const std::uint8_t*>(conn->pending_tx->data());
    const std::size_t total = conn->pending_tx->size();

    while (conn->tx_offset < total) {
        std::size_t nsent = 0;
        IoResult r = conn->sock.send_some(base + conn->tx_offset, total - conn->tx_offset, nsent);
        if (r == IoResult::Ok) {
            conn->tx_offset += static_cast<std::uint32_t>(nsent);
            w->total_bytes_out += nsent;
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
                w->total_bytes_in += nread;

                // Coalesce idle-timer updates to at most once per second (ZERO hot-path overhead!)
                if (cfg_.idle_timeout_ms > 0 && w->now_ms - conn->last_active_ms >= 1000) {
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
            // Save incomplete tail ON DEMAND only for split TCP packets
            if (CHTTP_UNLIKELY(view.size() > cfg_.max_body_size + cfg_.max_header_size)) {
                char err_buf[256];
                Http1Builder b(err_buf, sizeof(err_buf));
                auto resp_sv = b.build_response(413, "text/plain", "Payload Too Large", false);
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
        if (req.is_websocket && !ws_path_.empty() && req.path == ws_path_) {
            std::string_view key = req.get_header("Sec-WebSocket-Key");
            if (!key.empty()) {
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
                            cfg_.ws_ping_interval_ms, &HttpServer::on_ws_ping_timeout, conn, steady_now_ms());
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

        // Route & invoke handler with O(1) arena reset. Static routes (<=16 B
        // paths) hit the per-worker word-key cache: the two 8-byte loads cover
        // the whole path (a Complete parse guarantees >=15 B of trailing
        // " HTTP/1.x\r\n..." bytes in-buffer, and the guard re-checks bounds).
        // Only param-less matches are cached, so skipping match() is exact.
        w->arena.reset();
        resp.reset();
        const RouteEntry* entry = nullptr;
        if (CHTTP_LIKELY(req.path.size() <= 16 && req.path.data() + 16 <= buf_end)) {
            std::uint64_t lo = 0, hi = 0;
            std::memcpy(&lo, req.path.data(), 8);
            if (req.path.size() > 8) std::memcpy(&hi, req.path.data() + 8, 8);
            auto& slot = w->route_cache[(lo ^ (lo >> 32) ^ req.path.size()) & 3];
            if (CHTTP_LIKELY(slot.valid && slot.method == req.method && slot.len == req.path.size() &&
                             slot.lo == lo && slot.hi == hi)) {
                entry = slot.entry;
            } else {
                entry = router_.match_entry(req.method, req.path, req.params);
                if (entry != nullptr && req.params.empty()) {
                    slot.lo = lo; slot.hi = hi; slot.len = req.path.size();
                    slot.entry = entry; slot.method = req.method; slot.valid = true;
                }
            }
        } else {
            entry = router_.match_entry(req.method, req.path, req.params);
        }
        // Middleware chain + handler (raw pointer fast path) or 404.
        router_.dispatch(entry, req, resp);

        // HEAD: Content-Length announces the would-be body size, no body sent.
        const bool head_request = req.method == HttpMethod::HEAD;
        const std::string_view full_body = resp.body();
        const std::string_view body = head_request ? std::string_view{} : full_body;
        const std::optional<std::size_t> cl_override =
            resp.content_length_override.has_value()
                ? resp.content_length_override
                : (head_request ? std::optional<std::size_t>(full_body.size()) : std::nullopt);
        bool built_fast = false;

        // Template fast path: 200 + known content-type + no extra headers.
        // Header prefix/suffix (incl. the 1-second-cached Date line) are
        // rebuilt at most once per second; per request it is one prefix
        // memcpy + digit stores + small suffix/body copies into the cork.
        if (CHTTP_LIKELY(resp.status_code == 200 && resp.extra_headers.empty() &&
                         !head_request && !cl_override.has_value())) {
            const int kind = ct_eq(resp.content_type, "text/plain; charset=utf-8") ? 0
                           : ct_eq(resp.content_type, "application/json")        ? 1 : -1;
            if (kind >= 0) {
                if (kind != w->tmpl_kind || w->tmpl_keep_alive != req.keep_alive ||
                    w->now_ms - w->tmpl_built_ms >= 1000) {
                    Http1Builder tb(w->tmpl_prefix, sizeof(w->tmpl_prefix));
                    tb.write_raw("HTTP/1.1 200 OK\r\n", 17);
                    if (cfg_.send_date_header) tb.write_raw(DateCache::header_line());
                    tb.write_raw("Content-Type: ", 14);
                    tb.write_raw(resp.content_type);
                    tb.write_raw("\r\nContent-Length: ", 18);
                    w->tmpl_prefix_len   = tb.size();
                    w->tmpl_suffix_len   = req.keep_alive ? 4 : 23;
                    if (req.keep_alive) {
                        std::memcpy(w->tmpl_suffix, "\r\n\r\n", 4);
                    } else {
                        std::memcpy(w->tmpl_suffix, "\r\nConnection: close\r\n\r\n", 23);
                    }
                    w->tmpl_kind       = kind;
                    w->tmpl_keep_alive = req.keep_alive;
                    w->tmpl_built_ms   = w->now_ms;
                }
                char numbuf[24];
                std::size_t numlen = 0;
                if (body.size() < 10) {
                    numbuf[0] = static_cast<char>('0' + body.size());
                    numlen = 1;
                } else if (body.size() < 100) {
                    numbuf[0] = static_cast<char>('0' + body.size() / 10);
                    numbuf[1] = static_cast<char>('0' + body.size() % 10);
                    numlen = 2;
                } else {
                    const auto [p, ec] = std::to_chars(numbuf, numbuf + sizeof(numbuf), body.size());
                    numlen = static_cast<std::size_t>(p - numbuf);
                    (void)ec;
                }
                const std::size_t est = w->tmpl_prefix_len + numlen + w->tmpl_suffix_len + body.size();
                if (cork_pos + est <= cork_cap) {
                    char* dst = w->send_buf.data() + cork_pos;
                    copy_words(dst, w->tmpl_prefix, w->tmpl_prefix_len);
                    dst += w->tmpl_prefix_len;
                    copy_bytes(dst, numbuf, numlen);
                    dst += numlen;
                    copy_bytes(dst, w->tmpl_suffix, w->tmpl_suffix_len);
                    dst += w->tmpl_suffix_len;
                    if (body.size() <= 64) {
                        copy_bytes(dst, body.data(), body.size());
                    } else {
                        std::memcpy(dst, body.data(), body.size());
                    }
                    cork_pos += est;
                    built_fast = true;
                }
            }
        }

        const std::size_t est_size = body.size() + 256 + resp.extra_headers.size() * 64;

        if (built_fast) {
            // Response already corked via the template fast path above.
        } else if (CHTTP_LIKELY(cork_pos + est_size <= cork_cap)) {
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
            char* out_ptr = w->arena.alloc_chars(est_size);
            Http1Builder builder(out_ptr, est_size);
            auto wire = builder.build_response(
                resp.status_code, resp.content_type, body,
                req.keep_alive, resp.extra_headers.data(), resp.extra_headers.size(),
                cl_override, cfg_.send_date_header);
            if (!wire.empty()) write_or_queue(conn, wire.data(), wire.size());
        }

        offset += consumed;
        ++w->total_requests;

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

        ++w->ws_messages_in;

        // Deliver one complete (possibly reassembled) data message.
        auto deliver = [&](ws::Opcode op, std::string_view payload) -> bool {
            if (cfg_.validate_ws_utf8 && op == ws::Opcode::Text &&
                CHTTP_UNLIKELY(!ws::validate_utf8(payload))) {
                conn->state = ConnState::Closing;
                return false;
            }
            if (ws_handler_) {
                std::string reply;
                ws::Opcode reply_op = op;
                ws_handler_(op, payload, reply, reply_op);
                if (!reply.empty()) {
                    const std::size_t need = reply.size() + 16;
                    // Heap buffer for oversized replies: the per-worker arena
                    // is only reset between HTTP requests, so WS connections
                    // would leak overflow blocks if replies allocated from it.
                    // write_or_queue copies queued bytes, so `encoded` may die
                    // at scope exit.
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
                        ++w->ws_messages_out;
                    }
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
            // RFC 6455 §5.4: continuation frames are only valid inside a
            // fragmented message started by a Text/Binary frame with FIN=0.
            if (CHTTP_UNLIKELY(conn->ws_frag == nullptr ||
                               conn->ws_frag->size() + frame.payload_len > cfg_.max_body_size)) {
                conn->state = ConnState::Closing;
                break;
            }
            conn->ws_frag->append(reinterpret_cast<const char*>(frame.payload), frame.payload_len);
            if (frame.fin) {
                const ws::Opcode msg_op = conn->ws_frag_opcode;
                std::string complete = std::move(*conn->ws_frag);
                delete conn->ws_frag;
                conn->ws_frag = nullptr;
                if (CHTTP_UNLIKELY(!deliver(msg_op, complete))) break;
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
        if (conn->uring_ops > 0) {
            // SQEs still reference this slot: defer pool release until the
            // last completion is reaped (maybe_release_deferred).
            conn->uring_deferred = true;
            w->deferred.push_back(conn);
            w->ws_hub.unsubscribe_all(conn);
            if (conn->idle_timer) { w->loop.timers().cancel(conn->idle_timer); conn->idle_timer = nullptr; }
            if (conn->ws_ping_timer) { w->loop.timers().cancel(conn->ws_ping_timer); conn->ws_ping_timer = nullptr; }
            conn->ws_awaiting_pong = false;
            // shutdown() (not close()): pending SQEs hold a file reference, so
            // close() would delay FIN until they complete — possibly never.
            // shutdown sends FIN now and wakes the pending recv/poll with EOF.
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
}

#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)

// ============================================================================
// io_uring backend: batched receives across connections with ONE
// io_uring_enter per batch (vs one recv syscall per connection under epoll).
// Sends stay on the existing synchronous write path; write-readiness waits
// use IORING_OP_POLL_ADD. Any setup failure falls back to the epoll loop.
// ============================================================================

bool HttpServer::init_uring(Worker* w) noexcept {
    if (w->uring) return w->uring_mode;
    auto u = std::make_unique<UringState>();
    if (::io_uring_queue_init(512, &u->ring, 0) != 0) return false;
    u->slices = static_cast<std::uint8_t*>(
        aligned_alloc_bytes(static_cast<std::size_t>(UringState::kSliceCount) * UringState::kSliceSize, kCacheLineSize));
    if (!u->slices) {
        ::io_uring_queue_exit(&u->ring);
        return false;
    }
    for (int i = UringState::kSliceCount - 1; i >= 0; --i) u->free_slices[u->free_count++] = i;
    u->initialized = true;
    w->uring = std::move(u);
    w->uring_mode = true;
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
}

void HttpServer::uring_submit_recv(Worker* w, Connection* conn) noexcept {
    if (conn->uring_deferred || conn->state == ConnState::Closing || conn->uring_slice >= 0) return;
    UringState& u = *w->uring;
    if (u.free_count == 0) {
        u.wait_recv.push_back(conn);
        return;
    }
    io_uring_sqe* sqe = ::io_uring_get_sqe(&u.ring);
    if (!sqe) {
        ::io_uring_submit(&u.ring);
        sqe = ::io_uring_get_sqe(&u.ring);
        if (!sqe) { u.wait_recv.push_back(conn); return; }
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
    auto drain_wait_recv = [&]() noexcept {
        while (!u.wait_recv.empty() && u.free_count > 0) {
            Connection* c = u.wait_recv.back();
            u.wait_recv.pop_back();
            if (c->uring_deferred || c->state == ConnState::Closing) {
                maybe_release_deferred(w, c);
                continue;
            }
            uring_submit_recv(w, c);
        }
    };

    bool had_events = false;
    while (running_.load(std::memory_order_acquire)) {
        submit_accept();
        submit_timeout();
        drain_wait_recv();
        ::io_uring_submit(&ring);

        struct io_uring_cqe* cqe = nullptr;
        int rc = ::io_uring_peek_cqe(&ring, &cqe);
        if (rc != 0) {
            if (had_events) {
                for (int s = 0; s < 32; ++s) {
                    if (::io_uring_peek_cqe(&ring, &cqe) == 0) break;
                    ::sched_yield();
                }
            }
            if (!cqe && ::io_uring_wait_cqe_nr(&ring, &cqe, 1) != 0) continue;
        }

        int data_cqes = 0;
        while (cqe != nullptr) {
            void* ud = ::io_uring_cqe_get_data(cqe);
            const int res = cqe->res;
            if (ud == reinterpret_cast<void*>(static_cast<std::uintptr_t>(1))) {
                u.accept_pending = false;
                if (res >= 0) {
                    bool exhausted = false;
                    Connection* conn = setup_accepted(w, TcpSocket(res), exhausted);
                    if (conn) {
                        arm_idle_timer(w, conn);
                        uring_submit_recv(w, conn);
                    }
                }
            } else if (ud == reinterpret_cast<void*>(static_cast<std::uintptr_t>(2))) {
                u.timeout_pending = false;
            } else if ((reinterpret_cast<std::uintptr_t>(ud) & 1u) != 0) {
                Connection* conn = reinterpret_cast<Connection*>(
                    reinterpret_cast<std::uintptr_t>(ud) & ~static_cast<std::uintptr_t>(1));
                --conn->uring_ops;
                conn->uring_poll_pending = false;
                if (conn->uring_deferred) maybe_release_deferred(w, conn);
                else flush_pending(conn);
            } else {
                Connection* conn = static_cast<Connection*>(ud);
                --conn->uring_ops;
                ++data_cqes;
                if (conn->uring_deferred) {
                    recycle_slice(conn);
                    maybe_release_deferred(w, conn);
                } else if (res > 0) {
                    w->total_bytes_in += static_cast<std::uint64_t>(res);
                    if (cfg_.idle_timeout_ms > 0 && w->now_ms - conn->last_active_ms >= 1000) {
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
                        if (!conn->pending_tx || conn->pending_tx->empty()) close_conn(conn);
                        else conn_want_write(conn);
                    } else {
                        uring_submit_recv(w, conn);
                    }
                } else if (res == 0 || res == -ECONNRESET) {
                    recycle_slice(conn);
                    conn->state = ConnState::Closing;
                    if (!conn->pending_tx || conn->pending_tx->empty()) close_conn(conn);
                    else conn_want_write(conn);
                } else {
                    recycle_slice(conn);
                    if (res == -EAGAIN && conn->state != ConnState::Closing) {
                        u.wait_recv.push_back(conn);
                    } else {
                        conn->state = ConnState::Closing;
                        if (!conn->pending_tx || conn->pending_tx->empty()) close_conn(conn);
                        else conn_want_write(conn);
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
    w->uring_mode = false;
}

#endif // defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)

} // namespace chttp
