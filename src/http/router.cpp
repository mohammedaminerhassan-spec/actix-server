#include "chttp/http/router.hpp"

#include <filesystem>
#include <fstream>
#include <memory>
#include <system_error>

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

struct StaticCfg {
    std::filesystem::path root;
    bool                  root_ok       = false;
    std::size_t           max_file_size = 0;
};

const char* mime_for_extension(std::string_view ext) noexcept {
    // ext includes the leading dot; ASCII case-insensitive compare.
    auto eq = [ext](const char* lit) noexcept {
        std::size_t n = 0;
        while (lit[n] != '\0') ++n;
        if (ext.size() != n) return false;
        for (std::size_t i = 0; i < n; ++i) {
            char a = ext[i], b = lit[i];
            if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + 32);
            if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + 32);
            if (a != b) return false;
        }
        return true;
    };
    if (eq(".html") || eq(".htm")) return "text/html; charset=utf-8";
    if (eq(".css"))  return "text/css; charset=utf-8";
    if (eq(".js") || eq(".mjs")) return "text/javascript; charset=utf-8";
    if (eq(".json")) return "application/json";
    if (eq(".txt") || eq(".md")) return "text/plain; charset=utf-8";
    if (eq(".xml")) return "application/xml";
    if (eq(".svg")) return "image/svg+xml";
    if (eq(".png")) return "image/png";
    if (eq(".jpg") || eq(".jpeg")) return "image/jpeg";
    if (eq(".gif")) return "image/gif";
    if (eq(".webp")) return "image/webp";
    if (eq(".avif")) return "image/avif";
    if (eq(".ico")) return "image/x-icon";
    if (eq(".pdf")) return "application/pdf";
    if (eq(".wasm")) return "application/wasm";
    if (eq(".csv")) return "text/csv; charset=utf-8";
    if (eq(".mp4")) return "video/mp4";
    if (eq(".mp3")) return "audio/mpeg";
    return "application/octet-stream";
}

} // namespace

Router::Router() noexcept : id_(g_next_router_id.fetch_add(1, std::memory_order_relaxed)) {}

void Router::add(HttpMethod method, std::string_view pattern, RouteHandler handler) {
    RouteEntry entry;
    entry.fn = std::move(handler);
    add_impl(method, pattern, std::move(entry));
}

