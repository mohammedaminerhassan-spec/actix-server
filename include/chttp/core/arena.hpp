#pragma once

#include "chttp/core/memory.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>
#include <utility>

namespace chttp {

// ============================================================================
// Arena / Bump Allocator
// ----------------------------------------------------------------------------
// Constant-RAM, zero-fragmentation, O(1) allocation (single pointer bump)
// and O(1) reset between requests. Optionally supports chained overflow
// blocks only when strictly needed, with reset() reclaiming back to the
// single embedded/root slab so steady-state RAM stays completely flat.
// ============================================================================
class alignas(kCacheLineSize) Arena {
public:
    struct Checkpoint {
        std::size_t offset;
        void*       overflow;
    };

    explicit Arena(std::size_t capacity = kDefaultArenaSize) noexcept
        : capacity_(align_up(capacity, kCacheLineSize))
        , base_(static_cast<std::uint8_t*>(aligned_alloc_bytes(capacity_, kCacheLineSize)))
        , offset_(0)
        , peak_offset_(0)
        , owns_memory_(true)
        , overflow_(nullptr) {}

    // Non-owning view over caller-provided stack or slab memory (zero malloc!)
    Arena(std::uint8_t* external_buf, std::size_t capacity) noexcept
        : capacity_(capacity)
        , base_(external_buf)
        , offset_(0)
        , peak_offset_(0)
        , owns_memory_(false)
        , overflow_(nullptr) {}

    ~Arena() noexcept {
        free_overflow(nullptr);
        if (owns_memory_ && base_) {
            aligned_free_bytes(base_);
        }
    }

    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;

    Arena(Arena&& other) noexcept
        : capacity_(other.capacity_)
        , base_(other.base_)
        , offset_(other.offset_)
        , peak_offset_(other.peak_offset_)
        , owns_memory_(other.owns_memory_)
        , overflow_(other.overflow_) {
        other.base_ = nullptr;
        other.capacity_ = 0;
        other.offset_ = 0;
        other.owns_memory_ = false;
        other.overflow_ = nullptr;
    }

    Arena& operator=(Arena&& other) noexcept {
        if (this != &other) {
            free_overflow(nullptr);
            if (owns_memory_ && base_) aligned_free_bytes(base_);
            capacity_ = other.capacity_;
            base_ = other.base_;
            offset_ = other.offset_;
            peak_offset_ = other.peak_offset_;
            owns_memory_ = other.owns_memory_;
            overflow_ = other.overflow_;
            other.base_ = nullptr;
            other.capacity_ = 0;
            other.offset_ = 0;
            other.owns_memory_ = false;
            other.overflow_ = nullptr;
        }
        return *this;
    }

    // O(1) bump allocation — hot path is 3 instructions (overflow-safe)
    [[nodiscard]] CHTTP_FORCE_INLINE void* alloc(std::size_t size, std::size_t align = alignof(std::max_align_t)) noexcept {
        if (CHTTP_UNLIKELY(size == 0)) return nullptr;
        const std::uintptr_t base    = reinterpret_cast<std::uintptr_t>(base_);
        const std::uintptr_t current = base + offset_;
        const std::uintptr_t aligned = align_up_ptr(current, align);
        const std::size_t    off     = static_cast<std::size_t>(aligned - base);

        if (CHTTP_LIKELY(aligned >= current && off <= capacity_ && size <= capacity_ - off)) {
            const std::size_t new_offset = off + size;
            offset_ = new_offset;
            if (new_offset > peak_offset_) peak_offset_ = new_offset;
            return reinterpret_cast<void*>(aligned);
        }
        return alloc_slow(size, align);
    }

    // Allocate raw unaligned byte slice (even faster for strings/JSON)
    [[nodiscard]] CHTTP_FORCE_INLINE char* alloc_chars(std::size_t len) noexcept {
        if (CHTTP_LIKELY(len <= capacity_ - offset_)) {
            char* ptr = reinterpret_cast<char*>(base_ + offset_);
            offset_ += len;
            if (offset_ > peak_offset_) peak_offset_ = offset_;
            return ptr;
        }
        return static_cast<char*>(alloc_slow(len, 1));
    }

