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
    if (tls_session_) {
        tls_session_->shutdown();
        flush_tls_out();
        tls_session_.reset();
    }
    sock_.close();
    using_tls_ = false;
    connected_host_.clear();
    connected_port_ = 0;
    recv_buf_.clear();
}

bool HttpClient::flush_tls_out() noexcept {
    if (!tls_session_) return true;
    std::uint8_t buf[16384];
    for (;;) {
        const std::size_t n = tls_session_->drain_encrypted(buf, sizeof(buf));
        if (n == 0) break;
        std::size_t off = 0;
        while (off < n) {
            std::size_t s = 0;
            if (sock_.send_some(buf + off, n - off, s) != IoResult::Ok) return false;
            off += s;
        }
    }
    return true;
}

bool HttpClient::ensure_connected(std::string_view host, std::uint16_t port, bool use_tls) noexcept {
    if (sock_.valid() && connected_host_ == host && connected_port_ == port && using_tls_ == use_tls) {
        return true;
    }
    disconnect();
    net_init();
    sock_ = TcpSocket::connect_tcp(host, port, timeout_ms_, false);
    if (!sock_.valid()) return false;

    if (use_tls) {
        if (!tls_ctx_.valid()) {
            if (!tls_ctx_.init_client(verify_tls_, false)) {
                disconnect();
                return false;
            }
        }
        tls_session_ = std::make_unique<TlsSession>(tls_ctx_, host);
        if (!tls_session_->valid()) {
            disconnect();
            return false;
        }
        std::uint8_t tmp[16384];
        for (;;) {
            TlsStatus st = tls_session_->do_handshake();
            if (!flush_tls_out()) {
                disconnect();
                return false;
            }
            if (st == TlsStatus::Ok) break;
            if (st == TlsStatus::WantRead) {
                std::size_t nr = 0;
                if (sock_.recv_some(tmp, sizeof(tmp), nr) != IoResult::Ok) {
                    disconnect();
                    return false;
                }
                tls_session_->feed_encrypted(tmp, nr);
            } else if (st == TlsStatus::WantWrite) {
                continue;
            } else {
                disconnect();
                return false;
            }
        }
    }

    using_tls_ = use_tls;
    connected_host_ = std::string(host);
    connected_port_ = port;
    return true;
}

bool HttpClient::send_bytes(const std::uint8_t* data, std::size_t len) noexcept {
    if (!using_tls_) {
        std::size_t sent_total = 0;
        while (sent_total < len) {
            std::size_t n = 0;
            if (sock_.send_some(data + sent_total, len - sent_total, n) != IoResult::Ok) return false;
            sent_total += n;
        }
        return true;
    }

    std::size_t off = 0;
    while (off < len) {
        std::size_t nw = 0;
        TlsStatus st = tls_session_->write(data + off, len - off, nw);
        if (!flush_tls_out()) return false;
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

IoResult HttpClient::recv_bytes(std::uint8_t* dst, std::size_t cap, std::size_t& out_read) noexcept {
    out_read = 0;
    if (!using_tls_) {
        return sock_.recv_some(dst, cap, out_read);
    }

    std::uint8_t enc_tmp[16384];
    for (;;) {
        TlsStatus st = tls_session_->read(dst, cap, out_read);
        if (st == TlsStatus::Ok) return IoResult::Ok;
        if (st == TlsStatus::Closed) return IoResult::Eof;
        if (st == TlsStatus::WantRead) {
            std::size_t nr = 0;
            IoResult r = sock_.recv_some(enc_tmp, sizeof(enc_tmp), nr);
            if (r != IoResult::Ok) return r;
            tls_session_->feed_encrypted(enc_tmp, nr);
            continue;
        }
        if (st == TlsStatus::WantWrite) {
            if (!flush_tls_out()) return IoResult::Error;
            continue;
        }
        return IoResult::Error;
    }
}

ClientResponse HttpClient::request(HttpMethod method,
                                   std::string_view host,
                                   std::uint16_t port,
                                   std::string_view path,
                                   std::string_view body,
                                   std::string_view content_type,
                                   bool keep_alive,
                                   bool use_tls) noexcept {
    ClientResponse resp;
    if (!ensure_connected(host, port, use_tls)) return resp;

    std::string host_hdr(host);
    if ((!use_tls && port != 80) || (use_tls && port != 443)) {
        host_hdr.push_back(':');
        host_hdr.append(std::to_string(port));
    }

    const std::size_t est = body.size() + path.size() + host_hdr.size() + 256;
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
    std::string_view wire = builder.build_request(method, path, host_hdr, body, content_type, keep_alive);
    if (wire.empty()) return resp;

    if (!send_bytes(reinterpret_cast<const std::uint8_t*>(wire.data()), wire.size())) {
        disconnect();
        return resp;
    }

    recv_buf_.clear();
    std::uint8_t tmp[16384];
    for (;;) {
        std::size_t nread = 0;
        IoResult r = recv_bytes(tmp, sizeof(tmp), nread);
        if (r == IoResult::Ok) {
            recv_buf_.append(reinterpret_cast<const char*>(tmp), nread);
        } else if (r == IoResult::Eof) {
            break;
        } else {
            disconnect();
            return resp;
        }

        HttpResponseView view;
        std::size_t consumed = 0;
        ParseResult pr = Http1Parser::parse_response(recv_buf_, view, consumed);
        if (pr == ParseResult::Complete) {
            resp.ok = true;
            resp.status_code = view.status_code;
            resp.content_type = std::string(view.get_header("Content-Type"));
            // Raw header block (status line + headers, through the blank line).
            if (const std::size_t he = recv_buf_.find("\r\n\r\n"); he != std::string::npos) {
                resp.raw_headers = recv_buf_.substr(0, he + 4);
            }
            if (view.chunked) {
                std::string decoded(view.body.size(), '\0');
                std::size_t dlen = 0, dcons = 0;
                const ParseResult cr = Http1Parser::decode_chunked(view.body, decoded.data(), decoded.size(), dlen, dcons);
                if (cr == ParseResult::Complete) {
                    decoded.resize(dlen);
                    resp.body = std::move(decoded);
                } else if (cr == ParseResult::Incomplete) {
                    continue;
                } else {
                    disconnect();
                    return resp;
                }
            } else {
                resp.body = std::string(view.body);
            }
            if (!keep_alive || !view.keep_alive) {
                disconnect();
            }
            return resp;
        }
        if (pr == ParseResult::Error) {
            disconnect();
            return resp;
        }
    }

    disconnect();
    return resp;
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

} // namespace chttp
