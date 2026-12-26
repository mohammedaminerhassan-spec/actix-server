#include "chttp/chttp.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

static int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

using namespace chttp;

static void test_arena_and_pool() {
    Arena arena(1024);
    void* p1 = arena.alloc(64, 16);
    void* p2 = arena.alloc(128, 64);
    CHECK(p1 != nullptr && p2 != nullptr);
    CHECK((reinterpret_cast<std::uintptr_t>(p2) & 63u) == 0);
    CHECK(!arena.has_overflow());

    {
        ArenaScope scope(arena);
        char* tmp = arena.alloc_chars(200);
        CHECK(tmp != nullptr);
        CHECK(arena.used() > 192);
    }
    arena.reset();
    CHECK(arena.used() == 0);

    // Overflow test
    void* big = arena.alloc(4096, 64);
    CHECK(big != nullptr);
    CHECK(arena.has_overflow());
    arena.reset();
    CHECK(!arena.has_overflow());
    CHECK(arena.used() == 0);

    // ObjectPool test
    struct Item { int x; int y; };
    ObjectPool<Item> pool(8);
    CHECK(pool.capacity() == 8);
    CHECK(pool.available() == 8);
    Item* a = pool.acquire(Item{10, 20});
    Item* b = pool.acquire(Item{30, 40});
    CHECK(a && b && a->x == 10 && b->y == 40);
    CHECK(pool.active() == 2);
    pool.release(a);
    pool.release(b);
    CHECK(pool.active() == 0);
    CHECK(pool.available() == 8);
}

static void test_ring_and_spsc() {
    RingBuffer rb(128);
    CHECK(rb.capacity() == 128);
    std::string_view msg = "Hello, Chttp Zero-Copy RingBuffer!";
    CHECK(rb.write(msg) == msg.size());
    CHECK(rb.readable() == msg.size());

    char out[64]{};
    CHECK(rb.read(out, 10) == 10);
    CHECK(std::string_view(out, 10) == "Hello, Cht");

    // Wrap around test (24 bytes left + 100 bytes = 124 <= 128 capacity)
    std::string pad(100, 'X');
    CHECK(rb.write(pad) == pad.size());
    rb.linearize();
    CHECK(rb.readable() == (msg.size() - 10) + pad.size());

    SpscQueue<int, 16> q;
    for (int i = 0; i < 15; ++i) CHECK(q.push(i));
    CHECK(!q.push(999)); // full
    for (int i = 0; i < 15; ++i) {
        int v = -1;
        CHECK(q.pop(v) && v == i);
    }
    CHECK(q.empty());
}

static void test_http1_parser_and_builder() {
    constexpr std::string_view raw_req =
        "POST /api/users?role=admin HTTP/1.1\r\n"
        "Host: localhost:8080\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: 15\r\n"
        "Connection: keep-alive\r\n"
        "\r\n"
        "{\"name\":\"test\"}";

    HttpRequest req;
    std::size_t consumed = 0;
    CHECK(Http1Parser::parse_request(raw_req, req, consumed) == ParseResult::Complete);
    CHECK(consumed == raw_req.size());
    CHECK(req.method == HttpMethod::POST);
    CHECK(req.path == "/api/users");
    CHECK(req.query == "role=admin");
    CHECK(req.keep_alive);
    CHECK(req.content_length == 15);
    CHECK(req.body == "{\"name\":\"test\"}");
    CHECK(req.get_header("content-type") == "application/json");

    // Builder + response parse round-trip
    char wire[1024];
    Http1Builder builder(wire, sizeof(wire));
    auto resp_wire = builder.build_response(200, "application/json", "{\"ok\":true}", true);
    CHECK(!resp_wire.empty());

    HttpResponseView rv;
    std::size_t rcons = 0;
    CHECK(Http1Parser::parse_response(resp_wire, rv, rcons) == ParseResult::Complete);
    CHECK(rv.status_code == 200);
    CHECK(rv.body == "{\"ok\":true}");
    CHECK(rv.keep_alive);

    // send_date=false: no Date header on the wire, still parses cleanly.
    auto resp_wire2 = builder.build_response(200, "application/json", "{\"ok\":true}", true, nullptr, 0, std::nullopt, false);
    CHECK(!resp_wire2.empty());
    CHECK(resp_wire2.find("Date:") == std::string_view::npos);
    HttpResponseView rv2;
    std::size_t rcons2 = 0;
    CHECK(Http1Parser::parse_response(resp_wire2, rv2, rcons2) == ParseResult::Complete);
    CHECK(rv2.status_code == 200 && rv2.body == "{\"ok\":true}");

    // Chunked decoder
    constexpr std::string_view chunked = "5\r\nHello\r\n6\r\n World\r\n0\r\n\r\n";
    char dec[64]{};
    std::size_t dlen = 0, dcons = 0;
    CHECK(Http1Parser::decode_chunked(chunked, dec, sizeof(dec), dlen, dcons) == ParseResult::Complete);
    CHECK(std::string_view(dec, dlen) == "Hello World");
    CHECK(dcons == chunked.size());
}

