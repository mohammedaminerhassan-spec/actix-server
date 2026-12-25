#include <cinatra.hpp>
#include <cstdlib>
#include <thread>

using namespace cinatra;

int main() {
    std::uint16_t port = 8080;
    std::size_t threads = std::thread::hardware_concurrency();
    if (threads == 0) threads = 1;

    if (const char* p = std::getenv("PORT")) port = static_cast<std::uint16_t>(std::atoi(p));
    if (const char* t = std::getenv("THREADS")) {
        int tv = std::atoi(t);
        if (tv > 0) threads = static_cast<std::size_t>(tv);
    }

    coro_http_server server(threads, port, "127.0.0.1");

    server.set_http_handler<GET>("/plaintext", [](coro_http_request&, coro_http_response& resp) {
        resp.set_content_type<resp_content_type::txt>();
        resp.set_status_and_content(status_type::ok, "Hello, World!");
    });

    server.set_http_handler<GET>("/json", [](coro_http_request&, coro_http_response& resp) {
        resp.set_content_type<resp_content_type::json>();
        resp.set_status_and_content(status_type::ok, R"({"message":"Hello, World!"})");
    });

    server.sync_start();
    return 0;
}
