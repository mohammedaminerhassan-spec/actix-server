#include "chttp/http/http2_codec.hpp"
#include "chttp/core/simd.hpp"

#include <cstring>

namespace chttp::h2 {

namespace {

// RFC 7541 Appendix A Static Table (1-indexed; entry 0 unused)
struct StaticEntry {
    std::string_view name;
    std::string_view value;
};

inline constexpr StaticEntry kStaticTable[] = {
    {"", ""},
    {":authority", ""},
    {":method", "GET"},
    {":method", "POST"},
    {":path", "/"},
    {":path", "/index.html"},
    {":scheme", "http"},
    {":scheme", "https"},
    {":status", "200"},
    {":status", "204"},
    {":status", "206"},
    {":status", "304"},
    {":status", "400"},
    {":status", "404"},
    {":status", "500"},
    {"accept-charset", ""},
    {"accept-encoding", "gzip, deflate"},
    {"accept-language", ""},
    {"accept-ranges", ""},
    {"accept", ""},
    {"access-control-allow-origin", ""},
    {"age", ""},
    {"allow", ""},
    {"authorization", ""},
    {"cache-control", ""},
    {"content-disposition", ""},
    {"content-encoding", ""},
    {"content-language", ""},
    {"content-length", ""},
    {"content-location", ""},
    {"content-range", ""},
    {"content-type", ""},
    {"cookie", ""},
    {"date", ""},
    {"etag", ""},
    {"expect", ""},
    {"expires", ""},
    {"from", ""},
    {"host", ""},
    {"if-match", ""},
    {"if-modified-since", ""},
    {"if-none-match", ""},
    {"if-range", ""},
    {"if-unmodified-since", ""},
    {"last-modified", ""},
    {"link", ""},
    {"location", ""},
    {"max-forwards", ""},
    {"proxy-authenticate", ""},
    {"proxy-authorization", ""},
    {"range", ""},
    {"referer", ""},
    {"refresh", ""},
    {"retry-after", ""},
    {"server", ""},
    {"set-cookie", ""},
    {"strict-transport-security", ""},
    {"transfer-encoding", ""},
    {"user-agent", ""},
    {"vary", ""},
    {"via", ""},
    {"www-authenticate", ""}
};

inline constexpr std::size_t kStaticTableSize = sizeof(kStaticTable) / sizeof(kStaticTable[0]) - 1;

CHTTP_FORCE_INLINE std::uint32_t read_u24_be(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 16) |
           (static_cast<std::uint32_t>(p[1]) << 8)  |
            static_cast<std::uint32_t>(p[2]);
}

CHTTP_FORCE_INLINE std::uint32_t read_u32_be(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint32_t>(p[0]) << 24) |
           (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8)  |
            static_cast<std::uint32_t>(p[3]);
}

CHTTP_FORCE_INLINE void write_u16_be(std::uint8_t* p, std::uint16_t v) noexcept {
    p[0] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    p[1] = static_cast<std::uint8_t>(v & 0xFF);
}

CHTTP_FORCE_INLINE void write_u24_be(std::uint8_t* p, std::uint32_t v) noexcept {
    p[0] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<std::uint8_t>(v & 0xFF);
}

CHTTP_FORCE_INLINE void write_u32_be(std::uint8_t* p, std::uint32_t v) noexcept {
    p[0] = static_cast<std::uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<std::uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<std::uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<std::uint8_t>(v & 0xFF);
}

// HPACK integer encoding (RFC 7541 Section 5.1)
std::size_t encode_int(std::uint8_t* dst, std::size_t cap, std::size_t value,
                       std::uint8_t prefix_bits, std::uint8_t prefix_mask) noexcept {
    if (cap == 0) return 0;
    const std::size_t max_prefix = (1u << prefix_bits) - 1u;
    if (value < max_prefix) {
        dst[0] = static_cast<std::uint8_t>(prefix_mask | value);
        return 1;
    }
    dst[0] = static_cast<std::uint8_t>(prefix_mask | max_prefix);
    value -= max_prefix;
    std::size_t pos = 1;
    while (value >= 128) {
        if (pos >= cap) return 0;
        dst[pos++] = static_cast<std::uint8_t>((value & 0x7F) | 0x80);
        value >>= 7;
    }
    if (pos >= cap) return 0;
    dst[pos++] = static_cast<std::uint8_t>(value);
    return pos;
}