    // Copy string_view into arena (zero null-terminator overhead)
    [[nodiscard]] CHTTP_FORCE_INLINE std::string_view copy_string(std::string_view sv) noexcept {
        if (sv.empty()) return {};
        char* dst = alloc_chars(sv.size());
        if (CHTTP_UNLIKELY(!dst)) return {};
        std::memcpy(dst, sv.data(), sv.size());
        return {dst, sv.size()};
    }

    // Copy string_view with trailing '\0'
    [[nodiscard]] CHTTP_FORCE_INLINE char* copy_cstr(std::string_view sv) noexcept {
        char* dst = alloc_chars(sv.size() + 1);
        if (CHTTP_UNLIKELY(!dst)) return nullptr;
        if (!sv.empty()) std::memcpy(dst, sv.data(), sv.size());
        dst[sv.size()] = '\0';
        return dst;
    }

    // Construct an object in-place inside the arena (trivially destructible fast path)
    template <typename T, typename... Args>
    [[nodiscard]] CHTTP_FORCE_INLINE T* make(Args&&... args) noexcept {
        void* mem = alloc(sizeof(T), alignof(T));
        if (CHTTP_UNLIKELY(!mem)) return nullptr;
        return ::new (mem) T(std::forward<Args>(args)...);
    }

    template <typename T>
    [[nodiscard]] CHTTP_FORCE_INLINE T* alloc_array(std::size_t count) noexcept {
        static_assert(std::is_trivially_destructible_v<T>, "Arena arrays require trivially destructible types");
        return static_cast<T*>(alloc(sizeof(T) * count, alignof(T)));
    }

    // O(1) reset back to start of root slab (reclaims any overflow)
    CHTTP_FORCE_INLINE void reset() noexcept {
        offset_ = 0;
        if (CHTTP_UNLIKELY(overflow_ != nullptr)) {
            free_overflow(nullptr);
        }
    }

    // Scoped checkpoint/restore for nested sub-allocations
    [[nodiscard]] CHTTP_FORCE_INLINE Checkpoint save() const noexcept {
        return {offset_, overflow_};
    }

    CHTTP_FORCE_INLINE void restore(Checkpoint cp) noexcept {
        offset_ = cp.offset;
        if (CHTTP_UNLIKELY(overflow_ != cp.overflow)) {
            free_overflow(static_cast<OverflowBlock*>(cp.overflow));
        }
    }

    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t used() const noexcept { return offset_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t remaining() const noexcept { return capacity_ - offset_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t peak() const noexcept { return peak_offset_; }
    [[nodiscard]] CHTTP_FORCE_INLINE bool has_overflow() const noexcept { return overflow_ != nullptr; }

private:
    struct OverflowBlock {
        OverflowBlock* prev;
        std::size_t    size;
    };

    CHTTP_NOINLINE void* alloc_slow(std::size_t size, std::size_t align) noexcept {
        const std::size_t header = align_up(sizeof(OverflowBlock), align);
        if (CHTTP_UNLIKELY(size > static_cast<std::size_t>(-1) - header)) return nullptr;
        const std::size_t total  = header + size;
        auto* raw = static_cast<std::uint8_t*>(aligned_alloc_bytes(total, align < kCacheLineSize ? kCacheLineSize : align));
        if (!raw) return nullptr;
        auto* blk = reinterpret_cast<OverflowBlock*>(raw);
        blk->prev = overflow_;
        blk->size = total;
        overflow_ = blk;
        return raw + header;
    }

    CHTTP_NOINLINE void free_overflow(OverflowBlock* stop_at) noexcept {
        while (overflow_ != stop_at) {
            OverflowBlock* prev = overflow_->prev;
            aligned_free_bytes(overflow_);
            overflow_ = prev;
        }
    }

    std::size_t    capacity_;
    std::uint8_t*  base_;
    std::size_t    offset_;
    std::size_t    peak_offset_;
    bool           owns_memory_;
    OverflowBlock* overflow_;
};

// RAII scoped guard that automatically restores an Arena checkpoint
class ArenaScope {
public:
    explicit ArenaScope(Arena& arena) noexcept : arena_(arena), cp_(arena.save()) {}
    ~ArenaScope() noexcept { arena_.restore(cp_); }

    ArenaScope(const ArenaScope&) = delete;
    ArenaScope& operator=(const ArenaScope&) = delete;

private:
    Arena&            arena_;
    Arena::Checkpoint cp_;
};

} // namespace chttp
