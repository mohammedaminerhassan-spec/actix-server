# Chttp-web

Ultra-high-performance, ultra-low-RAM C++20 networking framework designed for sub-microsecond hot paths and predictable constant memory.

## Features

- **Core Memory**: Cache-line aligned `Arena` bump allocator, `ObjectPool` / `SlabPool` intrusive freelists, `FixedVector` / `SmallVector`, power-of-2 `RingBuffer`, wait-free `SpscQueue`, O(1) hashed `TimerWheel`, 1-second `DateCache`.
- **Event Loop**: Linux `epoll` (`EPOLLET` + O(1) `fd_to_idx_` dispatch) and Windows `WSAPoll`, with per-worker `SO_REUSEPORT` sockets and CPU core pinning.
- **HTTP/1.1**: Zero-copy single-pass AVX2/SSE2 parser with smuggling/flood/overflow guards and zero-allocation builder (`std::to_chars`).
- **HTTP/2 & TLS**: OpenSSL TLS 1.2/1.3 Memory BIOs with ALPN (`h2`, `http/1.1`), RFC 9113 framing session, and RFC 7541 HPACK codec with canonical Huffman decoding.
- **WebSocket**: RFC 6455 handshake (built-in SHA-1 + Base64), AVX2/SSE2 payload XOR masking, `simdjson::validate_utf8`, `BroadcastHub` (encode-once fan-out), and `WsClient`.
- **JSON**: `simdjson` On-Demand parser, zero-allocation SIMD `JsonWriter`, and `yyjson` RAII wrapper with fixed pool allocators.
- **Ultra-low RAM**: Shared per-worker receive/cork buffers and arena; idle `Connection` struct is **64 bytes** with on-demand `pending_tx` / `partial_rx` / `tls` / `h2` allocations.

## Build & Test

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
./build/chttp_tests
./build/chttp_bench
```

## Benchmark Arena (GitHub Actions)

`benchmarks/arena/` contains equivalent `/plaintext` and `/json` servers for:
- **Chttp-web** (C++20)
- **Actix-web** (Rust)
- **ntex** (Rust)
- **Proa/Axum** (Rust — `proa_framework_axum` transport)
- **Drogon + Trantor** (C++)
- **Cinatra** (C++20)

The workflow `.github/workflows/benchmark.yml` builds all frameworks on `ubuntu-latest`, runs `wrk` (standard, pipelined x16, and JSON), records Idle/Peak RSS memory, and publishes a Markdown comparison table directly in the GitHub Actions run summary.

## License

MIT License — see [LICENSE](LICENSE).
