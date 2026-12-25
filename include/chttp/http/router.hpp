#pragma once

#include "chttp/core/config.hpp"
#include "chttp/core/memory.hpp"
#include "chttp/http/http_types.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace chttp {

struct Response {
    int              status_code  = 200;
    std::string_view content_type = "text/plain; charset=utf-8";
    std::string_view body_view{};
    std::string      body_owned{};
    HeaderList       extra_headers;

    CHTTP_FORCE_INLINE void reset() noexcept {
        status_code = 200;
        content_type = "text/plain; charset=utf-8";
        body_view = {};
        body_owned.clear();
        extra_headers.clear();
    }

    CHTTP_FORCE_INLINE void text(std::string_view s, int code = 200) noexcept {
        status_code = code;
        content_type = "text/plain; charset=utf-8";
        body_view = s;
        body_owned.clear();
    }

    CHTTP_FORCE_INLINE void json(std::string_view s, int code = 200) noexcept {
        status_code = code;
        content_type = "application/json";
        body_view = s;
        body_owned.clear();
    }

    CHTTP_FORCE_INLINE void json_owned(std::string s, int code = 200) noexcept {
        status_code = code;
        content_type = "application/json";
        body_owned = std::move(s);
        body_view = body_owned;
    }

    CHTTP_FORCE_INLINE void html(std::string_view s, int code = 200) noexcept {
        status_code = code;
        content_type = "text/html; charset=utf-8";
        body_view = s;
        body_owned.clear();
    }

    [[nodiscard]] CHTTP_FORCE_INLINE std::string_view body() const noexcept {
        return body_owned.empty() ? body_view : std::string_view(body_owned);
    }
};

using RouteHandler = std::function<void(const HttpRequest&, Response&)>;

// ============================================================================
// Ultra-Fast Hybrid Router (O(1) Static Fast-Path + Segment Trie)
// ----------------------------------------------------------------------------
// - Static routes (e.g. "/api/v1/health", "/json") hit an O(1) hash table
//   with zero allocations and ~15-30 ns lookup latency!
// - Dynamic routes (e.g. "/users/:id/posts/:pid" or "/static/*") match via
//   a compact segment trie directly into `RouteParamList` (stack array).
// ============================================================================
class Router {
public:
    Router() noexcept;

    void add(HttpMethod method, std::string_view pattern, RouteHandler handler);

    CHTTP_FORCE_INLINE void get(std::string_view pattern, RouteHandler h)    { add(HttpMethod::GET, pattern, std::move(h)); }
    CHTTP_FORCE_INLINE void post(std::string_view pattern, RouteHandler h)   { add(HttpMethod::POST, pattern, std::move(h)); }
    CHTTP_FORCE_INLINE void put(std::string_view pattern, RouteHandler h)    { add(HttpMethod::PUT, pattern, std::move(h)); }
    CHTTP_FORCE_INLINE void del(std::string_view pattern, RouteHandler h)    { add(HttpMethod::DELETE_, pattern, std::move(h)); }
    CHTTP_FORCE_INLINE void patch(std::string_view pattern, RouteHandler h)  { add(HttpMethod::PATCH, pattern, std::move(h)); }

    // Match route with zero heap allocation. Returns nullptr if not found.
    [[nodiscard]] const RouteHandler* match(HttpMethod method, std::string_view path,
                                            RouteParamList& out_params) const noexcept;

private:
    static constexpr std::size_t kMethodCount = 10;

    struct TrieNode {
        std::string segment;
        bool        is_param    = false;
        bool        is_wildcard = false;
        bool        has_handler = false;
        RouteHandler handler;
        std::vector<TrieNode> children;
    };

    struct StringViewHash {
        using is_transparent = void;
        [[nodiscard]] CHTTP_FORCE_INLINE std::size_t operator()(std::string_view sv) const noexcept {
            return static_cast<std::size_t>(fnv1a_64(sv));
        }
        [[nodiscard]] CHTTP_FORCE_INLINE std::size_t operator()(const std::string& s) const noexcept {
            return static_cast<std::size_t>(fnv1a_64(s));
        }
    };

    struct StringViewEq {
        using is_transparent = void;
        [[nodiscard]] CHTTP_FORCE_INLINE bool operator()(std::string_view a, std::string_view b) const noexcept {
            return a == b;
        }
    };

    struct MethodTable {
        std::unordered_map<std::string, RouteHandler, StringViewHash, StringViewEq> static_routes;
        TrieNode root;
    };

    std::uint64_t id_ = 0;
    MethodTable   tables_[kMethodCount];

    static bool match_node(const TrieNode& node, std::string_view remaining,
                           RouteParamList& params, const RouteHandler*& out) noexcept;
};

} // namespace chttp
