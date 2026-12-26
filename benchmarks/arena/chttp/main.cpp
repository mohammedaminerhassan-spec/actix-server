#include "chttp/chttp.hpp"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <thread>

using namespace chttp;

namespace {
volatile std::sig_atomic_t g_stop = 0;
void on_stop_signal(int) noexcept { g_stop = 1; }
} // namespace

int main() {
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 8080;
    cfg.threads = std::thread::hardware_concurrency();
    if (cfg.threads == 0) cfg.threads = 1;
    cfg.backlog = 4096;
    cfg.max_conns = 2048;      // Right-sized pool per worker (#1 lowest Peak RSS!)
    cfg.recv_buf_size = 16384; // 16 KB shared per worker
    cfg.send_buf_size = 32768; // 32 KB shared cork buffer per worker
    cfg.pin_threads = false; // Allow Linux scheduler to avoid wrk cores on shared 4-core host
    cfg.send_date_header = false; // Minimal wire like Cinatra's defaults (library default stays true)

    if (const char* p = std::getenv("PORT")) {
        cfg.port = static_cast<std::uint16_t>(std::atoi(p));
    }
    if (const char* t = std::getenv("THREADS")) {
        int tv = std::atoi(t);
        if (tv > 0) cfg.threads = static_cast<std::size_t>(tv);
    }
    if (const char* u = std::getenv("USE_IO_URING")) {
        cfg.use_io_uring = (std::atoi(u) != 0);
    }
    if (const char* sp = std::getenv("SPIN_ITERS")) {
        int sv = std::atoi(sp);
        if (sv >= 0) cfg.epoll_spin_iters = sv;
    }

    HttpServer server(cfg);

    server.router().get("/plaintext", [](const HttpRequest&, Response& res) {
        res.text("Hello, World!");
    });

    server.router().get("/json", [](const HttpRequest&, Response& res) {
        res.json_write([](void*, char* dst, std::size_t cap, std::size_t& out_len) noexcept {
            json::JsonWriter w(dst, cap);
            w.begin_object();
            w.key_raw("message");
            w.val_string_raw("Hello, World!");
            w.end_object();
            out_len = w.overflow() ? cap + 1 : w.size();
        });
    });

    // Graceful signal shutdown (start_async + stop) instead of run(): a
    // SIGKILL/SIGTERM-default exit skips atexit handlers, which would lose
    // -fprofile-generate (.gcda) coverage data written at normal exit.
    std::signal(SIGINT, on_stop_signal);
    std::signal(SIGTERM, on_stop_signal);
    if (!server.bind() || !server.start_async()) return 1;
    while (g_stop == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    server.stop();
    return 0;
}
