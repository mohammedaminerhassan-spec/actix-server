#include "chttp/ws/ws_client.hpp"
#include "chttp/http/http1_parser.hpp"

#include <cstring>
#include <random>

namespace chttp::ws {

namespace {

std::string make_random_ws_key() noexcept {
    static constexpr char kB64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::uint8_t raw[16]{};
    std::random_device rd;
    for (int i = 0; i < 4; ++i) {
        const std::uint32_t v = rd();
        std::memcpy(raw + i * 4, &v, 4);
    }
    std::string out;
    out.reserve(24);
    for (std::size_t i = 0; i < 16; i += 3) {
        const std::uint32_t a = raw[i];
        const std::uint32_t b = (i + 1 < 16) ? raw[i + 1] : 0;
        const std::uint32_t c = (i + 2 < 16) ? raw[i + 2] : 0;
        const std::uint32_t n = (a << 16) | (b << 8) | c;
        out.push_back(kB64[(n >> 18) & 0x3F]);
        out.push_back(kB64[(n >> 12) & 0x3F]);
        out.push_back((i + 1 < 16) ? kB64[(n >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < 16) ? kB64[n & 0x3F] : '=');
    }
    return out;
}

} // namespace

bool WsClient::send_all(const std::uint8_t* data, std::size_t len) noexcept {
    std::size_t sent = 0;
    while (sent < len) {
        std::size_t n = 0;
        IoResult r = sock_.send_some(data + sent, len - sent, n);
        if (r != IoResult::Ok) return false;
        sent += n;
    }
    return true;
}

bool WsClient::connect(std::string_view host, std::uint16_t port, std::string_view path) noexcept {
    close();
    net_init();
    sock_ = TcpSocket::connect_tcp(host, port, timeout_ms_, false);
    if (!sock_.valid()) return false;
    sock_.set_recv_timeout_ms(timeout_ms_);
    sock_.set_send_timeout_ms(timeout_ms_);

    const std::string client_key = make_random_ws_key();
    const std::string expected_accept = compute_accept_key(client_key);
    // Seed masking PRNG per connection (RFC 6455 §10.3).
    {
        std::random_device rd;
        mask_seq_ = rd();
        if (mask_seq_ == 0) mask_seq_ = 0x13579BDFu;
    }

    std::string req;
    req.reserve(256);
    req.append("GET ").append(path.empty() ? std::string_view("/") : path).append(" HTTP/1.1\r\n");
    req.append("Host: ").append(host);
    if (port != 80) {
        req.push_back(':');
        req.append(std::to_string(port));
    }
    req.append("\r\nUpgrade: websocket\r\n"
               "Connection: Upgrade\r\n"
               "Sec-WebSocket-Key: ").append(client_key).append("\r\n"
               "Sec-WebSocket-Version: 13\r\n\r\n");

    if (!send_all(reinterpret_cast<const std::uint8_t*>(req.data()), req.size())) {
        close();
        return false;
    }

    recv_buf_.clear();
    recv_off_ = 0;
    std::uint8_t tmp[4096];
    for (;;) {
        std::size_t nread = 0;
        IoResult r = sock_.recv_some(tmp, sizeof(tmp), nread);
        if (r != IoResult::Ok) {
            close();
            return false;
        }
        recv_buf_.insert(recv_buf_.end(), tmp, tmp + nread);

        HttpResponseView resp;
        std::size_t consumed = 0;
        std::string_view sv(reinterpret_cast<const char*>(recv_buf_.data()), recv_buf_.size());
        ParseResult pr = Http1Parser::parse_response(sv, resp, consumed);
        if (pr == ParseResult::Incomplete) continue;
        if (pr != ParseResult::Complete || resp.status_code != 101) {
            close();
            return false;
        }
        if (resp.get_header("Sec-WebSocket-Accept") != expected_accept ||
            !simd::eq_icase_lower_lit(resp.get_header("Upgrade"), "websocket")) {
            close();
            return false;
        }
        const std::string_view chdr = resp.get_header("Connection");
        if (!simd::eq_icase_lower_lit(chdr, "upgrade") &&
            chdr.find("Upgrade") == std::string_view::npos &&
            chdr.find("upgrade") == std::string_view::npos) {
            close();
            return false;
        }
        // Preserve any trailing WebSocket bytes sent immediately after 101
        recv_off_ = consumed;
        if (recv_off_ >= recv_buf_.size()) {
            recv_buf_.clear();
            recv_off_ = 0;
        }
        open_ = true;
        return true;
    }
}

bool WsClient::send_raw_frame(Opcode op, const void* data, std::size_t len) noexcept {
    if (!open_) return false;
    // Fast xorshift32 mask key (RFC 6455 client masking)
    mask_seq_ ^= mask_seq_ << 13;
    mask_seq_ ^= mask_seq_ >> 17;
    mask_seq_ ^= mask_seq_ << 5;
    std::uint8_t key[4];
    std::memcpy(key, &mask_seq_, 4);

    const std::size_t need = len + 16;
    if (send_buf_.size() < need) send_buf_.resize(need);
    const std::size_t flen = encode_frame(send_buf_.data(), send_buf_.size(), op, data, len, true, true, key);
    if (flen == 0) return false;
    return send_all(send_buf_.data(), flen);
}

bool WsClient::send_text(std::string_view text) noexcept {
    return send_raw_frame(Opcode::Text, text.data(), text.size());
}

bool WsClient::send_binary(const void* data, std::size_t len) noexcept {
    return send_raw_frame(Opcode::Binary, data, len);
}

bool WsClient::send_ping(std::string_view payload) noexcept {
    return send_raw_frame(Opcode::Ping, payload.data(), payload.size() < 125 ? payload.size() : 125);
}

bool WsClient::recv_message(Opcode& out_opcode, std::string& out_payload) noexcept {
    if (!open_) return false;
    std::uint8_t tmp[8192];
    // Fragmented-message reassembly state (RFC 6455 §5.4): this call loops
    // until one complete message is assembled, so locals suffice.
    std::string frag;
    Opcode frag_opcode = Opcode::Text;
    bool in_frag = false;
    constexpr std::size_t kMaxMessageSize = 16 * 1024 * 1024;

    for (;;) {
        if (recv_off_ < recv_buf_.size()) {
            Frame f;
            std::size_t consumed = 0;
            DecodeStatus st = decode_frame(recv_buf_.data() + recv_off_, recv_buf_.size() - recv_off_, f, consumed, true);
            if (st == DecodeStatus::Error) {
                close();
                return false;
            }
            if (st == DecodeStatus::Complete) {
                recv_off_ += consumed;
                if (recv_off_ == recv_buf_.size()) {
                    recv_buf_.clear();
                    recv_off_ = 0;
                } else if (recv_off_ > 4096 && recv_off_ * 2 >= recv_buf_.size()) {
                    recv_buf_.erase(recv_buf_.begin(), recv_buf_.begin() + static_cast<std::ptrdiff_t>(recv_off_));
                    recv_off_ = 0;
                }
                if (f.opcode == Opcode::Close) {
                    close();
                    return false;
                }
                if (f.opcode == Opcode::Ping) {
                    send_raw_frame(Opcode::Pong, f.payload, f.payload_len < 125 ? f.payload_len : 125);
                    continue;
                }
                if (f.opcode == Opcode::Pong) {
                    continue;
                }
                if (f.opcode == Opcode::Continuation) {
                    if (!in_frag || frag.size() > kMaxMessageSize ||
                        f.payload_len > kMaxMessageSize - frag.size()) {
                        close();
                        return false;
                    }
                    frag.append(reinterpret_cast<const char*>(f.payload), f.payload_len);
                    if (!f.fin) continue;
                    if (frag_opcode == Opcode::Text && !validate_utf8(frag)) {
                        close();
                        return false;
                    }
                    out_opcode = frag_opcode;
                    out_payload = std::move(frag);
                    return true;
                }
                if (in_frag) { // new data frame inside a fragmented message
                    close();
                    return false;
                }
                if (!f.fin) {
                    if (f.payload_len > kMaxMessageSize) {
                        close();
                        return false;
                    }
                    in_frag = true;
                    frag_opcode = f.opcode;
                    frag.assign(reinterpret_cast<const char*>(f.payload), f.payload_len);
                    continue;
                }
                if (f.opcode == Opcode::Text && !validate_utf8(f.as_text())) {
                    close();
                    return false;
                }
                out_opcode = f.opcode;
                out_payload.assign(reinterpret_cast<const char*>(f.payload), f.payload_len);
                return true;
            }
        }

        if (recv_off_ > 0 && recv_buf_.size() > 8192) {
            recv_buf_.erase(recv_buf_.begin(), recv_buf_.begin() + static_cast<std::ptrdiff_t>(recv_off_));
            recv_off_ = 0;
        }

        std::size_t nread = 0;
        IoResult r = sock_.recv_some(tmp, sizeof(tmp), nread);
        if (r != IoResult::Ok) {
            close();
            return false;
        }
        recv_buf_.insert(recv_buf_.end(), tmp, tmp + nread);
    }
}

void WsClient::close() noexcept {
    if (open_) {
        send_raw_frame(Opcode::Close, nullptr, 0);
        open_ = false;
    }
    sock_.close();
    recv_buf_.clear();
    recv_off_ = 0;
}

} // namespace chttp::ws
