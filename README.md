# Chttp-web

Ultra-high-performance, ultra-low-RAM C++20 networking framework: thread-per-core
epoll reactor, zero-copy HTTP/1.1 + HTTP/2, WebSockets, TLS, and JSON — designed
for sub-microsecond hot paths and predictable, lazily-touched memory.

## Quickstart

```cpp
#include "chttp/chttp.hpp"
#include <csignal>
#include <thread>
#include <chrono>

using namespace chttp;

static volatile std::sig_atomic_t g_stop = 0;
static void on_signal(int) noexcept { g_stop = 1; }

int main() {
    ServerConfig cfg;
    cfg.host    = "127.0.0.1";
    cfg.port    = 8080;
    cfg.threads = std::thread::hardware_concurrency(); // thread-per-core

    HttpServer server(cfg);

    // Pre-dispatch middleware: add a header to every response, or
    // short-circuit by returning false.
    server.router().use([](const HttpRequest&, Response& res) {
        res.extra_headers.push_back(Header{"X-Powered-By", "Chttp"});
        return true;
    });

    server.router().get("/hello", [](const HttpRequest& req, Response& res) {
        // req.query is the raw query string without '?', e.g. "name=world".
        res.text(req.query.empty() ? "Hello, World!"
                                   : "Hello, " + std::string(req.query.substr(req.query.rfind('=') + 1)));
    });
    server.router().get("/users/:id", [](const HttpRequest& req, Response& res) {
        res.text("user " + std::string(req.param("id")));
    });
    server.router().post("/echo", [](const HttpRequest& req, Response& res) {
        res.json(req.body);
    });

    // Static files (GET/HEAD, MIME by extension, traversal-safe), cap 16 MB.
    server.router().serve_static("/static", "./public");

    // WebSocket echo (fragmented messages are reassembled automatically).
    server.on_websocket("/ws", [](ws::Opcode op, std::string_view payload,
                                  std::string& reply, ws::Opcode& reply_op) {
        (void)op;
        reply_op = ws::Opcode::Text;
        reply = "echo:" + std::string(payload);
    });

    // Graceful shutdown on SIGINT/SIGTERM:
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    if (!server.bind() || !server.start_async()) return 1;
    while (g_stop == 0) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    server.stop();

    // Or simply: return server.run() ? 0 : 1;  // blocking, no signal handling
}
```

Client side (keep-alive HTTP/1.1 + HTTPS, connection reuse):

```cpp
HttpClient client(5000);
auto r = client.get("http://127.0.0.1:8080/hello?name=world");
if (r.ok) std::printf("%d %s\n", r.status_code, r.body.c_str());
auto p = client.post("http://127.0.0.1:8080/echo", "{\"a\":1}", "application/json");
```

TLS 1.3 with ALPN (`h2` or `http/1.1`) — pass PEM **contents** (not paths):

```cpp
server.enable_tls(cert_pem, key_pem); // before bind()/run()
```

Note: register all routes/middleware **before** serving; the router is read
concurrently by worker threads afterwards.

## Features

- **Core Memory**: cache-line aligned `Arena` bump allocator, intrusive `ObjectPool`
  with lazy slot hand-out (untouched capacity costs 0 RSS), `FixedVector` /
  `SmallVector`, power-of-2 `RingBuffer`, wait-free `SpscQueue`, O(1) hashed
  `TimerWheel`, 1-second `DateCache`.
- **Event Loop**: Linux `epoll` (edge-triggered + O(1) `fd_to_idx_` dispatch,
  spin-before-block after busy polls) as default, with an opt-in `io_uring`
  backend (`ServerConfig::use_io_uring`, batched receives across connections,
  auto-fallback to epoll) that measured faster for many-connection WebSocket
  echo; Windows `WSAPoll`. Per-worker `SO_REUSEPORT` sockets, opt-in pinning.
- **Routing**: O(1) hash map for static routes (per-worker word-key cache on the
  hot path) + segment trie for `:param` / `*wildcard` routes. Captureless
  handlers dispatch through a raw function pointer (no `std::function` erasure);
  capturing handlers keep full `std::function` semantics.
- **Middleware**: `router().use(...)` pre-dispatch chain (header injection,
  auth short-circuit, logging) running before the handler, 404s included.
- **Static Files**: `router().serve_static(prefix, root)` — GET/HEAD, MIME by
  extension, canonical-path traversal/symlink protection, size cap.
- **HTTP/1.1**: zero-copy SIMD (AVX2/SSE2/SWAR) parser with smuggling/flood/
  overflow guards, single-pass request-line scan, and a zero-allocation builder
  with per-worker response templates. Body-size/header-size/idle-timeout DoS caps.
- **HTTP/2 & TLS**: OpenSSL TLS 1.2/1.3 Memory BIOs with ALPN (`h2`, `http/1.1`),
  RFC 9113 framing session, RFC 7541 HPACK codec with canonical Huffman decoding.
- **WebSocket**: RFC 6455 handshake (built-in SHA-1 + Base64), fragmented-message
  reassembly, server ping keepalive (`ws_ping_interval_ms`, closes peers that
  never pong), AVX2/SSE2 payload XOR masking, `simdjson::validate_utf8`,
  `BroadcastHub` (encode-once fan-out), and a matching `WsClient`.
- **HTTP Client**: keep-alive HTTP/1.1 + HTTPS client with TLS verification.
- **JSON**: `simdjson` On-Demand parser, zero-allocation `JsonWriter`
  (SIMD escape scan), and a `yyjson` RAII wrapper with fixed pool allocators.
- **Ultra-low RAM**: shared per-worker buffers and lazy pools; the idle
  `Connection` is 88 bytes with on-demand `pending_tx` / `partial_rx` /
  `ws_frag` / `tls` / `h2` allocations only.

## Build & Test

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release   # GCC or Clang
cmake --build build --parallel
./build/chttp_tests
./build/chttp_bench
```

Options: `CHTTP_ENABLE_TLS` (OpenSSL, default ON), `CHTTP_BUILD_TESTS`,
`CHTTP_BUILD_BENCHMARKS`, `CHTTP_NATIVE_ARCH` (x86-64-v3 baseline +
`-mtune=native`; bare `-march=native` on other arches),
`CHTTP_ENABLE_LTO` (Release link-time optimization, default ON).

## Benchmark Arena (GitHub Actions)

`benchmarks/arena/` contains equivalent `/plaintext` and `/json` servers for
Chttp-web, Actix-web, ntex, Proa/Axum, Drogon+Trantor, and Cinatra. The workflow
`.github/workflows/benchmark.yml` builds everything on `ubuntu-latest` (Chttp
with clang++, PGO training, and a fully static binary), runs `wrk` (standard,
pipelined ×16, and JSON), records Idle/Peak RSS, and publishes a Markdown
comparison table in the run summary. Absolute numbers vary strongly with
runner load — compare rankings *within* a single run.

## License

MIT License — see [LICENSE](LICENSE).
