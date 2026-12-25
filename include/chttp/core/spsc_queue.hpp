#pragma once

#include "chttp/core/memory.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <utility>

namespace chttp {

// ============================================================================
// Wait-Free Lock-Free SPSC Ring Queue
// ----------------------------------------------------------------------------
// Cache-line padded head and tail prevent false sharing between producer and
// consumer CPU cores. Ideal for cross-thread dispatch in thread-per-core.
// ============================================================================
template <typename T, std::size_t CapacityPow2>
class SpscQueue {
    static_assert(is_power_of_two(CapacityPow2) && CapacityPow2 >= 2,
                  "SpscQueue capacity must be a power of 2 >= 2");
    static constexpr std::size_t kMask = CapacityPow2 - 1;

public:
    SpscQueue() noexcept = default;
    SpscQueue(const SpscQueue&) = delete;
    SpscQueue& operator=(const SpscQueue&) = delete;

    CHTTP_FORCE_INLINE bool push(const T& item) noexcept {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        const std::size_t next = (head + 1) & kMask;
        if (CHTTP_UNLIKELY(next == tail_cache_)) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (next == tail_cache_) return false;
        }
        buffer_[head] = item;
        head_.store(next, std::memory_order_release);
        return true;
    }

    CHTTP_FORCE_INLINE bool push(T&& item) noexcept {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        const std::size_t next = (head + 1) & kMask;
        if (CHTTP_UNLIKELY(next == tail_cache_)) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (next == tail_cache_) return false;
        }
        buffer_[head] = std::move(item);
        head_.store(next, std::memory_order_release);
        return true;
    }

    CHTTP_FORCE_INLINE bool pop(T& out) noexcept {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (CHTTP_UNLIKELY(tail == head_cache_)) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail == head_cache_) return false;
        }
        out = std::move(buffer_[tail]);
        tail_.store((tail + 1) & kMask, std::memory_order_release);
        return true;
    }

    [[nodiscard]] CHTTP_FORCE_INLINE bool empty() const noexcept {
        return head_.load(std::memory_order_acquire) == tail_.load(std::memory_order_acquire);
    }

    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t size_approx() const noexcept {
        const std::size_t h = head_.load(std::memory_order_acquire);
        const std::size_t t = tail_.load(std::memory_order_acquire);
        return (h - t) & kMask;
    }

private:
    alignas(kCacheLineSize) std::atomic<std::size_t> head_{0};
    std::size_t tail_cache_{0};

    alignas(kCacheLineSize) std::atomic<std::size_t> tail_{0};
    std::size_t head_cache_{0};

    alignas(kCacheLineSize) T buffer_[CapacityPow2]{};
};

} // namespace chttp
