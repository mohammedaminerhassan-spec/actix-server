#pragma once

#include "chttp/http/http_types.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace chttp {

enum class ParseResult : std::int8_t {
    Complete   = 0,
    Incomplete = 1,
    Error      = -1
};

// ============================================================================
// Zero-Copy SIMD HTTP/1.1 Parser
// ----------------------------------------------------------------------------
// - Zero heap allocations
// - All strings are std::string_view slices into caller's recv buffer
// - Uses AVX2/SSE2 CRLF scanning from chttp/core/simd.hpp
// ============================================================================
class Http1Parser {
public:
    // Parse HTTP/1.x request headers + optional body.
    // On Complete, `consumed` receives total bytes consumed (headers + body).
    [[nodiscard]] static ParseResult parse_request(std::string_view buf, HttpRequest& out,
                                                   std::size_t& consumed) noexcept;

    // Parse HTTP/1.x response headers + optional body. With head_only=true
    // (HEAD responses), completes right after the header block: Content-Length
    // describes a body that is never sent.
    [[nodiscard]] static ParseResult parse_response(std::string_view buf, HttpResponseView& out,
                                                    std::size_t& consumed, bool head_only = false) noexcept;

    // Decode HTTP/1.1 chunked transfer-encoding payload into `dst`.
    [[nodiscard]] static ParseResult decode_chunked(std::string_view src, char* dst, std::size_t dst_cap,
                                                    std::size_t& out_decoded, std::size_t& out_consumed) noexcept;
};

} // namespace chttp
