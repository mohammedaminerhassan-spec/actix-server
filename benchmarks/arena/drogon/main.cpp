#include <drogon/drogon.h>
#include <cstdlib>
#include <thread>

int main() {
    std::uint16_t port = 8080;
    std::size_t threads = std::thread::hardware_concurrency();
    if (threads == 0) threads = 1;

    if (const char* p = std::getenv("PORT")) port = static_cast<std::uint16_t>(std::atoi(p));
    if (const char* t = std::getenv("THREADS")) {
        int tv = std::atoi(t);
        if (tv > 0) threads = static_cast<std::size_t>(tv);
    }

    drogon::app()
        .registerHandler(
            "/plaintext",
            [](const drogon::HttpRequestPtr&,
               std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                auto resp = drogon::HttpResponse::newHttpResponse();
                resp->setStatusCode(drogon::k200OK);
                resp->setContentTypeCode(drogon::CT_TEXT_PLAIN);
                resp->setBody("Hello, World!");
                cb(resp);
            },
            {drogon::Get})
        .registerHandler(
            "/json",
            [](const drogon::HttpRequestPtr&,
               std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                Json::Value json;
                json["message"] = "Hello, World!";
                auto resp = drogon::HttpResponse::newHttpJsonResponse(json);
                cb(resp);
            },
            {drogon::Get})
        .setThreadNum(threads)
        .addListener("127.0.0.1", port)
        .run();

    return 0;
}