bool decode_int(const std::uint8_t* src, std::size_t len, std::size_t& pos,
                std::uint8_t prefix_bits, std::size_t& out) noexcept {
    if (pos >= len) return false;
    const std::size_t max_prefix = (1u << prefix_bits) - 1u;
    std::size_t val = src[pos++] & max_prefix;
    if (val < max_prefix) {
        out = val;
        return true;
    }
    std::size_t shift = 0;
    while (pos < len) {
        const std::uint8_t b = src[pos++];
        val += static_cast<std::size_t>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) {
            out = val;
            return true;
        }
        shift += 7;
        if (shift > 28) return false;
    }
    return false;
}

std::size_t encode_str_raw(std::uint8_t* dst, std::size_t cap, std::string_view sv) noexcept {
    const std::size_t n = encode_int(dst, cap, sv.size(), 7, 0x00);
    if (n == 0 || n + sv.size() > cap) return 0;
    if (!sv.empty()) std::memcpy(dst + n, sv.data(), sv.size());
    return n + sv.size();
}

// RFC 7541 Appendix B Huffman code table (code, bit_length) for symbols 0..255
struct HuffSym {
    std::uint32_t code;
    std::uint8_t  len;
};

inline constexpr HuffSym kHuffTable[256] = {
    {0x1ff8,13},{0x7fffd8,23},{0xfffffe2,28},{0xfffffe3,28},{0xfffffe4,28},{0xfffffe5,28},{0xfffffe6,28},{0xfffffe7,28},
    {0xfffffe8,28},{0xffffea,24},{0x3ffffffc,30},{0xfffffe9,28},{0xfffffea,28},{0x3ffffffd,30},{0xfffffeb,28},{0xfffffec,28},
    {0xfffffed,28},{0xfffffee,28},{0xfffffef,28},{0xffffff0,28},{0xffffff1,28},{0xffffff2,28},{0x3ffffffe,30},{0xffffff3,28},
    {0xffffff4,28},{0xffffff5,28},{0xffffff6,28},{0xffffff7,28},{0xffffff8,28},{0xffffff9,28},{0xffffffa,28},{0xffffffb,28},
    {0x14,6},{0x3f8,10},{0x3f9,10},{0xffa,12},{0x1ff9,13},{0x15,6},{0xf8,8},{0x7fa,11},
    {0x3fa,10},{0x3fb,10},{0xf9,8},{0x7fb,11},{0xfa,8},{0x16,6},{0x17,6},{0x18,6},
    {0x0,5},{0x1,5},{0x2,5},{0x19,6},{0x1a,6},{0x1b,6},{0x1c,6},{0x1d,6},
    {0x1e,6},{0x1f,6},{0x5c,7},{0xfb,8},{0x7ffc,15},{0x20,6},{0xffb,12},{0x3fc,10},
    {0x1ffa,13},{0x21,6},{0x5d,7},{0x5e,7},{0x5f,7},{0x60,7},{0x61,7},{0x62,7},
    {0x63,7},{0x64,7},{0x65,7},{0x66,7},{0x67,7},{0x68,7},{0x69,7},{0x6a,7},
    {0x6b,7},{0x6c,7},{0x6d,7},{0x6e,7},{0x6f,7},{0x70,7},{0x71,7},{0x72,7},
    {0xfc,8},{0x73,7},{0xfd,8},{0x1ffb,13},{0x7fff0,19},{0x1ffc,13},{0x3ffc,14},{0x22,6},
    {0x7ffd,15},{0x3,5},{0x23,6},{0x4,5},{0x24,6},{0x5,5},{0x25,6},{0x26,6},
    {0x27,6},{0x6,5},{0x74,7},{0x75,7},{0x28,6},{0x29,6},{0x2a,6},{0x7,5},
    {0x2b,6},{0x76,7},{0x2c,6},{0x8,5},{0x9,5},{0x2d,6},{0x77,7},{0x78,7},
    {0x79,7},{0x7a,7},{0x7b,7},{0x7ffe,15},{0x7fc,11},{0x3ffd,14},{0x1ffd,13},{0xffffffc,28},
    {0xfffe6,20},{0x3fffd2,22},{0xfffe7,20},{0xfffe8,20},{0x3fffd3,22},{0x3fffd4,22},{0x3fffd5,22},{0x7fffd9,23},
    {0x3fffd6,22},{0x7fffda,23},{0x7fffdb,23},{0x7fffdc,23},{0x7fffdd,23},{0x7fffde,23},{0xffffeb,24},{0x7fffdf,23},
    {0xffffec,24},{0xffffed,24},{0x3fffd7,22},{0x7fffe0,23},{0xffffee,24},{0x7fffe1,23},{0x7fffe2,23},{0x7fffe3,23},
    {0x7fffe4,23},{0x1fffdc,21},{0x3fffd8,22},{0x7fffe5,23},{0x3fffd9,22},{0x7fffe6,23},{0x7fffe7,23},{0xffffef,24},
    {0x3fffda,22},{0x1fffdd,21},{0xfffe9,20},{0x3fffdb,22},{0x3fffdc,22},{0x7fffe8,23},{0x7fffe9,23},{0x1fffde,21},
    {0x7fffea,23},{0x3fffdd,22},{0x3fffde,22},{0xfffff0,24},{0x1fffdf,21},{0x3fffdf,22},{0x7fffeb,23},{0x7fffec,23},
    {0x1fffe0,21},{0x1fffe1,21},{0x3fffe0,22},{0x1fffe2,21},{0x7fffed,23},{0x3fffe1,22},{0x7fffee,23},{0x7fffef,23},
    {0xfffea,20},{0x3fffe2,22},{0x3fffe3,22},{0x3fffe4,22},{0x7ffff0,23},{0x3fffe5,22},{0x3fffe6,22},{0x7ffff1,23},
    {0x3ffffe0,26},{0x3ffffe1,26},{0xfffeb,20},{0x7fff1,19},{0x3fffe7,22},{0x7ffff2,23},{0x3fffe8,22},{0x1ffffec,25},
    {0x3ffffe2,26},{0x3ffffe3,26},{0x3ffffe4,26},{0x7ffffde,27},{0x7ffffdf,27},{0x3ffffe5,26},{0xfffff1,24},{0x1ffffed,25},
    {0x7fff2,19},{0x1fffe3,21},{0x3ffffe6,26},{0x7ffffe0,27},{0x7ffffe1,27},{0x3ffffe7,26},{0x7ffffe2,27},{0xfffff2,24},
    {0x1fffe4,21},{0x1fffe5,21},{0x3ffffe8,26},{0x3ffffe9,26},{0xffffffd,28},{0x7ffffe3,27},{0x7ffffe4,27},{0x7ffffe5,27},
    {0xfffec,20},{0xfffff3,24},{0xfffed,20},{0x1fffe6,21},{0x3fffe9,22},{0x1fffe7,21},{0x1fffe8,21},{0x7ffff3,23},
    {0x3fffea,22},{0x3fffeb,22},{0x1ffffee,25},{0x1ffffef,25},{0xfffff4,24},{0xfffff5,24},{0x3ffffea,26},{0x7ffff4,23},
    {0x3ffffeb,26},{0x7ffffe6,27},{0x3ffffec,26},{0x3ffffed,26},{0x7ffffe7,27},{0x7ffffe8,27},{0x7ffffe9,27},{0x7ffffea,27},
    {0x7ffffeb,27},{0xffffffe,28},{0x7ffffec,27},{0x7ffffed,27},{0x7ffffee,27},{0x7ffffef,27},{0x7fffff0,27},{0x3ffffee,26}
};

