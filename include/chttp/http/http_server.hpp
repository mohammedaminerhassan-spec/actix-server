#pragma once

#include "chttp/core/arena.hpp"
#include "chttp/core/config.hpp"
#include "chttp/core/date_cache.hpp"
#include "chttp/core/event_loop.hpp"
#include "chttp/core/pool.hpp"
#include "chttp/core/socket.hpp"
#include "chttp/http/http1_builder.hpp"
#include "chttp/http/http1_parser.hpp"
#include "chttp/http/http2_session.hpp"
#include "chttp/http/router.hpp"
#include "chttp/tls/tls_context.hpp"
#include "chttp/ws/websocket.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
  #include <liburing.h>
#endif

namespace chttp {

struct ServerConfig {
    std::string   host            = "127.0.0.1";
    std::uint16_t port            = 8080;
    std::size_t   threads         = 1;            // Thread-per-core worker count
    std::size_t   max_conns       = 16384;        // Fixed slab pool ceiling per worker
    std::size_t   recv_buf_size   = 65536;        // Shared per-worker recv buffer (64 KB)
    std::size_t   send_buf_size   = 65536;        // Shared per-worker cork/send buffer (64 KB)
    std::size_t   arena_size      = kDefaultArenaSize; // Shared per-worker request arena
    std::uint64_t idle_timeout_ms = 30000;
    std::size_t   max_body_size   = 1024 * 1024;  // 1 MB DoS guard
    std::size_t   max_header_size = 16 * 1024;    // 16 KB Slowloris guard
    std::size_t   max_pending_tx  = 4 * 1024 * 1024; // 4 MB backpressure cap
    int           backlog         = 4096;
    bool          validate_ws_utf8 = true;
    std::uint64_t ws_ping_interval_ms = 20000;       // Server WS ping keepalive (0 = off); no pong by next ping -> close
    bool          pin_threads      = false;          // Opt-in CPU pinning (best on isolated/dedicated hosts)
    bool          send_date_header = true;           // RFC 9110 Date header; disable for minimal wire (37 B/resp)
    int           epoll_spin_iters = 32;             // Spin-before-block budget on Linux epoll (0 = block immediately); 32 measured #1 plaintext in arena
    bool          use_io_uring     = false;          // Linux/liburing: batched-recv io_uring backend (opt-in; epoll default)
    int           busy_poll_us     = 50;             // Linux SO_BUSY_POLL budget per accepted conn (0 = off; epoll path only)
};

struct ServerStats {
    std::uint64_t total_requests   = 0;
    std::uint64_t total_bytes_in   = 0;
    std::uint64_t total_bytes_out  = 0;
    std::uint64_t active_conns     = 0;
    std::uint64_t pool_bytes       = 0;
    std::uint64_t ws_messages_in   = 0;
    std::uint64_t ws_messages_out  = 0;
    std::size_t   conn_struct_size = 0;
};

using WsMessageHandler = std::function<void(ws::Opcode opcode, std::string_view payload,
                                            std::string& reply_out, ws::Opcode& reply_opcode)>;

// ============================================================================
// Ultra-Low-RAM Thread-Per-Core HttpServer (uWebSockets-style Architecture)
// ----------------------------------------------------------------------------
// - SHARED per-worker recv buffer + send cork buffer + request arena!
// - ON-DEMAND pending send buffer (allocated ONLY on EAGAIN/WouldBlock).
// - Idle WebSocket connection footprint drops from ~40 KB -> ~128 bytes!
// - Zero std::atomic on the request hot path (plain per-worker counters).
// - Fixed ObjectPool<Connection> guarantees predictable constant memory.
// ============================================================================
class HttpServer {
public:
    explicit HttpServer(ServerConfig cfg = {}) noexcept;
    ~HttpServer() noexcept;

    HttpServer(const HttpServer&) = delete;
    HttpServer& operator=(const HttpServer&) = delete;

