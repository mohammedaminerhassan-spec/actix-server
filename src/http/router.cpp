#include "chttp/http/router.hpp"

namespace chttp {

namespace {

std::atomic<std::uint64_t> g_next_router_id{1};

std::string_view next_segment(std::string_view& path) noexcept {
    while (!path.empty() && path.front() == '/') path.remove_prefix(1);
    if (path.empty()) return {};
    const std::size_t slash = path.find('/');
    if (slash == std::string_view::npos) {
        std::string_view seg = path;
        path = {};
        return seg;
    }
    std::string_view seg = path.substr(0, slash);
    path.remove_prefix(slash + 1);
    return seg;
}

} // namespace

Router::Router() noexcept : id_(g_next_router_id.fetch_add(1, std::memory_order_relaxed)) {}

void Router::add(HttpMethod method, std::string_view pattern, RouteHandler handler) {
    const auto idx = static_cast<std::size_t>(method);
    if (method == HttpMethod::UNKNOWN || idx >= kMethodCount || pattern.empty()) return;

    auto& table = tables_[idx];

    // Fast path: static route with no ':' or '*'
    if (pattern.find(':') == std::string_view::npos && pattern.find('*') == std::string_view::npos) {
        table.static_routes[std::string(pattern)] = std::move(handler);
        return;
    }

    // Dynamic route: insert into segment trie
    TrieNode* cur = &table.root;
    std::string_view rem = pattern;
    while (true) {
        std::string_view seg = next_segment(rem);
        if (seg.empty()) break;

        bool is_param = (seg.front() == ':');
        bool is_wild  = (seg.front() == '*');
        std::string key = is_param ? std::string(seg.substr(1)) : std::string(seg);

        TrieNode* found = nullptr;
        for (auto& ch : cur->children) {
            if (ch.is_param == is_param && ch.is_wildcard == is_wild && ch.segment == key) {
                found = &ch;
                break;
            }
        }
        if (!found) {
            TrieNode node;
            node.segment = std::move(key);
            node.is_param = is_param;
            node.is_wildcard = is_wild;
            cur->children.push_back(std::move(node));
            found = &cur->children.back();
        }
        cur = found;
        if (is_wild) break;
    }
    cur->handler = std::move(handler);
    cur->has_handler = true;
}

bool Router::match_node(const TrieNode& node, std::string_view remaining,
                        RouteParamList& params, const RouteHandler*& out) noexcept {
    while (!remaining.empty() && remaining.front() == '/') remaining.remove_prefix(1);
    if (remaining.empty()) {
        if (node.has_handler) {
            out = &node.handler;
            return true;
        }
        return false;
    }

    std::string_view next_rem = remaining;
    std::string_view seg = next_segment(next_rem);

    // 1. Exact static child match (highest priority)
    for (const auto& ch : node.children) {
        if (!ch.is_param && !ch.is_wildcard && ch.segment == seg) {
            if (match_node(ch, next_rem, params, out)) return true;
        }
    }

    // 2. Parameter child match (:id)
    for (const auto& ch : node.children) {
        if (ch.is_param) {
            const std::size_t saved = params.size();
            params.push_back(RouteParam{ch.segment, seg});
            if (match_node(ch, next_rem, params, out)) return true;
            while (params.size() > saved) params.pop_back();
        }
    }

    // 3. Wildcard catch-all (*)
    for (const auto& ch : node.children) {
        if (ch.is_wildcard && ch.has_handler) {
            params.push_back(RouteParam{"*", remaining});
            out = &ch.handler;
            return true;
        }
    }

    return false;
}

const RouteHandler* Router::match(HttpMethod method, std::string_view path,
                                  RouteParamList& out_params) const noexcept {
    out_params.clear();
    const auto idx = static_cast<std::size_t>(method);
    if (CHTTP_UNLIKELY(method == HttpMethod::UNKNOWN || idx >= kMethodCount)) return nullptr;

    const auto& table = tables_[idx];

    // O(1) zero-allocation transparent static route lookup with safe per-thread hot-route slot.
    // One thread_local struct = one TLS base access instead of one per variable.
    if (CHTTP_LIKELY(!table.static_routes.empty())) {
        struct TlCache {
            std::uint64_t          router_id = 0;
            HttpMethod             method    = HttpMethod::UNKNOWN;
            std::string_view       path{};
            const RouteHandler*    handler   = nullptr;
        };
        thread_local TlCache tl;

        if (CHTTP_LIKELY(tl.router_id == id_ && tl.method == method && tl.path == path && tl.handler != nullptr)) {
            return tl.handler;
        }

        auto it = table.static_routes.find(path);
        if (it != table.static_routes.end()) {
            tl.router_id = id_;
            tl.method    = method;
            tl.path      = it->first;
            tl.handler   = &it->second;
            return &it->second;
        }
    }

    if (table.root.children.empty()) return nullptr;
    const RouteHandler* out = nullptr;
    return match_node(table.root, path, out_params, out) ? out : nullptr;
}

} // namespace chttp
