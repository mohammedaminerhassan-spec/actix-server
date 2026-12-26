#include "chttp/http/http2_session.hpp"

#include <charconv>
#include <cstring>

namespace chttp::h2 {

Session::Session(Role role, Settings local) noexcept
    : role_(role)
    , local_settings_(local)
    , hpack_enc_(local.header_table_size)
    , hpack_dec_(local.header_table_size) {
    if (role_ == Role::Server) {
        next_stream_id_ = 2;
    } else {
        next_stream_id_ = 1;
        preface_received_ = true;
    }
}

void Session::append_out(const std::uint8_t* data, std::size_t len) noexcept {
    if (len == 0) return;
    out_buf_.insert(out_buf_.end(), data, data + len);
}

void Session::consume_out(std::size_t n) noexcept {
    if (n >= out_buf_.size() - out_off_) {
        out_buf_.clear();
        out_off_ = 0;
    } else if (n > 0) {
        out_off_ += n;
        if (out_off_ > 4096 && out_off_ * 2 >= out_buf_.size()) {
            out_buf_.erase(out_buf_.begin(), out_buf_.begin() + static_cast<std::ptrdiff_t>(out_off_));
            out_off_ = 0;
        }
    }
}

void Session::start() noexcept {
    if (role_ == Role::Client) {
        append_out(reinterpret_cast<const std::uint8_t*>(kClientPreface.data()), kClientPreface.size());
    }
    std::uint8_t frame[64];
    const std::size_t n = write_settings_frame(frame, sizeof(frame), local_settings_, false);
    if (n > 0) append_out(frame, n);
}

bool Session::feed(const std::uint8_t* data, std::size_t len) noexcept {
    if (closed_) return false;
    if (len > 0) {
        in_buf_.insert(in_buf_.end(), data, data + len);
    }

    std::size_t pos = in_off_;

    // Server must validate RFC 9113 client connection preface first
    if (!preface_received_) {
        if (in_buf_.size() - pos < kClientPreface.size()) return true;
        if (std::memcmp(in_buf_.data() + pos, kClientPreface.data(), kClientPreface.size()) != 0) {
            send_goaway(ErrorCode::ProtocolError);
            closed_ = true;
            return false;
        }
        preface_received_ = true;
        pos += kClientPreface.size();
    }

    while (in_buf_.size() - pos >= 9 && !closed_) {
        FrameHeader hdr;
        if (!parse_frame_header(in_buf_.data() + pos, in_buf_.size() - pos, hdr)) {
            break;
        }
        if (hdr.length > local_settings_.max_frame_size) {
            send_goaway(ErrorCode::FrameSizeError);
            closed_ = true;
            return false;
        }
        if (in_buf_.size() - pos < 9 + hdr.length) {
            break; // wait for complete frame payload
        }
        handle_frame(hdr, in_buf_.data() + pos + 9);
        pos += 9 + hdr.length;
    }

    in_off_ = pos;
    if (in_off_ >= in_buf_.size()) {
        in_buf_.clear();
        in_off_ = 0;
    } else if (in_off_ > 4096 && in_off_ * 2 >= in_buf_.size()) {
        in_buf_.erase(in_buf_.begin(), in_buf_.begin() + static_cast<std::ptrdiff_t>(in_off_));
        in_off_ = 0;
    }
    return !closed_;
}

void Session::handle_frame(const FrameHeader& hdr, const std::uint8_t* payload) noexcept {
    switch (hdr.type) {
        case FrameType::Settings:     handle_settings(hdr, payload); break;
        case FrameType::Headers:      handle_headers(hdr, payload); break;
        case FrameType::Data:         handle_data(hdr, payload); break;
        case FrameType::Ping:         handle_ping(hdr, payload); break;
        case FrameType::WindowUpdate: handle_window_update(hdr, payload); break;
        case FrameType::RstStream:    handle_rst_stream(hdr, payload); break;
        case FrameType::GoAway:       closed_ = true; break;
        default: break; // ignore unknown extension frames per RFC 9113
    }
}

void Session::handle_settings(const FrameHeader& hdr, const std::uint8_t* payload) noexcept {
    if (hdr.flags & kFlagAck) return;
    if (hdr.length % 6 != 0) {
        send_goaway(ErrorCode::FrameSizeError);
        closed_ = true;
        return;
    }
    for (std::uint32_t i = 0; i < hdr.length; i += 6) {
        const std::uint16_t id = (static_cast<std::uint16_t>(payload[i]) << 8) | payload[i + 1];
        const std::uint32_t val =
            (static_cast<std::uint32_t>(payload[i + 2]) << 24) |
            (static_cast<std::uint32_t>(payload[i + 3]) << 16) |
            (static_cast<std::uint32_t>(payload[i + 4]) << 8)  |
             static_cast<std::uint32_t>(payload[i + 5]);
        switch (id) {
            case 0x1: peer_settings_.header_table_size = val; hpack_enc_.set_max_table_bytes(val); break;
            case 0x2: peer_settings_.enable_push = val; break;
            case 0x3: peer_settings_.max_concurrent_streams = val; break;
            case 0x4:
                if (val > 0x7FFFFFFFu) {
                    send_goaway(ErrorCode::FlowControlError);
                    closed_ = true;
                    return;
                }
                peer_settings_.initial_window_size = val;
                break;
            case 0x5:
                if (val < 16384u || val > 16777215u) {
                    send_goaway(ErrorCode::ProtocolError);
                    closed_ = true;
                    return;
                }
                peer_settings_.max_frame_size = val;
                break;
            case 0x6: peer_settings_.max_header_list_size = val; break;
            default: break;
        }
    }
    std::uint8_t ack[9];
    const std::size_t n = write_settings_frame(ack, sizeof(ack), local_settings_, true);
    if (n > 0) append_out(ack, n);
}

void Session::handle_headers(const FrameHeader& hdr, const std::uint8_t* payload) noexcept {
    if (hdr.stream_id == 0) {
        send_goaway(ErrorCode::ProtocolError);
        closed_ = true;
        return;
    }

    const std::uint8_t* block = payload;
    std::size_t block_len = hdr.length;

    // Strip optional padding
    if (hdr.flags & kFlagPadded) {
        if (block_len < 1) return;
        const std::size_t pad = block[0];
        block += 1;
        block_len -= 1;
        if (pad > block_len) return;
        block_len -= pad;
    }
    // Strip optional priority (5 bytes)
    if (hdr.flags & kFlagPriority) {
        if (block_len < 5) return;
        block += 5;
        block_len -= 5;
    }

    auto [it, inserted] = streams_.try_emplace(hdr.stream_id);
    if (inserted && streams_.size() > local_settings_.max_concurrent_streams) {
        streams_.erase(it);
        std::uint8_t rst[13];
        if (write_rst_stream(rst, sizeof(rst), hdr.stream_id, ErrorCode::RefusedStream) == 13) {
            append_out(rst, 13);
        }
        return;
    }

    auto& sb = it->second;
    sb.meta.id = hdr.stream_id;
    sb.meta.state = StreamState::Open;
    if (hdr.stream_id > last_stream_id_) last_stream_id_ = hdr.stream_id;

    HeaderList decoded;
    if (!hpack_dec_.decode(block, block_len, decoded, sb.scratch)) {
        send_goaway(ErrorCode::CompressionError);
        closed_ = true;
        return;
    }

    sb.req.reset();
    for (const auto& h : decoded) {
        if (h.name == ":method") {
            sb.req.method = parse_method(h.value);
        } else if (h.name == ":path") {
            sb.req.target = h.value;
            const std::size_t q = h.value.find('?');
            if (q != std::string_view::npos) {
                sb.req.path = h.value.substr(0, q);
                sb.req.query = h.value.substr(q + 1);
            } else {
                sb.req.path = h.value;
            }
        } else {
            if (!sb.req.headers.push_back(h)) {
                send_goaway(ErrorCode::EnhanceYourCalm);
                closed_ = true;
                return;
            }
        }
    }

    sb.headers_done = (hdr.flags & kFlagEndHeaders) != 0;
    if (hdr.flags & kFlagEndStream) {
        sb.meta.state = StreamState::HalfClosedRemote;
        if (role_ == Role::Server && on_request_) {
            Response resp;
            sb.req.body = sb.body;
            on_request_(hdr.stream_id, sb.req, resp);
            send_response(hdr.stream_id, resp.status_code, resp.content_type, resp.body());
        }
        streams_.erase(hdr.stream_id);
    }
}

void Session::handle_data(const FrameHeader& hdr, const std::uint8_t* payload) noexcept {
    auto it = streams_.find(hdr.stream_id);
    if (it == streams_.end()) return;

    auto& sb = it->second;
    const std::uint8_t* data = payload;
    std::size_t dlen = hdr.length;
    if (hdr.flags & kFlagPadded) {
        if (dlen < 1) return;
        const std::size_t pad = data[0];
        data += 1;
        dlen -= 1;
        if (pad > dlen) return;
        dlen -= pad;
    }

    if (sb.body.size() > max_body_size_ || dlen > max_body_size_ - sb.body.size()) {
        std::uint8_t rst[13];
        if (write_rst_stream(rst, sizeof(rst), hdr.stream_id, ErrorCode::Cancel) == 13) {
            append_out(rst, 13);
        }
        streams_.erase(it);
        return;
    }
    sb.body.append(reinterpret_cast<const char*>(data), dlen);

    // Send connection + stream WINDOW_UPDATE to maintain throughput
    if (dlen > 0) {
        std::uint8_t wu[13];
        if (write_window_update(wu, sizeof(wu), 0, static_cast<std::uint32_t>(dlen)) == 13) {
            append_out(wu, 13);
        }
        if (write_window_update(wu, sizeof(wu), hdr.stream_id, static_cast<std::uint32_t>(dlen)) == 13) {
            append_out(wu, 13);
        }
    }

    if (hdr.flags & kFlagEndStream) {
        sb.meta.state = StreamState::HalfClosedRemote;
        if (role_ == Role::Server && on_request_) {
            Response resp;
            sb.req.body = sb.body;
            on_request_(hdr.stream_id, sb.req, resp);
            send_response(hdr.stream_id, resp.status_code, resp.content_type, resp.body());
        }
        streams_.erase(it);
    }
}

void Session::handle_ping(const FrameHeader& hdr, const std::uint8_t* payload) noexcept {
    if (hdr.length != 8) return;
    if (hdr.flags & kFlagAck) return;
    std::uint8_t pong[17];
    if (write_ping_frame(pong, sizeof(pong), payload, true) == 17) {
        append_out(pong, 17);
    }
}

void Session::handle_window_update(const FrameHeader& hdr, const std::uint8_t* payload) noexcept {
    if (hdr.length != 4) {
        send_goaway(ErrorCode::FrameSizeError);
        closed_ = true;
        return;
    }
    const std::uint32_t inc =
        ((static_cast<std::uint32_t>(payload[0]) << 24) |
         (static_cast<std::uint32_t>(payload[1]) << 16) |
         (static_cast<std::uint32_t>(payload[2]) << 8)  |
          static_cast<std::uint32_t>(payload[3])) & 0x7FFFFFFFu;
    if (inc == 0) {
        send_goaway(ErrorCode::ProtocolError);
        closed_ = true;
        return;
    }
    if (hdr.stream_id == 0) {
        const std::int64_t next = static_cast<std::int64_t>(conn_send_window_) + inc;
        if (next > 0x7FFFFFFFLL) {
            send_goaway(ErrorCode::FlowControlError);
            closed_ = true;
            return;
        }
        conn_send_window_ = static_cast<std::int32_t>(next);
    } else {
        auto it = streams_.find(hdr.stream_id);
        if (it != streams_.end()) {
            const std::int64_t next = static_cast<std::int64_t>(it->second.meta.send_window) + inc;
            if (next > 0x7FFFFFFFLL) {
                std::uint8_t rst[13];
                if (write_rst_stream(rst, sizeof(rst), hdr.stream_id, ErrorCode::FlowControlError) == 13) {
                    append_out(rst, 13);
                }
                streams_.erase(it);
                return;
            }
            it->second.meta.send_window = static_cast<std::int32_t>(next);
        }
    }
}

void Session::handle_rst_stream(const FrameHeader& hdr, const std::uint8_t*) noexcept {
    streams_.erase(hdr.stream_id);
}

bool Session::send_response(std::uint32_t stream_id, int status_code,
                            std::string_view content_type, std::string_view body) noexcept {
    char status_str[12];
    const auto [sp, sec] = std::to_chars(status_str, status_str + sizeof(status_str), status_code);
    (void)sec;
    char len_str[24];
    const auto [lp, lec] = std::to_chars(len_str, len_str + sizeof(len_str), body.size());
    (void)lec;

    Header hdrs[3] = {
        {":status", {status_str, static_cast<std::size_t>(sp - status_str)}},
        {"content-type", content_type},
        {"content-length", {len_str, static_cast<std::size_t>(lp - len_str)}}
    };

    std::uint8_t hpack_buf[512];
    const std::size_t hlen = hpack_enc_.encode(hdrs, 3, hpack_buf, sizeof(hpack_buf));
    if (hlen == 0) return false;

    std::uint8_t frame_hdr_buf[512 + 9];
    const bool no_body = body.empty();
    const std::size_t fn = write_headers_frame(frame_hdr_buf, sizeof(frame_hdr_buf),
                                               stream_id, hpack_buf, hlen, true, no_body);
    if (fn == 0) return false;
    append_out(frame_hdr_buf, fn);

    if (!no_body) {
        const std::size_t max_frame = peer_settings_.max_frame_size > 0
                                          ? peer_settings_.max_frame_size
                                          : kH2MaxFrameSize;
        std::size_t off = 0;
        while (off < body.size()) {
            const std::size_t chunk = (body.size() - off) < max_frame ? (body.size() - off) : max_frame;
            const bool is_last = (off + chunk == body.size());
            std::uint8_t hdr9[9];
            write_frame_header(hdr9, {static_cast<std::uint32_t>(chunk), FrameType::Data,
                                      is_last ? kFlagEndStream : kFlagNone, stream_id});
            append_out(hdr9, 9);
            append_out(reinterpret_cast<const std::uint8_t*>(body.data() + off), chunk);
            off += chunk;
        }
    }
    return true;
}

std::uint32_t Session::send_request(HttpMethod method, std::string_view authority,
                                    std::string_view path, std::string_view scheme,
                                    std::string_view body, std::string_view content_type) noexcept {
    const std::uint32_t sid = next_stream_id_;
    next_stream_id_ += 2;

    Header hdrs[6];
    std::size_t hcount = 0;
    hdrs[hcount++] = {":method", method_to_string(method)};
    hdrs[hcount++] = {":scheme", scheme};
    hdrs[hcount++] = {":authority", authority};
    hdrs[hcount++] = {":path", path.empty() ? std::string_view("/") : path};
    if (!content_type.empty()) hdrs[hcount++] = {"content-type", content_type};

    std::uint8_t hpack_buf[1024];
    const std::size_t hlen = hpack_enc_.encode(hdrs, hcount, hpack_buf, sizeof(hpack_buf));
    if (hlen == 0) return 0;

    std::uint8_t frame_buf[1024 + 9];
    const bool no_body = body.empty();
    const std::size_t fn = write_headers_frame(frame_buf, sizeof(frame_buf),
                                               sid, hpack_buf, hlen, true, no_body);
    if (fn == 0) return 0;
    append_out(frame_buf, fn);

    if (!no_body) {
        const std::size_t max_frame = peer_settings_.max_frame_size > 0
                                          ? peer_settings_.max_frame_size
                                          : kH2MaxFrameSize;
        std::size_t off = 0;
        while (off < body.size()) {
            const std::size_t chunk = (body.size() - off) < max_frame ? (body.size() - off) : max_frame;
            const bool is_last = (off + chunk == body.size());
            std::uint8_t hdr9[9];
            write_frame_header(hdr9, {static_cast<std::uint32_t>(chunk), FrameType::Data,
                                      is_last ? kFlagEndStream : kFlagNone, sid});
            append_out(hdr9, 9);
            append_out(reinterpret_cast<const std::uint8_t*>(body.data() + off), chunk);
            off += chunk;
        }
    }
    return sid;
}

void Session::send_goaway(ErrorCode code) noexcept {
    std::uint8_t buf[17];
    if (write_goaway(buf, sizeof(buf), last_stream_id_, code) == 17) {
        append_out(buf, 17);
    }
}

} // namespace chttp::h2
