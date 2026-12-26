#include "chttp/http/http_client.hpp"

#include <charconv>

namespace chttp {

ParsedUrl HttpClient::parse_url(std::string_view url) noexcept {
    ParsedUrl out;
    if (url.starts_with("http://")) {
        out.tls = false;
        out.port = 80;
        url.remove_prefix(7);
    } else if (url.starts_with("https://")) {
        out.tls = true;
        out.port = 443;
        url.remove_prefix(8);
    } else {
        return out;
    }

    const std::size_t slash = url.find('/');
    std::string_view authority = (slash == std::string_view::npos) ? url : url.substr(0, slash);
    out.path = (slash == std::string_view::npos) ? "/" : std::string(url.substr(slash));

    const std::size_t colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
        out.host = std::string(authority.substr(0, colon));
        std::string_view psv = authority.substr(colon + 1);
        std::uint16_t p = 0;
        const auto [ptr, ec] = std::from_chars(psv.data(), psv.data() + psv.size(), p);
        if (ec != std::errc{} || ptr != psv.data() + psv.size()) return {};
        out.port = p;
    } else {
        out.host = std::string(authority);
    }

    out.valid = !out.host.empty();
    return out;
}

void HttpClient::disconnect() noexcept {
    std::vector<std::unique_ptr<Conn>> idle;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        idle = std::move(idle_);
        idle_.clear();
    }
    for (auto& c : idle) {
        if (c) close_conn(*c);
    }
}

bool HttpClient::flush_tls_out(Conn& c) noexcept {
    if (!c.tls) return true;
    std::uint8_t buf[16384];
    for (;;) {
        const std::size_t n = c.tls->drain_encrypted(buf, sizeof(buf));
        if (n == 0) break;
        std::size_t off = 0;
        while (off < n) {
            std::size_t s = 0;
            if (c.sock.send_some(buf + off, n - off, s) != IoResult::Ok) return false;
            off += s;
        }
    }
    return true;
}

bool HttpClient::open_conn(Conn& c, std::string_view host, std::uint16_t port, bool use_tls) noexcept {
    net_init();
    if (use_tls) {
        // One shared SSL_CTX for all pooled TLS sessions; guard its lazy
        // init (SSL_CTX creation) against concurrent first use.
        std::lock_guard<std::mutex> lk(mutex_);
        if (!tls_ctx_.valid() && !tls_ctx_.init_client(verify_tls_, false)) return false;
    }
    c.sock = TcpSocket::connect_tcp(host, port, timeout_ms_, false);
    if (!c.sock.valid()) return false;
    c.sock.set_recv_timeout_ms(timeout_ms_);
    c.sock.set_send_timeout_ms(timeout_ms_);
    c.host    = std::string(host);
    c.port    = port;
    c.use_tls = use_tls;

    if (use_tls) {
        c.tls = std::make_unique<TlsSession>(tls_ctx_, host);
        if (!c.tls->valid()) {
            close_conn(c);
            return false;
        }
        std::uint8_t tmp[16384];
        for (;;) {
            TlsStatus st = c.tls->do_handshake();
            if (!flush_tls_out(c)) {
                close_conn(c);
                return false;
            }
            if (st == TlsStatus::Ok) break;
            if (st == TlsStatus::WantRead) {
                std::size_t nr = 0;
                if (c.sock.recv_some(tmp, sizeof(tmp), nr) != IoResult::Ok) {
                    close_conn(c);
                    return false;
                }
                c.tls->feed_encrypted(tmp, nr);
            } else if (st == TlsStatus::WantWrite) {
                continue;
            } else {
                close_conn(c);
                return false;
            }
        }
    }
    return true;
}

void HttpClient::close_conn(Conn& c) noexcept {
    if (c.tls) {
        c.tls->shutdown();
        flush_tls_out(c);
        c.tls.reset();
    }
    c.sock.close();
    c.use_tls = false;
    c.host.clear();
    c.port = 0;
    c.recv_buf.clear();
    if (c.recv_buf.capacity() > 65536) c.recv_buf.shrink_to_fit();
}