    Router& router() noexcept { return router_; }
    void on_websocket(std::string_view path, WsMessageHandler handler);

    // Optional TLS configuration (OpenSSL TLS 1.3 + ALPN)
    bool enable_tls(std::string_view cert_pem, std::string_view key_pem) noexcept;

    // Bind listening socket (useful when cfg.port == 0 for ephemeral tests)
    bool bind() noexcept;
    [[nodiscard]] std::uint16_t bound_port() const noexcept { return bound_port_; }

    // Blocking run on current thread (or spawns N workers if cfg.threads > 1)
    bool run() noexcept;
    bool start_async() noexcept;
    void stop() noexcept;

    [[nodiscard]] ServerStats stats() const noexcept;

private:
    enum class ConnState : std::uint8_t {
        TlsHandshake = 0,
        Http,
        Http2,
        WebSocket,
        Closing
    };

    struct Worker;

    // Ultra-compact Connection struct (packed fields, allocated buffers only on demand!)
    struct Connection {
        TimerWheel::TimerNode* idle_timer     = nullptr;
        Worker*                worker         = nullptr;
        std::string*           pending_tx     = nullptr; // Allocated ONLY on backpressure!
        std::string*           partial_rx     = nullptr; // Allocated ONLY on split frame/req!
        std::string*           ws_frag        = nullptr; // Allocated ONLY on fragmented WS messages!
        TimerWheel::TimerNode* ws_ping_timer  = nullptr;
        TlsSession*            tls            = nullptr; // Allocated ONLY when TLS is enabled!
        h2::Session*           h2             = nullptr; // Allocated ONLY when ALPN == "h2"!
        std::uint64_t          last_active_ms = 0;
        TcpSocket              sock;
        std::uint32_t          tx_offset      = 0;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
        std::int32_t           uring_slice    = -1; // slice index into the worker slab while a recv SQE is in flight
        std::uint32_t          uring_ops      = 0;  // outstanding SQEs (recv + poll) referencing this conn
#endif
        ws::Opcode             ws_frag_opcode = ws::Opcode::Text;
        ConnState              state          = ConnState::Http;
        bool                   keep_alive     = true;
        bool                   ws_awaiting_pong = false;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
        bool                   uring_poll_pending = false;
        bool                   uring_send_pending = false; // an IORING_OP_SEND SQE is in flight for this conn
        bool                   uring_deferred     = false; // closed, slot released when uring_ops hits 0
        bool                   uring_in_wait      = false; // present in UringState::wait_recv queue
#endif

        Connection() noexcept = default;
        ~Connection() noexcept {
            delete h2;
            delete tls;
            delete pending_tx;
            delete partial_rx;
            delete ws_frag;
        }
    };

    // Uninitialized aligned buffer: pages stay untouched (0 RSS) until the
    // first recv/send — std::vector<T>(n) would memset every page at startup.
    template <typename T>
    struct RawBuf {
        T*          data_ = nullptr;
        std::size_t size_ = 0;
        RawBuf() noexcept = default;
        explicit RawBuf(std::size_t n) noexcept
            : data_(static_cast<T*>(aligned_alloc_bytes(n * sizeof(T), kCacheLineSize))), size_(n) {}
        ~RawBuf() noexcept { aligned_free_bytes(data_); }
        RawBuf(const RawBuf&) = delete;
        RawBuf& operator=(const RawBuf&) = delete;
        RawBuf(RawBuf&& o) noexcept : data_(o.data_), size_(o.size_) { o.data_ = nullptr; o.size_ = 0; }
        RawBuf& operator=(RawBuf&& o) noexcept {
            if (this != &o) { aligned_free_bytes(data_); data_ = o.data_; size_ = o.size_; o.data_ = nullptr; o.size_ = 0; }
            return *this;
        }
        [[nodiscard]] T* data() noexcept { return data_; }
        [[nodiscard]] const T* data() const noexcept { return data_; }
        [[nodiscard]] std::size_t size() const noexcept { return size_; }
    };

#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    // Per-worker io_uring state (Linux only). Recv buffers are slices of one
    // lazily-touched slab: untouched slices cost 0 RSS, so peak memory grows
    // only with actually-outstanding receives (max 256 x 4 KB per worker).
    struct UringState {
        struct TxOp {
            Connection* conn = nullptr;
            std::size_t off  = 0;
            std::size_t len  = 0;
        };