struct HuffNode {
    std::int16_t child[2] = {-1, -1};
    std::int16_t sym      = -1;
};

struct HuffTree {
    HuffNode nodes[512];
    int      count = 1;

    HuffTree() noexcept {
        for (int s = 0; s < 256; ++s) {
            int cur = 0;
            const std::uint32_t code = kHuffTable[s].code;
            const int len = kHuffTable[s].len;
            for (int b = len - 1; b >= 0; --b) {
                const int bit = static_cast<int>((code >> b) & 1u);
                if (nodes[cur].child[bit] < 0) {
                    nodes[cur].child[bit] = static_cast<std::int16_t>(count++);
                }
                cur = nodes[cur].child[bit];
            }
            nodes[cur].sym = static_cast<std::int16_t>(s);
        }
    }
};

const HuffTree& huff_tree() noexcept {
    static const HuffTree kTree;
    return kTree;
}

bool huff_decode(const std::uint8_t* src, std::size_t len, std::string& out) noexcept {
    const HuffTree& tree = huff_tree();
    int cur = 0;
    int depth = 0;
    bool all_ones = true;

    for (std::size_t i = 0; i < len; ++i) {
        const std::uint8_t byte = src[i];
        for (int b = 7; b >= 0; --b) {
            const int bit = (byte >> b) & 1;
            const int next = tree.nodes[cur].child[bit];
            if (next < 0) {
                // RFC 7541 §5.2: EOS symbol/prefix is forbidden inside a Huffman string.
                return false;
            }
            cur = next;
            ++depth;
            if (!bit) all_ones = false;
            if (tree.nodes[cur].sym >= 0) {
                out.push_back(static_cast<char>(tree.nodes[cur].sym));
                cur = 0;
                depth = 0;
                all_ones = true;
            }
        }
    }
    // RFC 7541 §5.2: trailing padding must be <= 7 bits and all 1s
    return depth <= 7 && all_ones;
}

} // namespace