static void test_http2_and_hpack() {
    std::uint8_t buf[512];
    h2::Settings settings;
    settings.max_concurrent_streams = 256;
    std::size_t sn = h2::write_settings_frame(buf, sizeof(buf), settings, false);
    CHECK(sn == 39);

    h2::FrameHeader hdr;
    CHECK(h2::parse_frame_header(buf, sn, hdr));
    CHECK(hdr.type == h2::FrameType::Settings);
    CHECK(hdr.length == 30);
    CHECK(hdr.stream_id == 0);

    Header hdrs[] = {
        {":status", "200"},
        {"content-type", "application/json"},
        {"x-framework", "chttp"}
    };
    h2::HpackCodec enc, dec;
    std::uint8_t hpack_buf[256];
    std::size_t hlen = enc.encode(hdrs, 3, hpack_buf, sizeof(hpack_buf));
    CHECK(hlen > 0);

    HeaderList decoded;
    std::string scratch;
    CHECK(dec.decode(hpack_buf, hlen, decoded, scratch));
    CHECK(decoded.size() == 3);
    CHECK(decoded[0].name == ":status" && decoded[0].value == "200");
    CHECK(decoded[1].name == "content-type" && decoded[1].value == "application/json");
    CHECK(decoded[2].name == "x-framework" && decoded[2].value == "chttp");

    // RFC 7541 Appendix C.4.1 Huffman-encoded ":authority: www.example.com"
    const std::uint8_t huff_block[] = {
        0x41, // Literal with incremental indexing, static name idx 1 (:authority)
        0x8c, // Huffman flag (0x80) | length 12
        0xf1, 0xe3, 0xc2, 0xe5, 0xf2, 0x3a, 0x6b, 0xa0, 0xab, 0x90, 0xf4, 0xff
    };
    HeaderList hdec;
    std::string hscratch;
    CHECK(dec.decode(huff_block, sizeof(huff_block), hdec, hscratch));
    CHECK(hdec.size() == 1);
    CHECK(hdec[0].name == ":authority" && hdec[0].value == "www.example.com");
}