        io_uring              ring{};
        bool                  initialized     = false;
        bool                  accept_pending  = false;
        bool                  timeout_pending = false;
        static constexpr int  kSliceSize      = 4096;
        static constexpr int  kSliceCount     = 256;
        static constexpr int  kTxSliceSize    = 4096;
        static constexpr int  kTxSliceCount   = 256;
        std::uint8_t*         slices          = nullptr; // lazily-touched recv slab
        std::uint8_t*         tx_slices       = nullptr; // lazily-touched send slab
        int                   free_slices[kSliceCount]{};
        int                   free_count      = 0;
        int                   free_tx[kTxSliceCount]{};
        int                   free_tx_count   = 0;
        TxOp                  tx_ops[kTxSliceCount]{};
        struct __kernel_timespec timeout_ts{0, 50 * 1000 * 1000}; // 50 ms tick wakeup
        std::vector<Connection*> wait_recv; // FIFO queue of conns waiting for a free slice
        std::size_t              wait_head = 0;

        ~UringState() noexcept {
            if (initialized) {
                ::io_uring_queue_exit(&ring);
                initialized = false;
            }
            if (slices) {
                aligned_free_bytes(slices);
                slices = nullptr;
            }
            if (tx_slices) {
                aligned_free_bytes(tx_slices);
                tx_slices = nullptr;
            }
        }
    };
#endif

    struct alignas(kCacheLineSize) Worker {
        HttpServer*                               server = nullptr;
        std::size_t                               id     = 0;
        TcpSocket                                 listen_sock; // Per-worker SO_REUSEPORT socket on Linux
        EventLoop                                 loop;
        ObjectPool<Connection, alignof(Connection)> conn_pool;
        RawBuf<std::uint8_t>                      recv_buf;
        RawBuf<char>                              send_buf;
        Arena                                     arena;
        ws::BroadcastHub                          ws_hub;
        std::string                               ws_reply_scratch;
        std::thread                               thread;
        std::uint64_t                             now_ms       = 0; // Cached clock, refreshed every 64 polls / on timeout
        std::uint32_t                             poll_tick    = 0;
        std::uint64_t                             last_date_ms = 0;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
        std::unique_ptr<UringState> uring;
        bool                   uring_mode = false;
        std::vector<Connection*> deferred; // closed conns with SQEs in flight (slot freed at last CQE)
#endif

        // Single-writer atomic hot-path counters (relaxed load+store = zero lock prefix, zero data race!)
        std::atomic<std::uint64_t> total_requests{0};
        std::atomic<std::uint64_t> total_bytes_in{0};
        std::atomic<std::uint64_t> total_bytes_out{0};
        std::atomic<std::uint64_t> active_conns{0};
        std::atomic<std::uint64_t> ws_messages_in{0};
        std::atomic<std::uint64_t> ws_messages_out{0};

        // Per-worker static-route cache: path (<=16 B) masked to exact length.
        struct RouteSlot {
            std::uint64_t      lo    = 0;
            std::uint64_t      hi    = 0;
            std::size_t        len   = 0;
            const RouteEntry*  entry = nullptr;
            HttpMethod         method = HttpMethod::UNKNOWN;
            bool               valid  = false;
        };
        RouteSlot route_cache[8];

