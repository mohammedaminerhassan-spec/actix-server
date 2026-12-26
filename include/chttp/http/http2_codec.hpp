#pragma once

#include "chttp/core/config.hpp"
#include "chttp/http/http_types.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

namespace chttp::h2 {

// RFC 9113 Connection Preface (24 bytes)
inline constexpr std::string_view kClientPreface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

enum class FrameType : std::uint8_t {
    Data         = 0x0,
    Headers      = 0x1,
    Priority     = 0x2,
    RstStream    = 0x3,
    Settings     = 0x4,
    PushPromise  = 0x5,
    Ping         = 0x6,
    GoAway       = 0x7,
    WindowUpdate = 0x8,
    Continuation = 0x9
};

enum FrameFlags : std::uint8_t {
    kFlagNone       = 0x0,
    kFlagEndStream  = 0x1,
    kFlagAck        = 0x1,
    kFlagEndHeaders = 0x4,
    kFlagPadded     = 0x8,
    kFlagPriority   = 0x20
};

enum class ErrorCode : std::uint32_t {
    NoError            = 0x0,
    ProtocolError      = 0x1,
    InternalError      = 0x2,
    FlowControlError   = 0x3,
    SettingsTimeout    = 0x4,
    StreamClosed       = 0x5,
    FrameSizeError     = 0x6,
    RefusedStream      = 0x7,
    Cancel             = 0x8,
    CompressionError   = 0x9,
    ConnectError       = 0xa,
    EnhanceYourCalm    = 0xb,
    InadequateSecurity = 0xc,
    Http11Required     = 0xd
};

struct FrameHeader {
    std::uint32_t length    = 0;   // 24-bit payload length
    FrameType     type      = FrameType::Data;
    std::uint8_t  flags     = 0;
    std::uint32_t stream_id = 0;   // 31-bit stream ID
};

struct Settings {
    std::uint32_t header_table_size      = kH2HeaderTableSize;
    std::uint32_t enable_push            = 0;
    std::uint32_t max_concurrent_streams = 128;
    std::uint32_t initial_window_size    = 65535;
    std::uint32_t max_frame_size         = kH2MaxFrameSize;
    std::uint32_t max_header_list_size   = 16384;
};

// ============================================================================
// Binary Frame Parser & Serializer (Zero-Copy, 9-byte Header)
// ============================================================================
[[nodiscard]] bool parse_frame_header(const std::uint8_t* data, std::size_t len, FrameHeader& out) noexcept;
void write_frame_header(std::uint8_t out[9], const FrameHeader& hdr) noexcept;

std::size_t write_settings_frame(std::uint8_t* dst, std::size_t cap, const Settings& s, bool ack = false) noexcept;
std::size_t write_ping_frame(std::uint8_t* dst, std::size_t cap, const std::uint8_t opaque[8], bool ack = false) noexcept;
std::size_t write_window_update(std::uint8_t* dst, std::size_t cap, std::uint32_t stream_id, std::uint32_t inc) noexcept;
std::size_t write_rst_stream(std::uint8_t* dst, std::size_t cap, std::uint32_t stream_id, ErrorCode code) noexcept;
std::size_t write_goaway(std::uint8_t* dst, std::size_t cap, std::uint32_t last_stream_id, ErrorCode code) noexcept;
std::size_t write_data_frame(std::uint8_t* dst, std::size_t cap, std::uint32_t stream_id,
                             const std::uint8_t* payload, std::size_t payload_len, bool end_stream) noexcept;
std::size_t write_headers_frame(std::uint8_t* dst, std::size_t cap, std::uint32_t stream_id,
                                const std::uint8_t* hpack_block, std::size_t hpack_len,
                                bool end_headers, bool end_stream) noexcept;

// ============================================================================
// HPACK Encoder / Decoder (Static Table + Strict-Capped Dynamic Table)
// ----------------------------------------------------------------------------
// RFC 7541 static table (61 entries) + bounded FIFO dynamic table so a single
// malicious HTTP/2 peer can NEVER blow up RAM usage.
// ============================================================================
class HpackCodec {
public:
    explicit HpackCodec(std::size_t max_table_bytes = kH2HeaderTableSize) noexcept
        : max_table_bytes_(max_table_bytes) {}

    // Encode headers as HPACK literal/indexed block into dst
    [[nodiscard]] std::size_t encode(const Header* headers, std::size_t count,
                                     std::uint8_t* dst, std::size_t cap) noexcept;

    // Decode HPACK block into out_headers (dynamic entries copied into scratch_out)
    [[nodiscard]] bool decode(const std::uint8_t* src, std::size_t len,
                              HeaderList& out_headers, std::string& scratch_out) noexcept;

    [[nodiscard]] std::size_t dynamic_table_bytes() const noexcept { return dynamic_bytes_; }
    [[nodiscard]] std::size_t dynamic_table_count() const noexcept { return dynamic_table_.size(); }
    void set_max_table_bytes(std::size_t bytes) noexcept;

private:
    struct DynEntry {
        std::string name;
        std::string value;
        std::size_t size() const noexcept { return name.size() + value.size() + 32; }
    };

    void add_dynamic(std::string_view name, std::string_view value) noexcept;
    [[nodiscard]] int find_static_exact(std::string_view name, std::string_view value) const noexcept;
    [[nodiscard]] int find_static_name(std::string_view name) const noexcept;

    std::size_t           max_table_bytes_;
    std::size_t           dynamic_bytes_ = 0;
    std::deque<DynEntry>  dynamic_table_;
};

// ============================================================================
// HTTP/2 Stream State Tracking (Lightweight Fixed Value)
// ============================================================================
enum class StreamState : std::uint8_t {
    Idle = 0,
    Open,
    HalfClosedRemote,
    HalfClosedLocal,
    Closed
};

struct Stream {
    std::uint32_t id              = 0;
    StreamState   state           = StreamState::Idle;
    std::int32_t  send_window     = 65535;
    std::int32_t  recv_window     = 65535;
    bool          end_headers     = false;
};

} // namespace chttp::h2