bool HttpClient::send_bytes(Conn& c, const std::uint8_t* data, std::size_t len) noexcept {
    if (!c.use_tls) {
        std::size_t sent_total = 0;
        while (sent_total < len) {
            std::size_t n = 0;
            if (c.sock.send_some(data + sent_total, len - sent_total, n) != IoResult::Ok) return false;
            sent_total += n;
        }
        return true;
    }

    std::size_t off = 0;
    while (off < len) {
        std::size_t nw = 0;
        TlsStatus st = c.tls->write(data + off, len - off, nw);
        if (!flush_tls_out(c)) return false;
        if (st == TlsStatus::Ok) {
            off += nw;
        } else if (st == TlsStatus::WantWrite) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

IoResult HttpClient::recv_bytes(Conn& c, std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept {
    out_read = 0;
    if (!c.use_tls) {
        return c.sock.recv_some(dst, cap, out_read);
    }

    std::uint8_t enc_tmp[16384];
    for (;;) {
        TlsStatus st = c.tls->read(dst, cap, out_read);
        if (st == TlsStatus::Ok) return IoResult::Ok;
        if (st == TlsStatus::Closed) return IoResult::Eof;
        if (st == TlsStatus::WantRead) {
            std::size_t nr = 0;
            IoResult r = c.sock.recv_some(enc_tmp, sizeof(enc_tmp), nr);
            if (r != IoResult::Ok) return r;
            c.tls->feed_encrypted(enc_tmp, nr);
            continue;
        }
        if (st == TlsStatus::WantWrite) {
            if (!flush_tls_out(c)) return IoResult::Error;
            continue;
        }
        return IoResult::Error;
    }
}

std::unique_ptr<HttpClient::Conn> HttpClient::acquire_conn(std::string_view host, std::uint16_t port,
                                                           bool use_tls, bool& was_pooled) noexcept {
    was_pooled = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        for (std::size_t i = idle_.size(); i-- > 0;) {
            Conn& c = *idle_[i];
            if (c.use_tls == use_tls && c.port == port && c.host == host && c.sock.valid()) {
                std::unique_ptr<Conn> out = std::move(idle_[i]);
                idle_[i] = std::move(idle_.back());
                idle_.pop_back();
                was_pooled = true;
                return out;
            }
        }
    }
    auto c = std::make_unique<Conn>();
    if (!open_conn(*c, host, port, use_tls)) return nullptr;
    return c;
}

void HttpClient::release_conn(std::unique_ptr<Conn> c) noexcept {
    if (!c) return;
    bool pooled = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (idle_.size() < kMaxIdleConns) {
            idle_.push_back(std::move(c));
            pooled = true;
        }
    }
    if (!pooled) close_conn(*c);
}

HttpClient::Attempt HttpClient::try_request(Conn& c, HttpMethod method, std::string_view host, std::uint16_t port,
                                            std::string_view path, std::string_view body,
                                            std::string_view content_type, bool keep_alive, bool use_tls,
                                            const Header* extra, std::size_t extra_count) noexcept {
    Attempt att;
    ClientResponse& resp = att.resp;

    std::string host_hdr(host);
    if ((!use_tls && port != 80) || (use_tls && port != 443)) {
        host_hdr.push_back(':');
        host_hdr.append(std::to_string(port));
    }

    const std::size_t est = body.size() + path.size() + host_hdr.size() + 256 + extra_count * 64;
    char stack_buf[4096];
    std::string heap_buf;
    char* req_ptr = stack_buf;
    std::size_t req_cap = sizeof(stack_buf);
    if (est > sizeof(stack_buf)) {
        heap_buf.resize(est);
        req_ptr = heap_buf.data();
        req_cap = heap_buf.size();
    }

    Http1Builder builder(req_ptr, req_cap);
    std::string_view wire = builder.build_request(method, path, host_hdr, body, content_type, keep_alive,
                                                  extra, extra_count);
    if (wire.empty()) return att;

    if (!send_bytes(c, reinterpret_cast<const std::uint8_t*>(wire.data()), wire.size())) return att;

    c.recv_buf.clear();
    std::string decoded;
    std::uint8_t tmp[16384];
    for (;;) {
        std::size_t nread = 0;
        IoResult r = recv_bytes(c, tmp, sizeof(tmp), nread);
        if (r == IoResult::Ok) {
            c.recv_buf.append(reinterpret_cast<const char*>(tmp), nread);
            att.got_any_bytes = true;
        } else if (r == IoResult::Eof) {
            break;
        } else {
            return att;
        }

        HttpResponseView view;
        std::size_t consumed = 0;
        ParseResult pr = Http1Parser::parse_response(c.recv_buf, view, consumed,
                                                     method == HttpMethod::HEAD);
        if (pr == ParseResult::Complete) {
            resp.ok           = true;
            resp.status_code  = view.status_code;
            resp.content_type = std::string(view.get_header("Content-Type"));
            resp.location     = std::string(view.get_header("Location"));
            // Raw header block (status line + headers, through the blank line).
            if (const std::size_t he = c.recv_buf.find("\r\n\r\n"); he != std::string::npos) {
                resp.raw_headers = c.recv_buf.substr(0, he + 4);
            }
            if (method == HttpMethod::HEAD) {
                // body stays empty; Content-Length in raw_headers carries the size.
            } else if (view.chunked) {
                decoded.resize(view.body.size());
                std::size_t dlen = 0, dcons = 0;
                const ParseResult cr = Http1Parser::decode_chunked(view.body, decoded.data(), decoded.size(), dlen, dcons);
                if (cr == ParseResult::Complete) {
                    decoded.resize(dlen);
                    resp.body = std::move(decoded);
                } else if (cr == ParseResult::Incomplete) {
                    continue;
                } else {
                    return att; // headers were valid (ok=true), body undecodable
                }
            } else {
                resp.body = std::string(view.body);
            }
            att.reusable = keep_alive && view.keep_alive;
            return att;
        }
        if (pr == ParseResult::Error) return att;
    }
    return att;
}

ClientResponse HttpClient::request(HttpMethod method,
                                   std::string_view host,
                                   std::uint16_t port,
                                   std::string_view path,
                                   std::string_view body,
                                   std::string_view content_type,
                                   bool keep_alive,
                                   bool use_tls,
                                   const Header* extra,
                                   std::size_t extra_count) noexcept {
    std::string cur_host(host);
    std::string cur_path(path);
    std::string cur_body(body);
    std::string cur_ct(content_type);
    std::uint16_t cur_port = port;
    bool cur_tls = use_tls;
    HttpMethod cur_method = method;
    const Header* cur_extra = extra;
    std::size_t cur_extra_count = extra_count;

    bool stale_retried = false;
    int redirects = 0;
    for (;;) {
        bool was_pooled = false;
        std::unique_ptr<Conn> conn = acquire_conn(cur_host, cur_port, cur_tls, was_pooled);
        if (!conn) return {};

        Attempt att = try_request(*conn, cur_method, cur_host, cur_port, cur_path, cur_body, cur_ct,
                                  keep_alive, cur_tls, cur_extra, cur_extra_count);
        if (!att.resp.ok) {
            close_conn(*conn);
            const bool idempotent = cur_method == HttpMethod::GET || cur_method == HttpMethod::HEAD ||
                                    cur_method == HttpMethod::PUT || cur_method == HttpMethod::DELETE_ ||
                                    cur_method == HttpMethod::OPTIONS;
            if (was_pooled && !stale_retried && idempotent && !att.got_any_bytes) {
                stale_retried = true; // peer closed an idle pooled conn: retry fresh
                continue;
            }
            return att.resp;
        }

        if (att.reusable) {
            release_conn(std::move(conn));
        } else {
            close_conn(*conn);
        }

        ClientResponse resp = std::move(att.resp);
        if (!follow_redirects_.load(std::memory_order_relaxed)) return resp;
        const int code = resp.status_code;
        const bool is_redirect = code == 301 || code == 302 || code == 303 || code == 307 || code == 308;
        if (!is_redirect || resp.location.empty() || redirects >= 5) return resp;

        std::string loc = resp.location;
        if (const std::size_t hash = loc.find('#'); hash != std::string::npos) loc.resize(hash);

        std::string next_host = cur_host;
        std::uint16_t next_port = cur_port;
        bool next_tls = cur_tls;
        std::string next_path;
        if (loc.starts_with("http://") || loc.starts_with("https://")) {
            ParsedUrl u = parse_url(loc);
            if (!u.valid) return resp;
            next_host = u.host;
            next_port = u.port;
            next_tls  = u.tls;
            next_path = u.path;
        } else if (!loc.empty() && loc[0] == '/') {
            next_path = loc;
        } else if (!loc.empty()) {
            const std::size_t slash = cur_path.rfind('/');
            next_path = (slash == std::string::npos ? std::string("/") : cur_path.substr(0, slash + 1)) + loc;
        } else {
            return resp;
        }

        // Method rewriting (RFC 9110 §15.4): 303 always GET (except HEAD);
        // 301/302 turn POST into GET; 307/308 preserve method and body.
        if (code == 303 && cur_method != HttpMethod::HEAD) {
            cur_method = HttpMethod::GET;
            cur_body.clear();
            cur_ct.clear();
        } else if ((code == 301 || code == 302) && cur_method == HttpMethod::POST) {
            cur_method = HttpMethod::GET;
            cur_body.clear();
            cur_ct.clear();
        }
        if (next_host != cur_host) {
            cur_extra = nullptr; // don't leak custom headers to another host
            cur_extra_count = 0;
        }
        cur_host = std::move(next_host);
        cur_port = next_port;
        cur_tls  = next_tls;
        cur_path = std::move(next_path);
        ++redirects;
    }
}

ClientResponse HttpClient::get(std::string_view url) noexcept {
    ParsedUrl u = parse_url(url);
    if (!u.valid) return {};
    return request(HttpMethod::GET, u.host, u.port, u.path, {}, {}, true, u.tls);
}

ClientResponse HttpClient::post(std::string_view url, std::string_view body,
                                std::string_view content_type) noexcept {
    ParsedUrl u = parse_url(url);
    if (!u.valid) return {};
    return request(HttpMethod::POST, u.host, u.port, u.path, body, content_type, true, u.tls);
}

ClientResponse HttpClient::put(std::string_view url, std::string_view body,
                               std::string_view content_type) noexcept {
    ParsedUrl u = parse_url(url);
    if (!u.valid) return {};
    return request(HttpMethod::PUT, u.host, u.port, u.path, body, content_type, true, u.tls);
}

ClientResponse HttpClient::head(std::string_view url) noexcept {
    ParsedUrl u = parse_url(url);
    if (!u.valid) return {};
    return request(HttpMethod::HEAD, u.host, u.port, u.path, {}, {}, true, u.tls);
}

ClientResponse HttpClient::del(std::string_view url) noexcept {
    ParsedUrl u = parse_url(url);
    if (!u.valid) return {};
    return request(HttpMethod::DELETE_, u.host, u.port, u.path, {}, {}, true, u.tls);
}

} // namespace chttp