void Router::add_impl(HttpMethod method, std::string_view pattern, RouteEntry entry) {
    const auto idx = static_cast<std::size_t>(method);
    if (method == HttpMethod::UNKNOWN || idx >= kMethodCount || pattern.empty()) return;

    auto& table = tables_[idx];

    // Fast path: static route with no ':' or '*'
    if (pattern.find(':') == std::string_view::npos && pattern.find('*') == std::string_view::npos) {
        table.static_routes[std::string(pattern)] = std::move(entry);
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
    cur->entry = std::move(entry);
    cur->has_handler = true;
}

void Router::serve_static(std::string_view url_prefix, std::string_view root_dir,
                          std::size_t max_file_size) {
    namespace fs = std::filesystem;
    auto cfg = std::make_shared<StaticCfg>();
    cfg->max_file_size = max_file_size;
    std::error_code ec;
    cfg->root = fs::canonical(fs::path(std::string(root_dir)), ec);
    cfg->root_ok = !ec && fs::is_directory(cfg->root, ec);

    std::string pattern(url_prefix);
    if (pattern.empty() || pattern.back() != '/') pattern += '/';
    pattern += '*';

    RouteHandler handler = [cfg](const HttpRequest& req, Response& resp) {
        if (!cfg->root_ok) {
            resp.text("Not Found", 404);
            return;
        }
        const std::string_view rest = req.param("*");
        if (rest.empty() || rest.find('\0') != std::string_view::npos ||
            rest.find('\\') != std::string_view::npos) {
            resp.text("Not Found", 404);
            return;
        }
        std::error_code fec;
        const fs::path candidate = cfg->root / fs::path(std::string(rest));
        const fs::path canon = fs::canonical(candidate, fec);
        if (fec || !fs::is_regular_file(canon, fec)) {
            resp.text("Not Found", 404);
            return;
        }
        // Symlink/traversal escape check: canonical target must stay inside
        // the canonical root (relative() yields ".." components otherwise).
        const fs::path rel = fs::relative(canon, cfg->root, fec);
        if (fec || rel.empty() || *rel.begin() == "..") {
            resp.text("Not Found", 404);
            return;
        }
        const auto size = fs::file_size(canon, fec);
        if (fec) {
            resp.text("Not Found", 404);
            return;
        }
        if (size > cfg->max_file_size) {
            resp.text("Payload Too Large", 413);
            return;
        }
        resp.status_code  = 200;
        resp.content_type = mime_for_extension(canon.extension().string());
        if (req.method == HttpMethod::HEAD) {
            resp.content_length_override = static_cast<std::size_t>(size);
            return;
        }
        std::ifstream in(canon, std::ios::binary);
        if (!in) {
            resp.text("Not Found", 404);
            return;
        }
        std::string content;
        content.resize(static_cast<std::size_t>(size));
        if (size > 0 && !in.read(content.data(), static_cast<std::streamsize>(size))) {
            resp.text("Internal Server Error", 500);
            return;
        }
        resp.body_owned = std::move(content);
        resp.body_view  = resp.body_owned;
    };

    add(HttpMethod::GET, pattern, handler);
    add(HttpMethod::HEAD, pattern, handler);
}

void Router::dispatch(const RouteEntry* entry, const HttpRequest& req, Response& resp) const noexcept {
    for (const auto& mw : middlewares_) {
        if (!mw(req, resp)) return;
    }
    if (entry != nullptr && entry->raw != nullptr) {
        entry->raw(req, resp);
        return;
    }
    if (entry != nullptr && entry->fn) {
        entry->fn(req, resp);
        return;
    }
    resp.text("Not Found", 404);
}

bool Router::match_node(const TrieNode& node, std::string_view remaining,
                        RouteParamList& params, const RouteEntry*& out) noexcept {
    while (!remaining.empty() && remaining.front() == '/') remaining.remove_prefix(1);
    if (remaining.empty()) {
        if (node.has_handler) {
            out = &node.entry;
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
            out = &ch.entry;
            return true;
        }
    }

    return false;
}

const RouteEntry* Router::match_entry(HttpMethod method, std::string_view path,
                                      RouteParamList& out_params) const noexcept {
    out_params.clear();
    const auto idx = static_cast<std::size_t>(method);
    if (CHTTP_UNLIKELY(method == HttpMethod::UNKNOWN || idx >= kMethodCount)) return nullptr;

    const auto& table = tables_[idx];

    // O(1) zero-allocation transparent static route lookup with safe per-thread hot-route slot.
    // One thread_local struct = one TLS base access instead of one per variable.
    if (CHTTP_LIKELY(!table.static_routes.empty())) {
        struct TlCache {
            std::uint64_t       router_id = 0;
            HttpMethod          method    = HttpMethod::UNKNOWN;
            std::string_view    path{};
            const RouteEntry*   entry     = nullptr;
        };
        thread_local TlCache tl;

        if (CHTTP_LIKELY(tl.router_id == id_ && tl.method == method && tl.path == path && tl.entry != nullptr)) {
            return tl.entry;
        }

        auto it = table.static_routes.find(path);
        if (it != table.static_routes.end()) {
            tl.router_id = id_;
            tl.method    = method;
            tl.path      = it->first;
            tl.entry     = &it->second;
            return &it->second;
        }
    }

    if (table.root.children.empty()) return nullptr;
    const RouteEntry* out = nullptr;
    return match_node(table.root, path, out_params, out) ? out : nullptr;
}

const RouteHandler* Router::match(HttpMethod method, std::string_view path,
                                  RouteParamList& out_params) const noexcept {
    const RouteEntry* entry = match_entry(method, path, out_params);
    return entry != nullptr ? &entry->fn : nullptr;
}

} // namespace chttp
