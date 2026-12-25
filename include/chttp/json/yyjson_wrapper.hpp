#pragma once

#include "chttp/core/config.hpp"

#include "yyjson.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace chttp::json {

// ============================================================================
// yyjson Fast DOM Parser & Mutable Writer Wrapper (Zero-Overhead RAII)
// ----------------------------------------------------------------------------
// Excels vs simdjson on:
//  - Tiny/small JSON payloads (lower per-document startup overhead)
//  - Full mutable DOM building + fast C JSON serialization
//  - Fixed pool allocator (no malloc/free on the hot path!)
// ============================================================================
class YyJsonDoc {
public:
    YyJsonDoc() noexcept = default;
    explicit YyJsonDoc(yyjson_doc* doc) noexcept : doc_(doc) {}
    ~YyJsonDoc() noexcept {
        if (doc_) yyjson_doc_free(doc_);
    }

    YyJsonDoc(const YyJsonDoc&) = delete;
    YyJsonDoc& operator=(const YyJsonDoc&) = delete;

    YyJsonDoc(YyJsonDoc&& other) noexcept : doc_(other.doc_) { other.doc_ = nullptr; }
    YyJsonDoc& operator=(YyJsonDoc&& other) noexcept {
        if (this != &other) {
            if (doc_) yyjson_doc_free(doc_);
            doc_ = other.doc_;
            other.doc_ = nullptr;
        }
        return *this;
    }

    [[nodiscard]] CHTTP_FORCE_INLINE explicit operator bool() const noexcept { return doc_ != nullptr; }
    [[nodiscard]] CHTTP_FORCE_INLINE yyjson_doc* get() const noexcept { return doc_; }
    [[nodiscard]] CHTTP_FORCE_INLINE yyjson_val* root() const noexcept {
        return doc_ ? yyjson_doc_get_root(doc_) : nullptr;
    }

    // Parse immutable JSON using standard allocator
    [[nodiscard]] CHTTP_FORCE_INLINE static YyJsonDoc parse(std::string_view sv) noexcept {
        return YyJsonDoc(yyjson_read(sv.data(), sv.size(), 0));
    }

    // Parse using caller-supplied fixed stack/arena buffer (ZERO malloc!)
    [[nodiscard]] CHTTP_FORCE_INLINE static YyJsonDoc parse_with_pool(std::string_view sv,
                                                                      void* pool_buf,
                                                                      std::size_t pool_size) noexcept {
        yyjson_alc alc;
        if (!yyjson_alc_pool_init(&alc, pool_buf, pool_size)) return {};
        return YyJsonDoc(yyjson_read_opts(const_cast<char*>(sv.data()), sv.size(), 0, &alc, nullptr));
    }

    // Convenience getters
    [[nodiscard]] CHTTP_FORCE_INLINE std::string_view get_str(const char* key) const noexcept {
        yyjson_val* r = root();
        if (!r) return {};
        yyjson_val* v = yyjson_obj_get(r, key);
        if (!v || !yyjson_is_str(v)) return {};
        return {yyjson_get_str(v), yyjson_get_len(v)};
    }

    [[nodiscard]] CHTTP_FORCE_INLINE std::int64_t get_int(const char* key, std::int64_t def = 0) const noexcept {
        yyjson_val* r = root();
        if (!r) return def;
        yyjson_val* v = yyjson_obj_get(r, key);
        return (v && yyjson_is_int(v)) ? yyjson_get_sint(v) : def;
    }

    [[nodiscard]] CHTTP_FORCE_INLINE bool get_bool(const char* key, bool def = false) const noexcept {
        yyjson_val* r = root();
        if (!r) return def;
        yyjson_val* v = yyjson_obj_get(r, key);
        return (v && yyjson_is_bool(v)) ? yyjson_get_bool(v) : def;
    }

private:
    yyjson_doc* doc_ = nullptr;
};

class YyJsonMutDoc {
public:
    YyJsonMutDoc() noexcept : doc_(yyjson_mut_doc_new(nullptr)) {}
    YyJsonMutDoc(void* pool_buf, std::size_t pool_size) noexcept {
        if (yyjson_alc_pool_init(&alc_, pool_buf, pool_size)) {
            doc_ = yyjson_mut_doc_new(&alc_);
        }
    }
    ~YyJsonMutDoc() noexcept {
        if (doc_) yyjson_mut_doc_free(doc_);
    }

    YyJsonMutDoc(const YyJsonMutDoc&) = delete;
    YyJsonMutDoc& operator=(const YyJsonMutDoc&) = delete;

    [[nodiscard]] CHTTP_FORCE_INLINE explicit operator bool() const noexcept { return doc_ != nullptr; }
    [[nodiscard]] CHTTP_FORCE_INLINE yyjson_mut_doc* get() const noexcept { return doc_; }

    CHTTP_FORCE_INLINE yyjson_mut_val* create_obj() noexcept {
        yyjson_mut_val* obj = yyjson_mut_obj(doc_);
        yyjson_mut_doc_set_root(doc_, obj);
        return obj;
    }

    CHTTP_FORCE_INLINE void add_str(yyjson_mut_val* obj, const char* k, const char* v) noexcept {
        yyjson_mut_obj_add_str(doc_, obj, k, v);
    }
    CHTTP_FORCE_INLINE void add_int(yyjson_mut_val* obj, const char* k, std::int64_t v) noexcept {
        yyjson_mut_obj_add_sint(doc_, obj, k, v);
    }
    CHTTP_FORCE_INLINE void add_bool(yyjson_mut_val* obj, const char* k, bool v) noexcept {
        yyjson_mut_obj_add_bool(doc_, obj, k, v);
    }

    // Write serialized JSON into a caller-allocated buffer (caller frees with free())
    [[nodiscard]] CHTTP_FORCE_INLINE char* write(std::size_t& out_len) const noexcept {
        return yyjson_mut_write(doc_, 0, &out_len);
    }

    // Write serialized JSON using fixed pool allocator (zero malloc!)
    [[nodiscard]] CHTTP_FORCE_INLINE char* write_with_pool(std::size_t& out_len,
                                                           void* pool_buf,
                                                           std::size_t pool_size) const noexcept {
        yyjson_alc walc;
        if (!yyjson_alc_pool_init(&walc, pool_buf, pool_size)) return nullptr;
        return yyjson_mut_write_opts(doc_, 0, &walc, &out_len, nullptr);
    }

private:
    yyjson_alc      alc_{};
    yyjson_mut_doc* doc_ = nullptr;
};

} // namespace chttp::json
