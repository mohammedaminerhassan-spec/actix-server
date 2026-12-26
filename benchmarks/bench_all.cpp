#include "chttp/chttp.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace chttp;

template <typename Fn>
static void bench(const char* name, std::size_t iters, Fn&& fn) {
    // Warmup
    for (std::size_t i = 0; i < 1000; ++i) fn();

    const std::uint64_t t0 = steady_now_ns();
    for (std::size_t i = 0; i < iters; ++i) {
        fn();
    }
    const std::uint64_t dt = steady_now_ns() - t0;
    const double ns_per_op = static_cast<double>(dt) / static_cast<double>(iters);
    const double ops_per_sec = (ns_per_op > 0.0) ? (1e9 / ns_per_op) : 0.0;
    std::printf("  %-30s : %8.2f ns/op  (%10.2f M ops/s)\n", name, ns_per_op, ops_per_sec / 1e6);
}

int main() {
    std::printf("=== Chttp Microbenchmarks ===\n");
    std::printf("  simdjson impl : %s\n", json::Parser::active_implementation().c_str());
    std::printf("  TLS support   : %s\n\n", TlsContext::is_supported() ? "OpenSSL" : "OFF");

    volatile std::size_t sink = 0;

    // 1. Arena bump alloc + reset
    {
        Arena arena(8192);
        bench("Arena alloc(64) + reset", 2'000'000, [&]() {
            void* p = arena.alloc(64, 16);
            sink += reinterpret_cast<std::uintptr_t>(p) & 1u;
            arena.reset();
        });
    }

    // 2. ObjectPool acquire + release
    {
        struct ConnStub { std::uint64_t a, b, c, d; };
        ObjectPool<ConnStub> pool(1024);
        bench("ObjectPool acquire + release", 2'000'000, [&]() {
            ConnStub* c = pool.acquire();
            sink += reinterpret_cast<std::uintptr_t>(c) & 1u;
            pool.release(c);
        });
    }

    // 3. HTTP/1.1 zero-copy request parsing
    {
        constexpr std::string_view raw =
            "GET /api/v1/users/12345 HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "User-Agent: chttp-bench/1.0\r\n"
            "Accept: application/json\r\n"
            "Connection: keep-alive\r\n\r\n";
        HttpRequest req;
        std::size_t consumed = 0;
        bench("HTTP/1.1 parse_request", 1'000'000, [&]() {
            auto r = Http1Parser::parse_request(raw, req, consumed);
            sink += static_cast<std::size_t>(r == ParseResult::Complete) + consumed;
        });
    }

    // 4. HTTP/1.1 response builder
    {
        char out[1024];
        Http1Builder builder(out, sizeof(out));
        constexpr std::string_view body = "{\"message\":\"Hello, World!\"}";
        bench("HTTP/1.1 build_response", 1'000'000, [&]() {
            auto sv = builder.build_response(200, "application/json", body, true);
            sink += sv.size();
        });
    }

    // 5. WebSocket SIMD XOR mask (4 KB payload)
    {
        std::vector<std::uint8_t> payload(4096, 0xAB);
        const std::uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
        bench("WS SIMD xor_mask (4 KB)", 500'000, [&]() {
            simd::ws_xor_mask(payload.data(), payload.size(), mask);
            sink += payload[0];
        });
    }

    // 6. Router static match
    {
        Router router;
        router.get("/api/v1/health", [](const HttpRequest&, Response&) {});
        router.get("/users/:id", [](const HttpRequest&, Response&) {});
        RouteParamList params;
        bench("Router static GET match", 1'000'000, [&]() {
            const auto* h = router.match(HttpMethod::GET, "/api/v1/health", params);
            sink += (h != nullptr ? 1u : 0u);
        });
    }

    // 7. JsonWriter zero-alloc serialization
    {
        char jbuf[512];
        json::JsonWriter w(jbuf, sizeof(jbuf));
        bench("JsonWriter serialize obj", 1'000'000, [&]() {
            w.reset();
            w.begin_object();
            w.kv("status", "ok");
            w.kv("rps", 1500000);
            w.kv("latency_ns", 180);
            w.kv("tls", true);
            w.end_object();
            sink += w.size();
        });
    }

    // 8. simdjson On-Demand parse
    {
        auto& parser = json::Parser::thread_local_instance();
        simdjson::padded_string pj(std::string_view("{\"status\":\"ok\",\"rps\":1500000,\"latency_ns\":180,\"tls\":true}"));
        bench("simdjson parse obj", 500'000, [&]() {
            auto doc = parser.parse(pj);
            std::int64_t rps = 0;
            if (doc["rps"].get(rps) == simdjson::SUCCESS) sink += static_cast<std::size_t>(rps);
        });
    }

    // 8b. yyjson pool parse (zero-malloc)
    {
        constexpr std::string_view raw = "{\"status\":\"ok\",\"rps\":1500000,\"latency_ns\":180,\"tls\":true}";
        alignas(16) char pool_buf[4096];
        bench("yyjson pool parse obj", 500'000, [&]() {
            auto doc = json::YyJsonDoc::parse_with_pool(raw, pool_buf, sizeof(pool_buf));
            sink += static_cast<std::size_t>(doc.get_int("rps"));
        });
    }

    // 8c. yyjson pool serialize (zero-malloc)
    {
        alignas(16) char wpool[4096];
        alignas(16) char opool[4096];
        bench("yyjson pool serialize obj", 500'000, [&]() {
            json::YyJsonMutDoc mdoc(wpool, sizeof(wpool));
            auto* root = mdoc.create_obj();
            mdoc.add_str(root, "status", "ok");
            mdoc.add_int(root, "rps", 1500000);
            mdoc.add_int(root, "latency_ns", 180);
            mdoc.add_bool(root, "tls", true);
            std::size_t out_len = 0;
            char* out = mdoc.write_with_pool(out_len, opool, sizeof(opool));
            sink += out ? out_len : 0u;
        });
    }

    // 9. WS SIMD UTF-8 validation (4 KB ASCII)
    {
        std::string text(4096, 'A');
        bench("WS SIMD validate_utf8 (4 KB)", 500'000, [&]() {
            sink += ws::validate_utf8(text) ? 1u : 0u;
        });
    }

    // 10. Live Loopback HTTP/1.1 Server RPS (keep-alive)
    {
        ServerConfig cfg;
        cfg.host = "127.0.0.1";
        cfg.port = 0;
        cfg.threads = 1;
        cfg.max_conns = 128;
        HttpServer server(cfg);
        server.router().get("/plaintext", [](const HttpRequest&, Response& res) {
            res.text("Hello, World!");
        });
        if (server.bind() && server.start_async()) {
            const std::uint16_t port = server.bound_port();
            HttpClient client(5000);
            const std::string url = "http://127.0.0.1:" + std::to_string(port) + "/plaintext";
            constexpr std::size_t kIters = 10'000;
            // warmup
            for (int i = 0; i < 100; ++i) (void)client.get(url);
            const std::uint64_t t0 = steady_now_ns();
            std::size_t ok = 0;
            for (std::size_t i = 0; i < kIters; ++i) {
                auto r = client.get(url);
                if (r.ok && r.status_code == 200) ++ok;
            }
            const double sec = static_cast<double>(steady_now_ns() - t0) / 1e9;
            std::printf("\n  Live Loopback RPS (1 conn)     : %8.0f req/s  (%zu/%zu OK, conn=%zu B)\n",
                        static_cast<double>(ok) / sec, ok, kIters, server.stats().conn_struct_size);
            server.stop();
        }
    }

    std::printf("\n(sink=%zu)\n", static_cast<std::size_t>(sink));
    return 0;
}