// ============================================================================
// Frame Helpers
// ============================================================================
bool parse_frame_header(const std::uint8_t* data, std::size_t len, FrameHeader& out) noexcept {
    if (len < 9) return false;
    out.length    = read_u24_be(data);
    out.type      = static_cast<FrameType>(data[3]);
    out.flags     = data[4];
    out.stream_id = read_u32_be(data + 5) & 0x7FFFFFFFu;
    return true;
}

void write_frame_header(std::uint8_t out[9], const FrameHeader& hdr) noexcept {
    write_u24_be(out, hdr.length);
    out[3] = static_cast<std::uint8_t>(hdr.type);
    out[4] = hdr.flags;
    write_u32_be(out + 5, hdr.stream_id & 0x7FFFFFFFu);
}

std::size_t write_settings_frame(std::uint8_t* dst, std::size_t cap, const Settings& s, bool ack) noexcept {
    if (ack) {
        if (cap < 9) return 0;
        write_frame_header(dst, {0, FrameType::Settings, kFlagAck, 0});
        return 9;
    }
    constexpr std::size_t kPayload = 5 * 6;
    if (cap < 9 + kPayload) return 0;
    write_frame_header(dst, {static_cast<std::uint32_t>(kPayload), FrameType::Settings, kFlagNone, 0});
    std::uint8_t* p = dst + 9;
    auto put = [&](std::uint16_t id, std::uint32_t val) {
        write_u16_be(p, id);
        write_u32_be(p + 2, val);
        p += 6;
    };
    put(0x1, s.header_table_size);
    put(0x2, s.enable_push);
    put(0x3, s.max_concurrent_streams);
    put(0x4, s.initial_window_size);
    put(0x5, s.max_frame_size);
    return 9 + kPayload;
}

std::size_t write_ping_frame(std::uint8_t* dst, std::size_t cap, const std::uint8_t opaque[8], bool ack) noexcept {
    if (cap < 17) return 0;
    write_frame_header(dst, {8, FrameType::Ping, ack ? kFlagAck : kFlagNone, 0});
    std::memcpy(dst + 9, opaque, 8);
    return 17;
}