        // Cached 200-response header template (prefix up to Content-Length
        // digits + suffix after them), synced strictly to DateCache::current_sec().
        alignas(32) char tmpl_prefix[160]{};
        std::size_t      tmpl_prefix_len = 0;
        char             tmpl_suffix[32]{};
        std::size_t      tmpl_suffix_len = 0;
        // Complete cached header (prefix + digits + "\r\n\r\n") for repeated
        // body lengths: turns each hot response into 1 AVX2 copy + 1 body copy.
        alignas(32) char tmpl_full_hdr[160]{};
        std::size_t      tmpl_full_len      = 0;
        std::size_t      tmpl_full_body_len = static_cast<std::size_t>(-1);
        std::int64_t     tmpl_date_sec      = -1;
        int              tmpl_kind          = -1; // 0=text/plain, 1=application/json
        bool             tmpl_keep_alive    = false;

        Worker(HttpServer* srv, std::size_t worker_id, const ServerConfig& cfg) noexcept
            : server(srv)
            , id(worker_id)
            , loop(cfg.max_conns + 16)
            , conn_pool(cfg.max_conns)
            , recv_buf(cfg.recv_buf_size)
            , send_buf(cfg.send_buf_size)
            , arena(cfg.arena_size) {
            loop.set_spin_iters(cfg.epoll_spin_iters);
        }
    };

    static void on_accept_ev(chttp_socket_t fd, std::uint32_t events, void* ud) noexcept;
    static void on_client_ev(chttp_socket_t fd, std::uint32_t events, void* ud) noexcept;
    static void on_idle_timeout(void* ud) noexcept;
    static void on_ws_ping_timeout(void* ud) noexcept;

    void spawn_worker(Worker* w, bool own_listen_sock) noexcept;
    void serve_worker(Worker* w) noexcept;
    void arm_idle_timer(Worker* w, Connection* conn) noexcept;
    Connection* setup_accepted(Worker* w, TcpSocket client, bool& pool_exhausted) noexcept;
    void process_read_data(Connection* conn, std::uint8_t* data, std::size_t len) noexcept;
    bool feed_tls(Connection* conn, const std::uint8_t* data, std::size_t len) noexcept;
    void conn_want_write(Connection* conn) noexcept;
#if defined(CHTTP_PLATFORM_LINUX) && defined(CHTTP_HAS_LIBURING)
    bool init_uring(Worker* w) noexcept;
    void uring_loop(Worker* w) noexcept;
    void uring_submit_recv(Worker* w, Connection* conn) noexcept;
    bool uring_submit_send(Worker* w, Connection* conn, const void* data, std::size_t len) noexcept;
    void uring_submit_poll(Worker* w, Connection* conn) noexcept;
    void maybe_release_deferred(Worker* w, Connection* conn) noexcept;
#endif
    void handle_accept(Worker* w) noexcept;
    void handle_client_io(Connection* conn, std::uint32_t events) noexcept;
    void process_http(Connection* conn, std::uint8_t* data, std::size_t len) noexcept;
    void process_h2(Connection* conn, std::uint8_t* data, std::size_t len) noexcept;
    void process_ws(Connection* conn, std::uint8_t* data, std::size_t len) noexcept;
    bool write_or_queue(Connection* conn, const void* data, std::size_t len) noexcept;
    bool write_raw_or_queue(Connection* conn, const void* data, std::size_t len) noexcept;
    bool drain_tls_tx(Connection* conn) noexcept;
    void flush_pending(Connection* conn) noexcept;
    void close_conn(Connection* conn) noexcept;

    ServerConfig                         cfg_;
    Router                               router_;
    WsMessageHandler                     ws_handler_;
    std::string                          ws_path_;
    TlsContext                           tls_ctx_;
    bool                                 tls_enabled_ = false;
    TcpSocket                            listen_sock_;
    std::uint16_t                        bound_port_  = 0;
    std::vector<std::unique_ptr<Worker>> workers_;
    std::atomic<bool>                    running_{false};
};

} // namespace chttp
