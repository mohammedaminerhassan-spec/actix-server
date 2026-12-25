#pragma once

#include "chttp/core/config.hpp"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string_view>

#if defined(CHTTP_PLATFORM_WINDOWS)
  #include <malloc.h>
#endif

namespace chttp {

// ============================================================================
// Alignment & Bit Manipulation Utilities (branchless, single-cycle)
// ============================================================================
[[nodiscard]] CHTTP_FORCE_INLINE constexpr bool is_power_of_two(std::size_t n) noexcept {
    return n != 0 && (n & (n - 1)) == 0;
}

[[nodiscard]] CHTTP_FORCE_INLINE constexpr std::size_t align_up(std::size_t n, std::size_t align) noexcept {
    return (n + (align - 1)) & ~(align - 1);
}

[[nodiscard]] CHTTP_FORCE_INLINE constexpr std::uintptr_t align_up_ptr(std::uintptr_t ptr, std::size_t align) noexcept {
    return (ptr + (align - 1)) & ~(static_cast<std::uintptr_t>(align) - 1);
}

[[nodiscard]] CHTTP_FORCE_INLINE constexpr std::size_t next_power_of_two(std::size_t n) noexcept {
    if (n <= 1) return 1;
    return std::bit_ceil(n);
}

// ============================================================================
// Cache-Line Aligned Memory Allocation (for slab pools, arenas, rings)
// ============================================================================
[[nodiscard]] CHTTP_FORCE_INLINE void* aligned_alloc_bytes(std::size_t size, std::size_t alignment = kCacheLineSize) noexcept {
    if (size == 0) return nullptr;
    const std::size_t aligned_size = align_up(size, alignment);
#if defined(CHTTP_PLATFORM_WINDOWS)
    return _aligned_malloc(aligned_size, alignment);
#else
    return std::aligned_alloc(alignment, aligned_size);
#endif
}

CHTTP_FORCE_INLINE void aligned_free_bytes(void* ptr) noexcept {
    if (!ptr) return;
#if defined(CHTTP_PLATFORM_WINDOWS)
    _aligned_free(ptr);
#else
    std::free(ptr);
#endif
}

// ============================================================================
// Cache-Line Padded Wrapper (eliminates false sharing across cores)
// ============================================================================
template <typename T>
struct alignas(kCacheLineSize) CacheAligned {
    T value{};

    constexpr CacheAligned() noexcept = default;
    constexpr explicit CacheAligned(const T& v) noexcept : value(v) {}
    constexpr explicit CacheAligned(T&& v) noexcept : value(std::move(v)) {}

    [[nodiscard]] CHTTP_FORCE_INLINE T& get() noexcept { return value; }
    [[nodiscard]] CHTTP_FORCE_INLINE const T& get() const noexcept { return value; }
    CHTTP_FORCE_INLINE operator T&() noexcept { return value; }
    CHTTP_FORCE_INLINE operator const T&() const noexcept { return value; }
};

// ============================================================================
// Zero-Copy Non-Owning Byte Span
// ============================================================================
struct ByteView {
    const std::uint8_t* data = nullptr;
    std::size_t         size = 0;

    constexpr ByteView() noexcept = default;
    constexpr ByteView(const std::uint8_t* d, std::size_t s) noexcept : data(d), size(s) {}
    ByteView(std::string_view sv) noexcept
        : data(reinterpret_cast<const std::uint8_t*>(sv.data())), size(sv.size()) {}

    [[nodiscard]] CHTTP_FORCE_INLINE bool empty() const noexcept { return size == 0; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::string_view as_string_view() const noexcept {
        return {reinterpret_cast<const char*>(data), size};
    }
    [[nodiscard]] CHTTP_FORCE_INLINE ByteView sub(std::size_t offset, std::size_t len) const noexcept {
        if (offset >= size) return {};
        const std::size_t avail = size - offset;
        return {data + offset, len < avail ? len : avail};
    }
};

struct MutableByteSpan {
    std::uint8_t* data = nullptr;
    std::size_t   size = 0;

    constexpr MutableByteSpan() noexcept = default;
    constexpr MutableByteSpan(std::uint8_t* d, std::size_t s) noexcept : data(d), size(s) {}

    [[nodiscard]] CHTTP_FORCE_INLINE bool empty() const noexcept { return size == 0; }
    [[nodiscard]] CHTTP_FORCE_INLINE ByteView as_view() const noexcept { return {data, size}; }
};

// ============================================================================
// Fast FNV-1a 64-bit Hash (for O(1) static route / header lookup)
// ============================================================================
[[nodiscard]] CHTTP_FORCE_INLINE constexpr std::uint64_t fnv1a_64(const char* data, std::size_t len) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (std::size_t i = 0; i < len; ++i) {
        h ^= static_cast<std::uint8_t>(data[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

[[nodiscard]] CHTTP_FORCE_INLINE constexpr std::uint64_t fnv1a_64(std::string_view sv) noexcept {
    return fnv1a_64(sv.data(), sv.size());
}

[[nodiscard]] CHTTP_FORCE_INLINE constexpr std::uint64_t fnv1a_64_icase(std::string_view sv) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (char ch : sv) {
        auto c = static_cast<std::uint8_t>(ch);
        if (c >= 'A' && c <= 'Z') c += 32;
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

// ============================================================================
// Global Memory Accounting (optional zero-cost tracking)
// ============================================================================
struct MemoryStats {
    std::size_t arena_bytes_reserved = 0;
    std::size_t pool_bytes_reserved  = 0;
    std::size_t ring_bytes_reserved  = 0;
    std::size_t active_connections   = 0;
};

} // namespace chttp