std::size_t write_window_update(std::uint8_t* dst, std::size_t cap, std::uint32_t stream_id, std::uint32_t inc) noexcept {
    if (cap < 13) return 0;
    write_frame_header(dst, {4, FrameType::WindowUpdate, kFlagNone, stream_id});
    write_u32_be(dst + 9, inc & 0x7FFFFFFFu);
    return 13;
}

std::size_t write_rst_stream(std::uint8_t* dst, std::size_t cap, std::uint32_t stream_id, ErrorCode code) noexcept {
    if (cap < 13) return 0;
    write_frame_header(dst, {4, FrameType::RstStream, kFlagNone, stream_id});
    write_u32_be(dst + 9, static_cast<std::uint32_t>(code));
    return 13;
}

std::size_t write_goaway(std::uint8_t* dst, std::size_t cap, std::uint32_t last_stream_id, ErrorCode code) noexcept {
    if (cap < 17) return 0;
    write_frame_header(dst, {8, FrameType::GoAway, kFlagNone, 0});
    write_u32_be(dst + 9, last_stream_id & 0x7FFFFFFFu);
    write_u32_be(dst + 13, static_cast<std::uint32_t>(code));
    return 17;
}

std::size_t write_data_frame(std::uint8_t* dst, std::size_t cap, std::uint32_t stream_id,
                             const std::uint8_t* payload, std::size_t payload_len, bool end_stream) noexcept {
    if (cap < 9 + payload_len) return 0;
    write_frame_header(dst, {static_cast<std::uint32_t>(payload_len), FrameType::Data,
                             end_stream ? kFlagEndStream : kFlagNone, stream_id});
    if (payload_len > 0) std::memcpy(dst + 9, payload, payload_len);
    return 9 + payload_len;
}

std::size_t write_headers_frame(std::uint8_t* dst, std::size_t cap, std::uint32_t stream_id,
                                const std::uint8_t* hpack_block, std::size_t hpack_len,
                                bool end_headers, bool end_stream) noexcept {
    if (cap < 9 + hpack_len) return 0;
    std::uint8_t flags = 0;
    if (end_headers) flags |= kFlagEndHeaders;
    if (end_stream)  flags |= kFlagEndStream;
    write_frame_header(dst, {static_cast<std::uint32_t>(hpack_len), FrameType::Headers, flags, stream_id});
    if (hpack_len > 0) std::memcpy(dst + 9, hpack_block, hpack_len);
    return 9 + hpack_len;
}

// ============================================================================
// HPACK Codec
// ============================================================================
void HpackCodec::set_max_table_bytes(std::size_t bytes) noexcept {
    max_table_bytes_ = bytes;
    while (dynamic_bytes_ > max_table_bytes_ && !dynamic_table_.empty()) {
        dynamic_bytes_ -= dynamic_table_.back().size();
        dynamic_table_.pop_back();
    }
}

void HpackCodec::add_dynamic(std::string_view name, std::string_view value) noexcept {
    std::string name_copy(name);
    std::string val_copy(value);
    const std::size_t entry_size = name_copy.size() + val_copy.size() + 32;
    if (entry_size > max_table_bytes_) {
        dynamic_table_.clear();
        dynamic_bytes_ = 0;
        return;
    }
    while (dynamic_bytes_ + entry_size > max_table_bytes_ && !dynamic_table_.empty()) {
        dynamic_bytes_ -= dynamic_table_.back().size();
        dynamic_table_.pop_back();
    }
    dynamic_table_.push_front(DynEntry{std::move(name_copy), std::move(val_copy)});
    dynamic_bytes_ += entry_size;
}