static void test_websocket() {
    // Official RFC 6455 test vector!
    std::string accept = ws::compute_accept_key("dGhlIHNhbXBsZSBub25jZQ==");
    CHECK(accept == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");

    std::uint8_t wire[512];
    const std::uint8_t mask[4] = {0x37, 0xFA, 0x21, 0x3D};
    std::string msg = "Ultra-fast Chttp WebSocket SIMD masking payload 0123456789ABCDEF!";
    std::size_t enc_len = ws::encode_text(wire, sizeof(wire), msg, true, mask);
    CHECK(enc_len > msg.size());

    ws::Frame frame;
    std::size_t cons = 0;
    CHECK(ws::decode_frame(wire, enc_len, frame, cons, true) == ws::DecodeStatus::Complete);
    CHECK(cons == enc_len);
    CHECK(frame.fin);
    CHECK(frame.opcode == ws::Opcode::Text);
    CHECK(frame.as_text() == msg);
}

static void test_router() {
    Router r;
    int hit = 0;
    r.get("/ping", [&](const HttpRequest&, Response&) { hit = 1; });
    r.get("/users/:id/posts/:pid", [&](const HttpRequest&, Response&) { hit = 2; });
    r.get("/static/*", [&](const HttpRequest&, Response&) { hit = 3; });

    RouteParamList params;
    HttpRequest dummy;
    Response resp;

    const auto* h1 = r.match(HttpMethod::GET, "/ping", params);
    CHECK(h1 != nullptr);
    (*h1)(dummy, resp);
    CHECK(hit == 1);

    const auto* h2 = r.match(HttpMethod::GET, "/users/42/posts/99", params);
    CHECK(h2 != nullptr);
    CHECK(params.size() == 2);
    CHECK(params[0].key == "id" && params[0].value == "42");
    CHECK(params[1].key == "pid" && params[1].value == "99");
    (*h2)(dummy, resp);
    CHECK(hit == 2);

    const auto* h3 = r.match(HttpMethod::GET, "/static/css/app.css", params);
    CHECK(h3 != nullptr);
    CHECK(params.size() == 1 && params[0].value == "css/app.css");
    (*h3)(dummy, resp);
    CHECK(hit == 3);

    // Stateless lambda -> raw fast path; capturing lambda -> std::function.
    r.get("/raw", [](const HttpRequest&, Response& res) { res.text("raw-ok"); });
    const auto* eraw = r.match_entry(HttpMethod::GET, "/raw", params);
    CHECK(eraw != nullptr && eraw->raw != nullptr && static_cast<bool>(eraw->fn));
    const auto* ecap = r.match_entry(HttpMethod::GET, "/ping", params);
    CHECK(ecap != nullptr && ecap->raw == nullptr && static_cast<bool>(ecap->fn));
    Response rresp;
    r.dispatch(eraw, dummy, rresp);
    CHECK(rresp.body() == "raw-ok");

    // Middleware: header injection + short-circuit without running handler.
    Router rm;
    rm.use([](const HttpRequest& req, Response& mresp) {
        mresp.extra_headers.push_back(Header{"X-Mw", "1"});
        if (req.path == "/blocked") { mresp.text("Blocked", 401); return false; }
        return true;
    });
    int open_hits = 0;
    rm.get("/open", [&](const HttpRequest&, Response&) { ++open_hits; });
    rm.get("/blocked", [&](const HttpRequest&, Response&) { ++open_hits; });
    Response mresp;
    rm.dispatch(rm.match_entry(HttpMethod::GET, "/open", params), dummy, mresp);
    CHECK(open_hits == 1 && mresp.extra_headers.size() == 1);
    HttpRequest breq;
    breq.path = "/blocked";
    Response bresp;
    rm.dispatch(rm.match_entry(HttpMethod::GET, "/blocked", params), breq, bresp);
    CHECK(open_hits == 1 && bresp.status_code == 401);
}

static void test_json() {
    char jbuf[512];
    json::JsonWriter w(jbuf, sizeof(jbuf));
    w.begin_object();
    w.kv("framework", "Chttp");
    w.kv("version", 1);
    w.kv("fast", true);
    w.key("quote");
    w.val_string("hello \"world\"");
    w.end_object();
    CHECK(!w.overflow());

    std::string_view jsv = w.view();
    auto& parser = json::Parser::thread_local_instance();
    auto doc = parser.parse(jsv);
    CHECK(doc.error() == simdjson::SUCCESS);

    std::string_view fw;
    std::int64_t ver = 0;
    bool fast = false;
    std::string_view quote;
    CHECK(doc["framework"].get(fw) == simdjson::SUCCESS && fw == "Chttp");
    CHECK(doc["version"].get(ver) == simdjson::SUCCESS && ver == 1);
    CHECK(doc["fast"].get(fast) == simdjson::SUCCESS && fast);
    CHECK(doc["quote"].get(quote) == simdjson::SUCCESS && quote == "hello \"world\"");

    // yyjson zero-malloc pool parse & write round-trip
    alignas(16) char pool_buf[2048];
    auto ydoc = json::YyJsonDoc::parse_with_pool(jsv, pool_buf, sizeof(pool_buf));
    CHECK(ydoc);
    CHECK(ydoc.get_str("framework") == "Chttp");
    CHECK(ydoc.get_int("version") == 1);
    CHECK(ydoc.get_bool("fast") == true);
    CHECK(ydoc.get_str("quote") == "hello \"world\"");

    alignas(16) char wpool[2048];
    alignas(16) char opool[2048];
    json::YyJsonMutDoc mdoc(wpool, sizeof(wpool));
    auto* root = mdoc.create_obj();
    mdoc.add_str(root, "engine", "yyjson");
    mdoc.add_int(root, "rps", 1500000);
    mdoc.add_bool(root, "fast", true);
    std::size_t out_len = 0;
    char* out_json = mdoc.write_with_pool(out_len, opool, sizeof(opool));
    CHECK(out_json != nullptr && out_len > 0);
    CHECK(std::string_view(out_json, out_len) == "{\"engine\":\"yyjson\",\"rps\":1500000,\"fast\":true}");
}

static void test_timer_wheel() {
    TimerWheel tw(10, 64);
    int fired = 0;
    auto* t1 = tw.schedule(30, [](void* ud) noexcept { ++(*static_cast<int*>(ud)); }, &fired, 1000);
    auto* t2 = tw.schedule(50, [](void* ud) noexcept { ++(*static_cast<int*>(ud)); }, &fired, 1000);
    CHECK(t1 && t2 && tw.active_timers() == 2);
    tw.cancel(t2);
    CHECK(tw.active_timers() == 1);
    tw.tick(1040);
    CHECK(fired == 1);
    CHECK(tw.active_timers() == 0);
}

static void test_server_and_client_loopback() {
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0; // ephemeral port
    cfg.max_conns = 64;

    HttpServer server(cfg);
    server.router().get("/health", [](const HttpRequest&, Response& res) {
        res.json("{\"status\":\"ok\"}");
    });
    server.router().post("/echo", [](const HttpRequest& req, Response& res) {
        res.json(req.body);
    });

    CHECK(server.bind());
    const std::uint16_t port = server.bound_port();
    CHECK(port > 0);
    CHECK(server.start_async());

    HttpClient client(3000);
    std::string base = "http://127.0.0.1:" + std::to_string(port);

    auto r1 = client.get(base + "/health");
    CHECK(r1.ok && r1.status_code == 200 && r1.body == "{\"status\":\"ok\"}");

    // Reuse keep-alive connection
    auto r2 = client.post(base + "/echo", "{\"msg\":\"salam\"}");
    CHECK(r2.ok && r2.status_code == 200 && r2.body == "{\"msg\":\"salam\"}");

    auto r3 = client.get(base + "/missing");
    CHECK(r3.ok && r3.status_code == 404);

    auto st = server.stats();
    CHECK(st.total_requests == 3);
    std::printf("  Idle Connection struct : %zu bytes (was ~40 KB!)\n", st.conn_struct_size);
    server.stop();
}

static void test_http_client_features() {
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.max_conns = 64;

    HttpServer server(cfg);
    server.router().get("/target", [](const HttpRequest&, Response& res) { res.text("target-ok"); });
    server.router().get("/head-target", [](const HttpRequest&, Response& res) { res.text("hello-head"); });
    server.router().add(HttpMethod::HEAD, "/head-target", [](const HttpRequest&, Response& res) { res.text("hello-head"); });
    server.router().get("/redir302", [](const HttpRequest&, Response& res) {
        res.text("", 302);
        res.extra_headers.push_back(Header{"Location", "/target"});
    });
    server.router().post("/redir307", [](const HttpRequest&, Response& res) {
        res.text("", 307);
        res.extra_headers.push_back(Header{"Location", "/echo307"});
    });
    server.router().post("/echo307", [](const HttpRequest& req, Response& res) { res.text(req.body); });
    server.router().get("/hdr", [](const HttpRequest& req, Response& res) {
        if (req.get_header("X-Test") == "v1") res.text("hdr-ok");
        else res.text("hdr-missing", 400);
    });
    server.router().get("/bigjson", [](const HttpRequest&, Response& res) {
        // 100 KB body via json_write: exceeds the cork buffer, must fall back
        // to materialized owned storage + generic builder (never 500/empty).
        res.json_write([](void*, char* dst, std::size_t cap, std::size_t& out_len) noexcept {
            static const std::string big(100000, 'a');
            json::JsonWriter w(dst, cap);
            w.begin_object();
            w.key_raw("data");
            w.val_string_raw(big);
            w.end_object();
            out_len = w.overflow() ? cap + 1 : w.size();
        });
    });
    CHECK(server.bind());
    const std::uint16_t port = server.bound_port();
    CHECK(port > 0);
    CHECK(server.start_async());
    const std::string urlbase = "http://127.0.0.1:" + std::to_string(port);

    // Redirects off: raw 302 + Location surfaced.
    {
        HttpClient plain(3000);
        auto r = plain.get(urlbase + "/redir302");
        CHECK(r.ok && r.status_code == 302 && r.location == "/target");
    }
    // Redirects on: GET follows to /target; POST 307 preserves method+body.
    {
        HttpClient follow(3000, true, true);
        auto r = follow.get(urlbase + "/redir302");
        CHECK(r.ok && r.status_code == 200 && r.body == "target-ok");
        auto p = follow.post(urlbase + "/redir307", "keep-me", "text/plain");
        CHECK(p.ok && p.status_code == 200 && p.body == "keep-me");
    }
    // Custom request headers via request() extras.
    {
        HttpClient client(3000);
        Header hdr{"X-Test", "v1"};
        auto r = client.request(HttpMethod::GET, "127.0.0.1", port, "/hdr", {}, {}, true, false, &hdr, 1);
        CHECK(r.ok && r.status_code == 200 && r.body == "hdr-ok");
        auto r2 = client.get(urlbase + "/hdr");
        CHECK(r2.ok && r2.status_code == 400);
    }
    // json_write overflow: 100 KB body must materialize and arrive intact.
    {
        HttpClient client(5000);
        auto r = client.get(urlbase + "/bigjson");
        CHECK(r.ok && r.status_code == 200 && r.body.size() == 100011u);
        CHECK(r.body.starts_with("{\"data\":\"aaaaaaaa"));
        CHECK(r.body.ends_with("aa\"}"));
    }
    // HEAD: empty body, Content-Length carried, and the pooled connection
    // stays in sync for the next request (no desync from suppressed body).
    {
        HttpClient client(3000);
        auto h = client.head(urlbase + "/head-target");
        CHECK(h.ok && h.status_code == 200 && h.body.empty());
        CHECK(h.raw_headers.find("Content-Length: 10") != std::string::npos);
        auto g = client.get(urlbase + "/target");
        CHECK(g.ok && g.status_code == 200 && g.body == "target-ok");
    }
    // Shared client across threads: connection pool must be race-free.
    {
        HttpClient shared(5000);
        std::atomic<int> oks{0};
        std::vector<std::thread> pool;
        for (int t = 0; t < 4; ++t) {
            pool.emplace_back([&] {
                for (int i = 0; i < 20; ++i) {
                    auto r = shared.get(urlbase + "/target");
                    if (r.ok && r.status_code == 200 && r.body == "target-ok") ++oks;
                }
            });
        }
        for (auto& th : pool) th.join();
        CHECK(oks.load() == 80);
        CHECK(shared.pooled_connections() >= 1);
    }
    server.stop();

    // Stale pooled connection: server closes idle conns after 80 ms; the
    // next GET must transparently retry on a fresh connection.
    {
        ServerConfig cfg2;
        cfg2.host = "127.0.0.1";
        cfg2.port = 0;
        cfg2.max_conns = 32;
        cfg2.idle_timeout_ms = 80;
        HttpServer server2(cfg2);
        server2.router().get("/alive", [](const HttpRequest&, Response& res) { res.text("alive"); });
        CHECK(server2.bind());
        const std::uint16_t port2 = server2.bound_port();
        CHECK(server2.start_async());
        HttpClient client(3000);
        const std::string base2 = "http://127.0.0.1:" + std::to_string(port2);
        auto a = client.get(base2 + "/alive");
        CHECK(a.ok && a.body == "alive");
        CHECK(client.pooled_connections() == 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        auto b = client.get(base2 + "/alive");
        CHECK(b.ok && b.status_code == 200 && b.body == "alive");
        server2.stop();
    }
}

static void test_static_files_and_middleware() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path base = fs::temp_directory_path(ec) / "chttp_static_test";
    CHECK(!ec);
    fs::remove_all(base, ec);
    fs::create_directories(base / "static" / "sub", ec);
    CHECK(!ec);
    { std::ofstream out(base / "static" / "hello.txt", std::ios::binary); out << "static-ok"; }
    { std::ofstream out(base / "static" / "sub" / "page.html", std::ios::binary); out << "<h1>hi</h1>"; }
    { std::ofstream out(base / "secret.txt", std::ios::binary); out << "TOP-SECRET"; }

    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.max_conns = 64;

    HttpServer server(cfg);
    server.router().use([](const HttpRequest& req, Response& resp) {
        resp.extra_headers.push_back(Header{"X-Mw", "1"});
        if (req.path == "/blocked") { resp.text("Blocked", 401); return false; }
        return true;
    });
    server.router().get("/blocked", [](const HttpRequest&, Response& res) { res.text("handler-ran"); });
    server.router().serve_static("/static", (base / "static").string());
    CHECK(server.bind());
    const std::uint16_t port = server.bound_port();
    CHECK(port > 0);
    CHECK(server.start_async());

    HttpClient client(3000);
    const std::string urlbase = "http://127.0.0.1:" + std::to_string(port);

    auto r1 = client.get(urlbase + "/static/hello.txt");
    CHECK(r1.ok && r1.status_code == 200 && r1.body == "static-ok");
    CHECK(r1.raw_headers.find("X-Mw: 1") != std::string::npos);

    auto r2 = client.get(urlbase + "/static/sub/page.html");
    CHECK(r2.ok && r2.body == "<h1>hi</h1>" && r2.content_type.find("text/html") != std::string::npos);

    // Traversal must not escape the static root.
    auto r3 = client.get(urlbase + "/static/../secret.txt");
    CHECK(r3.ok && r3.status_code == 404 && r3.body.find("TOP-SECRET") == std::string::npos);

    // Middleware short-circuit: handler never runs.
    auto r4 = client.get(urlbase + "/blocked");
    CHECK(r4.ok && r4.status_code == 401 && r4.body == "Blocked");

    // HEAD via raw socket: Content-Length carries the size, no body bytes.
    {
        TcpSocket raw = TcpSocket::connect_tcp("127.0.0.1", port, 3000, false); // blocking
        CHECK(raw.valid());
        const std::string hr = "HEAD /static/hello.txt HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n";
        std::size_t sent = 0;
        CHECK(raw.send_some(reinterpret_cast<const std::uint8_t*>(hr.data()), hr.size(), sent) == IoResult::Ok);
        std::string wire;
        std::uint8_t buf[1024];
        for (;;) {
            std::size_t nr = 0;
            if (raw.recv_some(buf, sizeof(buf), nr) != IoResult::Ok) break;
            wire.append(reinterpret_cast<const char*>(buf), nr);
        }
        CHECK(wire.find("Content-Length: 9") != std::string::npos);
        const auto he = wire.find("\r\n\r\n");
        CHECK(he != std::string::npos && he + 4 == wire.size());
    }

    server.stop();
    fs::remove_all(base, ec);
}

static void test_h2_session() {
    h2::Session srv(h2::Session::Role::Server);
    h2::Session cli(h2::Session::Role::Client);

    bool req_received = false;
    std::string req_path;
    srv.set_request_handler([&](std::uint32_t, const HttpRequest& req, Response& res) {
        req_received = true;
        req_path = std::string(req.path);
        res.json("{\"h2\":true}");
    });

    cli.start();
    srv.start();

    // Client -> Server preface + SETTINGS + GET /h2-test
    const std::uint32_t sid = cli.send_request(HttpMethod::GET, "localhost", "/h2-test", "https");
    CHECK(sid == 1);
    CHECK(srv.feed(cli.out_data(), cli.out_size()));
    cli.consume_out(cli.out_size());

    CHECK(req_received);
    CHECK(req_path == "/h2-test");
    CHECK(srv.out_size() > 0);
    // Feed server response back to client (validates framing)
    CHECK(cli.feed(srv.out_data(), srv.out_size()));
    srv.consume_out(srv.out_size());
}

static void test_ws_live_and_broadcast() {
    CHECK(ws::validate_utf8("Hello, Chttp UTF-8!"));
    CHECK(!ws::validate_utf8("\xFF\xFE"));

    // BroadcastHub encode-once fan-out test
    ws::BroadcastHub hub;
    static int s_hits = 0;
    s_hits = 0;
    auto cb = [](void*, const std::uint8_t*, std::size_t) noexcept { ++s_hits; };
    int c1 = 1, c2 = 2;
    hub.subscribe("chat", &c1, cb);
    hub.subscribe("chat", &c2, cb);
    CHECK(hub.publish("chat", ws::Opcode::Text, "broadcast-msg") == 2);
    CHECK(s_hits == 2);
    hub.unsubscribe_all(&c1);
    CHECK(hub.subscriber_count("chat") == 1);

    // DateCache sanity
    auto d = DateCache::header_line();
    CHECK(d.size() == DateCache::kHeaderLen);
    CHECK(d.starts_with("Date: "));

    // Live WsClient <-> HttpServer loopback (io_uring on where available)
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.max_conns = 32;
    cfg.use_io_uring = true;

    HttpServer server(cfg);
    server.on_websocket("/ws", [](ws::Opcode op, std::string_view payload,
                                  std::string& reply, ws::Opcode& reply_op) {
        reply_op = op;
        reply = "echo:" + std::string(payload);
    });
    CHECK(server.bind());
    const std::uint16_t port = server.bound_port();
    CHECK(server.start_async());

    ws::WsClient client(3000);
    CHECK(client.connect("127.0.0.1", port, "/ws"));
    CHECK(client.send_text("salam"));
    ws::Opcode rop = ws::Opcode::Binary;
    std::string rmsg;
    CHECK(client.recv_message(rop, rmsg));
    CHECK(rop == ws::Opcode::Text && rmsg == "echo:salam");
    client.close();

    // Fragmented message reassembly (RFC 6455 §5.4) via a raw socket client:
    // masked Text(FIN=0,"Hel") + Continuation(FIN=1,"lo") must reach the
    // handler as ONE "Hello" message -> reply "echo:Hello".
    {
        TcpSocket raw = TcpSocket::connect_tcp("127.0.0.1", port, 3000, false); // blocking
        CHECK(raw.valid());
        const std::string hs =
            "GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
        std::size_t sent = 0;
        CHECK(raw.send_some(reinterpret_cast<const std::uint8_t*>(hs.data()), hs.size(), sent) == IoResult::Ok);
        std::string resp;
        std::uint8_t rbuf[1024];
        while (resp.find("\r\n\r\n") == std::string::npos) {
            std::size_t nr = 0;
            CHECK(raw.recv_some(rbuf, sizeof(rbuf), nr) == IoResult::Ok);
            if (nr == 0) break;
            resp.append(reinterpret_cast<const char*>(rbuf), nr);
        }
        CHECK(resp.rfind("HTTP/1.1 101", 0) == 0);
        const std::uint8_t mask_key[4] = {0x12, 0x34, 0x56, 0x78};
        std::uint8_t fbuf[64];
        auto send_frag = [&](ws::Opcode op, bool fin, const char* payload) {
            const std::size_t n = ws::encode_frame(fbuf, sizeof(fbuf), op, payload, std::strlen(payload), fin, true, mask_key);
            CHECK(n > 0);
            std::size_t s2 = 0;
            CHECK(raw.send_some(fbuf, n, s2) == IoResult::Ok);
        };
        send_frag(ws::Opcode::Text, false, "Hel");
        send_frag(ws::Opcode::Continuation, true, "lo");
        std::string wire;
        ws::Frame rf;
        std::size_t cons = 0;
        ws::DecodeStatus dst = ws::DecodeStatus::Incomplete;
        while (dst != ws::DecodeStatus::Complete) {
            dst = ws::decode_frame(reinterpret_cast<std::uint8_t*>(wire.data()), wire.size(), rf, cons, false);
            if (dst == ws::DecodeStatus::Complete) break;
            std::size_t nr = 0;
            const IoResult rr = raw.recv_some(rbuf, sizeof(rbuf), nr);
            CHECK(rr == IoResult::Ok);
            if (rr != IoResult::Ok) break;
            wire.append(reinterpret_cast<const char*>(rbuf), nr);
        }
        CHECK(dst == ws::DecodeStatus::Complete);
        CHECK(rf.opcode == ws::Opcode::Text);
        CHECK(rf.as_text() == "echo:Hello");
    }
    server.stop();

    // Server ping keepalive (ws_ping_interval_ms=150): a peer that never
    // pongs is closed by the server; a ponging peer receives repeated pings.
    {
        ServerConfig pcfg;
        pcfg.host = "127.0.0.1";
        pcfg.port = 0;
        pcfg.max_conns = 32;
        pcfg.ws_ping_interval_ms = 150;
        pcfg.use_io_uring = true; // also cover ping-timeout close under io_uring
        HttpServer pserver(pcfg);
        pserver.on_websocket("/ws", [](ws::Opcode op, std::string_view payload,
                                       std::string& reply, ws::Opcode& reply_op) {
            reply_op = op;
            reply = std::string(payload);
        });
        CHECK(pserver.bind());
        const std::uint16_t pport = pserver.bound_port();
        CHECK(pport > 0);
        CHECK(pserver.start_async());

        auto raw_connect = [&]() -> TcpSocket {
            TcpSocket raw = TcpSocket::connect_tcp("127.0.0.1", pport, 3000, false);
            if (!raw.valid()) return raw;
            raw.set_recv_timeout_ms(3000);
            const std::string hs =
                "GET /ws HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
            std::size_t sent = 0;
            if (raw.send_some(reinterpret_cast<const std::uint8_t*>(hs.data()), hs.size(), sent) != IoResult::Ok) return TcpSocket{};
            std::string resp;
            std::uint8_t buf[1024];
            while (resp.find("\r\n\r\n") == std::string::npos) {
                std::size_t nr = 0;
                if (raw.recv_some(buf, sizeof(buf), nr) != IoResult::Ok || nr == 0) return TcpSocket{};
                resp.append(reinterpret_cast<const char*>(buf), nr);
            }
            if (resp.rfind("HTTP/1.1 101", 0) != 0) return TcpSocket{};
            return raw;
        };

        // (a) Never pong -> saw a Ping, then server closes (EOF).
        {
            TcpSocket raw = raw_connect();
            CHECK(raw.valid());
            std::string wire;
            std::uint8_t buf[1024];
            bool saw_ping = false, closed = false;
            for (int iter = 0; iter < 300 && !closed; ++iter) {
                ws::Frame f;
                std::size_t cons = 0;
                auto st = ws::decode_frame(reinterpret_cast<std::uint8_t*>(wire.data()), wire.size(), f, cons, false);
                if (st == ws::DecodeStatus::Complete) {
                    if (f.opcode == ws::Opcode::Ping) saw_ping = true;
                    wire.erase(0, cons);
                    continue;
                }
                std::size_t nr = 0;
                const IoResult rr = raw.recv_some(buf, sizeof(buf), nr);
                if (rr == IoResult::Eof) { closed = true; break; }
                if (rr != IoResult::Ok) break;
                wire.append(reinterpret_cast<const char*>(buf), nr);
            }
            CHECK(saw_ping);
            CHECK(closed);
        }
        // (b) Pong every ping -> at least 2 pings, connection stays open.
        {
            TcpSocket raw = raw_connect();
            CHECK(raw.valid());
            const std::uint8_t mkey[4] = {1, 2, 3, 4};
            std::string wire;
            std::uint8_t buf[1024], out[64];
            int pings = 0;
            for (int iter = 0; iter < 400 && pings < 2; ++iter) {
                ws::Frame f;
                std::size_t cons = 0;
                auto st = ws::decode_frame(reinterpret_cast<std::uint8_t*>(wire.data()), wire.size(), f, cons, false);
                if (st == ws::DecodeStatus::Complete) {
                    if (f.opcode == ws::Opcode::Ping) {
                        ++pings;
                        const std::size_t n = ws::encode_frame(out, sizeof(out), ws::Opcode::Pong,
                                                               f.payload, f.payload_len, true, true, mkey);
                        std::size_t s2 = 0;
                        raw.send_some(out, n, s2);
                    }
                    wire.erase(0, cons);
                    continue;
                }
                std::size_t nr = 0;
                if (raw.recv_some(buf, sizeof(buf), nr) != IoResult::Ok) break;
                wire.append(reinterpret_cast<const char*>(buf), nr);
            }
            CHECK(pings >= 2);
        }
        pserver.stop();
    }
}

int main() {
    std::printf("Chttp Test Suite\n");
    std::printf("  SIMD JSON impl : %s\n", json::Parser::active_implementation().c_str());
    std::printf("  TLS (OpenSSL)  : %s\n", TlsContext::is_supported() ? "ENABLED" : "DISABLED");

    test_arena_and_pool();
    test_ring_and_spsc();
    test_http1_parser_and_builder();
    test_http2_and_hpack();
    test_h2_session();
    test_websocket();
    test_ws_live_and_broadcast();
    test_router();
    test_json();
    test_timer_wheel();
    test_server_and_client_loopback();
    test_http_client_features();
    test_static_files_and_middleware();

    if (g_failures == 0) {
        std::printf("ALL TESTS PASSED!\n");
        return 0;
    }
    std::fprintf(stderr, "%d TEST(S) FAILED!\n", g_failures);
    return 1;
}
