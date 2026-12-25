#pragma once

#include "chttp/core/memory.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace chttp {

// ============================================================================
// Power-of-2 Zero-Copy Ring Buffer
// ----------------------------------------------------------------------------
// Uses bitmasking (& mask_) instead of modulo (%), cache-line aligned storage,
// and exposes contiguous write_span() / read_span() pointers so sockets and
// parsers read/write directly with zero intermediate copies.
// ============================================================================
class alignas(kCacheLineSize) RingBuffer {
public:
    explicit RingBuffer(std::size_t capacity = kDefaultRecvBufSize) noexcept
        : cap_(next_power_of_two(capacity < 64 ? 64 : capacity))
        , mask_(cap_ - 1)
        , head_(0)
        , tail_(0)
        , buf_(static_cast<std::uint8_t*>(aligned_alloc_bytes(cap_, kCacheLineSize))) {}

    ~RingBuffer() noexcept {
        if (buf_) aligned_free_bytes(buf_);
    }

    RingBuffer(const RingBuffer&) = delete;
    RingBuffer& operator=(const RingBuffer&) = delete;

    RingBuffer(RingBuffer&& other) noexcept
        : cap_(other.cap_)
        , mask_(other.mask_)
        , head_(other.head_)
        , tail_(other.tail_)
        , buf_(other.buf_) {
        other.buf_ = nullptr;
        other.cap_ = 0;
        other.mask_ = 0;
        other.head_ = 0;
        other.tail_ = 0;
    }

    RingBuffer& operator=(RingBuffer&& other) noexcept {
        if (this != &other) {
            if (buf_) aligned_free_bytes(buf_);
            cap_ = other.cap_;
            mask_ = other.mask_;
            head_ = other.head_;
            tail_ = other.tail_;
            buf_ = other.buf_;
            other.buf_ = nullptr;
            other.cap_ = 0;
            other.mask_ = 0;
            other.head_ = 0;
            other.tail_ = 0;
        }
        return *this;
    }

    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t readable() const noexcept { return head_ - tail_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t writable() const noexcept { return cap_ - (head_ - tail_); }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t capacity() const noexcept { return cap_; }
    [[nodiscard]] CHTTP_FORCE_INLINE bool empty() const noexcept { return head_ == tail_; }
    [[nodiscard]] CHTTP_FORCE_INLINE bool full() const noexcept { return readable() == cap_; }

    CHTTP_FORCE_INLINE void clear() noexcept { head_ = 0; tail_ = 0; }

    // Contiguous writable region for direct recv() / WSARecv() into ring buffer
    [[nodiscard]] CHTTP_FORCE_INLINE MutableByteSpan write_span() noexcept {
        const std::size_t avail = writable();
        if (avail == 0) return {};
        const std::size_t idx = head_ & mask_;
        const std::size_t to_end = cap_ - idx;
        return {buf_ + idx, avail < to_end ? avail : to_end};
    }

    // Contiguous readable region for direct send() / zero-copy parsing
    [[nodiscard]] CHTTP_FORCE_INLINE ByteView read_span() const noexcept {
        const std::size_t avail = readable();
        if (avail == 0) return {};
        const std::size_t idx = tail_ & mask_;
        const std::size_t to_end = cap_ - idx;
        return {buf_ + idx, avail < to_end ? avail : to_end};
    }

    // Two-part scatter/gather read view (covers full readable bytes even across wrap)
    struct TwoSpan {
        ByteView first;
        ByteView second;
    };

    [[nodiscard]] CHTTP_FORCE_INLINE TwoSpan read_spans() const noexcept {
        const std::size_t avail = readable();
        if (avail == 0) return {};
        const std::size_t idx = tail_ & mask_;
        const std::size_t to_end = cap_ - idx;
        if (avail <= to_end) {
            return {{buf_ + idx, avail}, {}};
        }
        return {{buf_ + idx, to_end}, {buf_, avail - to_end}};
    }

    CHTTP_FORCE_INLINE void commit_write(std::size_t n) noexcept { head_ += n; }
    CHTTP_FORCE_INLINE void consume(std::size_t n) noexcept {
        tail_ += n;
        if (tail_ == head_) {
            // Re-align to 0 when drained so next recv() gets full contiguous cap_!
            head_ = 0;
            tail_ = 0;
        }
    }

    // Append bytes with wrap-around handling
    CHTTP_FORCE_INLINE std::size_t write(const void* data, std::size_t len) noexcept {
        const std::size_t avail = writable();
        const std::size_t n = len < avail ? len : avail;
        if (n == 0) return 0;

        const auto* src = static_cast<const std::uint8_t*>(data);
        const std::size_t idx = head_ & mask_;
        const std::size_t to_end = cap_ - idx;

        if (n <= to_end) {
            std::memcpy(buf_ + idx, src, n);
        } else {
            std::memcpy(buf_ + idx, src, to_end);
            std::memcpy(buf_, src + to_end, n - to_end);
        }
        head_ += n;
        return n;
    }

    CHTTP_FORCE_INLINE std::size_t write(std::string_view sv) noexcept {
        return write(sv.data(), sv.size());
    }

    // Read & consume bytes with wrap-around handling
    CHTTP_FORCE_INLINE std::size_t read(void* dst, std::size_t len) noexcept {
        const std::size_t avail = readable();
        const std::size_t n = len < avail ? len : avail;
        if (n == 0) return 0;

        auto* out = static_cast<std::uint8_t*>(dst);
        const std::size_t idx = tail_ & mask_;
        const std::size_t to_end = cap_ - idx;

        if (n <= to_end) {
            std::memcpy(out, buf_ + idx, n);
        } else {
            std::memcpy(out, buf_ + idx, to_end);
            std::memcpy(out + to_end, buf_, n - to_end);
        }
        consume(n);
        return n;
    }

    // Linearize readable data to start of buffer if wrapped (only when parser needs contiguous slice)
    CHTTP_FORCE_INLINE void linearize() noexcept {
        const std::size_t avail = readable();
        if (avail == 0) { head_ = tail_ = 0; return; }
        const std::size_t idx = tail_ & mask_;
        if (idx == 0) return;
        const std::size_t to_end = cap_ - idx;
        if (avail <= to_end) {
            std::memmove(buf_, buf_ + idx, avail);
        } else {
            // Rotate via tiny stack buffer for small wraps or fallback heap temp
            const std::size_t second = avail - to_end;
            std::uint8_t stack_tmp[256];
            std::uint8_t* tmp = (second <= sizeof(stack_tmp)) ? stack_tmp : static_cast<std::uint8_t*>(aligned_alloc_bytes(second, 16));
            if (!tmp) return;
            std::memcpy(tmp, buf_, second);
            std::memmove(buf_, buf_ + idx, to_end);
            std::memcpy(buf_ + to_end, tmp, second);
            if (tmp != stack_tmp) aligned_free_bytes(tmp);
        }
        tail_ = 0;
        head_ = avail;
    }

private:
    std::size_t   cap_;
    std::size_t   mask_;
    std::size_t   head_;
    std::size_t   tail_;
    std::uint8_t* buf_;
};

} // namespace chttp