int HpackCodec::find_static_exact(std::string_view name, std::string_view value) const noexcept {
    for (std::size_t i = 1; i <= kStaticTableSize; ++i) {
        if (kStaticTable[i].name == name && kStaticTable[i].value == value) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int HpackCodec::find_static_name(std::string_view name) const noexcept {
    for (std::size_t i = 1; i <= kStaticTableSize; ++i) {
        if (kStaticTable[i].name == name) return static_cast<int>(i);
    }
    return -1;
}

std::size_t HpackCodec::encode(const Header* headers, std::size_t count,
                               std::uint8_t* dst, std::size_t cap) noexcept {
    std::size_t pos = 0;
    for (std::size_t i = 0; i < count; ++i) {
        const std::string_view name = headers[i].name;
        const std::string_view val  = headers[i].value;

        // 1. Exact static table match (1 byte!)
        const int exact = find_static_exact(name, val);
        if (exact > 0) {
            const std::size_t n = encode_int(dst + pos, cap - pos, static_cast<std::size_t>(exact), 7, 0x80);
            if (n == 0) return 0;
            pos += n;
            continue;
        }

        // 2. Literal header without indexing, indexed name (4-bit prefix)
        const int nidx = find_static_name(name);
        if (nidx > 0) {
            const std::size_t n = encode_int(dst + pos, cap - pos, static_cast<std::size_t>(nidx), 4, 0x00);
            if (n == 0) return 0;
            pos += n;
            const std::size_t vn = encode_str_raw(dst + pos, cap - pos, val);
            if (vn == 0) return 0;
            pos += vn;
            continue;
        }

        // 3. Literal header without indexing, new name
        if (pos >= cap) return 0;
        dst[pos++] = 0x00;
        const std::size_t nn = encode_str_raw(dst + pos, cap - pos, name);
        if (nn == 0) return 0;
        pos += nn;
        const std::size_t vn = encode_str_raw(dst + pos, cap - pos, val);
        if (vn == 0) return 0;
        pos += vn;
    }
    return pos;
}

bool HpackCodec::decode(const std::uint8_t* src, std::size_t len,
                        HeaderList& out_headers, std::string& scratch_out) noexcept {
    out_headers.clear();
    scratch_out.clear();
    // Reserve upfront and also fix up dynamic string_view slices after loop so
    // scratch_out reallocation can NEVER leave a dangling string_view!
    scratch_out.reserve(len * 2 + 16);
    std::size_t pos = 0;

    struct DynFix {
        std::size_t header_idx;
        bool        is_name;
        std::size_t offset;
        std::size_t size;
    };
    DynFix fixes[kMaxHeaders * 2];
    std::size_t fix_count = 0;

    auto decode_str_offset = [&](std::string_view& out, std::size_t& out_off, std::size_t& out_len) -> bool {
        if (pos >= len) return false;
        const bool huffman = (src[pos] & 0x80) != 0;
        std::size_t slen = 0;
        if (!decode_int(src, len, pos, 7, slen)) return false;
        if (pos + slen > len) return false;
        out_off = scratch_out.size();
        if (!huffman) {
            scratch_out.append(reinterpret_cast<const char*>(src + pos), slen);
            out_len = slen;
        } else {
            if (!huff_decode(src + pos, slen, scratch_out)) return false;
            out_len = scratch_out.size() - out_off;
        }
        out = std::string_view(scratch_out.data() + out_off, out_len);
        pos += slen;
        return true;
    };

    auto lookup_index = [&](std::size_t idx, std::string_view& name, std::string_view& val, bool& from_dyn) -> bool {
        from_dyn = false;
        if (idx == 0) return false;
        if (idx <= kStaticTableSize) {
            name = kStaticTable[idx].name;
            val  = kStaticTable[idx].value;
            return true;
        }
        const std::size_t d = idx - kStaticTableSize - 1;
        if (d >= dynamic_table_.size()) return false;
        name = dynamic_table_[d].name;
        val  = dynamic_table_[d].value;
        from_dyn = true;
        return true;
    };

    // Copy dynamic-table slices into scratch_out so subsequent add_dynamic()
    // evictions in the same header block can never leave dangling string_views.
    auto stash_in_scratch = [&](std::string_view src_sv, std::size_t& out_off, std::size_t& out_len) -> std::string_view {
        out_off = scratch_out.size();
        out_len = src_sv.size();
        scratch_out.append(src_sv.data(), src_sv.size());
        return std::string_view(scratch_out.data() + out_off, out_len);
    };

    while (pos < len) {
        const std::uint8_t b = src[pos];
        if (b & 0x80) {
            // Indexed Header Field
            std::size_t idx = 0;
            if (!decode_int(src, len, pos, 7, idx)) return false;
            std::string_view name, val;
            bool from_dyn = false;
            if (!lookup_index(idx, name, val, from_dyn)) return false;
            const std::size_t hidx = out_headers.size();
            if (!out_headers.push_back(Header{name, val})) return false;
            if (from_dyn) {
                std::size_t noff = 0, nlen = 0, voff = 0, vlen = 0;
                stash_in_scratch(name, noff, nlen);
                stash_in_scratch(val, voff, vlen);
                fixes[fix_count++] = {hidx, true, noff, nlen};
                fixes[fix_count++] = {hidx, false, voff, vlen};
            }
        } else if ((b & 0xC0) == 0x40) {
            // Literal Header Field with Incremental Indexing
            std::size_t idx = 0;
            if (!decode_int(src, len, pos, 6, idx)) return false;
            std::string_view name, val;
            bool name_stash = false;
            std::size_t noff = 0, nlen = 0, voff = 0, vlen = 0;
            if (idx > 0) {
                std::string_view unused;
                bool from_dyn = false;
                if (!lookup_index(idx, name, unused, from_dyn)) return false;
                if (from_dyn) {
                    name = stash_in_scratch(name, noff, nlen);
                    name_stash = true;
                }
            } else {
                if (!decode_str_offset(name, noff, nlen)) return false;
                name_stash = true;
            }
            if (!decode_str_offset(val, voff, vlen)) return false;
            if (name_stash) name = std::string_view(scratch_out.data() + noff, nlen);
            add_dynamic(name, val);
            const std::size_t hidx = out_headers.size();
            if (!out_headers.push_back(Header{name, val})) return false;
            if (name_stash) fixes[fix_count++] = {hidx, true, noff, nlen};
            fixes[fix_count++] = {hidx, false, voff, vlen};
        } else if ((b & 0xE0) == 0x20) {
            // Dynamic Table Size Update
            std::size_t new_size = 0;
            if (!decode_int(src, len, pos, 5, new_size)) return false;
            set_max_table_bytes(new_size);
        } else {
            // Literal Header Field without Indexing / Never Indexed
            std::size_t idx = 0;
            if (!decode_int(src, len, pos, 4, idx)) return false;
            std::string_view name, val;
            bool name_stash = false;
            std::size_t noff = 0, nlen = 0, voff = 0, vlen = 0;
            if (idx > 0) {
                std::string_view unused;
                bool from_dyn = false;
                if (!lookup_index(idx, name, unused, from_dyn)) return false;
                if (from_dyn) {
                    name = stash_in_scratch(name, noff, nlen);
                    name_stash = true;
                }
            } else {
                if (!decode_str_offset(name, noff, nlen)) return false;
                name_stash = true;
            }
            if (!decode_str_offset(val, voff, vlen)) return false;
            const std::size_t hidx = out_headers.size();
            if (!out_headers.push_back(Header{name, val})) return false;
            if (name_stash) fixes[fix_count++] = {hidx, true, noff, nlen};
            fixes[fix_count++] = {hidx, false, voff, vlen};
        }
    }

    // Rebind all dynamic string_view pointers to final scratch_out buffer
    const char* base = scratch_out.data();
    for (std::size_t i = 0; i < fix_count; ++i) {
        const auto& f = fixes[i];
        if (f.is_name) out_headers[f.header_idx].name = std::string_view(base + f.offset, f.size);
        else           out_headers[f.header_idx].value = std::string_view(base + f.offset, f.size);
    }
    return true;
}

} // namespace chttp::h2
