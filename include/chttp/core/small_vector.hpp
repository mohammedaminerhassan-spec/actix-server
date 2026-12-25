#pragma once

#include "chttp/core/config.hpp"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <type_traits>
#include <utility>

namespace chttp {

// ============================================================================
// FixedVector<T, N> — 100% Stack/Inline Vector (ZERO heap allocation ever!)
// ----------------------------------------------------------------------------
// Ideal for HTTP headers, route params, middleware chains, and WS fragments.
// ============================================================================
template <typename T, std::size_t N>
class FixedVector {
public:
    using value_type = T;
    using iterator = T*;
    using const_iterator = const T*;

    constexpr FixedVector() noexcept = default;

    ~FixedVector() noexcept { clear(); }

    FixedVector(const FixedVector& other) noexcept {
        for (std::size_t i = 0; i < other.size_; ++i) {
            push_back(other.data()[i]);
        }
    }

    FixedVector& operator=(const FixedVector& other) noexcept {
        if (this != &other) {
            clear();
            for (std::size_t i = 0; i < other.size_; ++i) {
                push_back(other.data()[i]);
            }
        }
        return *this;
    }

    FixedVector(FixedVector&& other) noexcept {
        for (std::size_t i = 0; i < other.size_; ++i) {
            emplace_back(std::move(other.data()[i]));
        }
        other.clear();
    }

    FixedVector& operator=(FixedVector&& other) noexcept {
        if (this != &other) {
            clear();
            for (std::size_t i = 0; i < other.size_; ++i) {
                emplace_back(std::move(other.data()[i]));
            }
            other.clear();
        }
        return *this;
    }

    CHTTP_FORCE_INLINE bool push_back(const T& val) noexcept {
        if (CHTTP_UNLIKELY(size_ >= N)) return false;
        ::new (static_cast<void*>(slot(size_))) T(val);
        ++size_;
        return true;
    }

    CHTTP_FORCE_INLINE bool push_back(T&& val) noexcept {
        if (CHTTP_UNLIKELY(size_ >= N)) return false;
        ::new (static_cast<void*>(slot(size_))) T(std::move(val));
        ++size_;
        return true;
    }

    template <typename... Args>
    CHTTP_FORCE_INLINE T* emplace_back(Args&&... args) noexcept {
        if (CHTTP_UNLIKELY(size_ >= N)) return nullptr;
        T* ptr = ::new (static_cast<void*>(slot(size_))) T(std::forward<Args>(args)...);
        ++size_;
        return ptr;
    }

    CHTTP_FORCE_INLINE void pop_back() noexcept {
        if (size_ == 0) return;
        --size_;
        if constexpr (!std::is_trivially_destructible_v<T>) {
            slot(size_)->~T();
        }
    }

    CHTTP_FORCE_INLINE void clear() noexcept {
        if constexpr (!std::is_trivially_destructible_v<T>) {
            for (std::size_t i = size_; i > 0; --i) {
                slot(i - 1)->~T();
            }
        }
        size_ = 0;
    }

    [[nodiscard]] CHTTP_FORCE_INLINE T* data() noexcept { return reinterpret_cast<T*>(storage_); }
    [[nodiscard]] CHTTP_FORCE_INLINE const T* data() const noexcept { return reinterpret_cast<const T*>(storage_); }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t size() const noexcept { return size_; }
    [[nodiscard]] static constexpr std::size_t capacity() noexcept { return N; }
    [[nodiscard]] CHTTP_FORCE_INLINE bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] CHTTP_FORCE_INLINE bool full() const noexcept { return size_ == N; }

    [[nodiscard]] CHTTP_FORCE_INLINE T& operator[](std::size_t i) noexcept { return *slot(i); }
    [[nodiscard]] CHTTP_FORCE_INLINE const T& operator[](std::size_t i) const noexcept { return *slot(i); }
    [[nodiscard]] CHTTP_FORCE_INLINE T& back() noexcept { return *slot(size_ - 1); }
    [[nodiscard]] CHTTP_FORCE_INLINE const T& back() const noexcept { return *slot(size_ - 1); }

    [[nodiscard]] CHTTP_FORCE_INLINE iterator begin() noexcept { return data(); }
    [[nodiscard]] CHTTP_FORCE_INLINE iterator end() noexcept { return data() + size_; }
    [[nodiscard]] CHTTP_FORCE_INLINE const_iterator begin() const noexcept { return data(); }
    [[nodiscard]] CHTTP_FORCE_INLINE const_iterator end() const noexcept { return data() + size_; }

private:
    CHTTP_FORCE_INLINE T* slot(std::size_t i) noexcept { return reinterpret_cast<T*>(storage_) + i; }
    CHTTP_FORCE_INLINE const T* slot(std::size_t i) const noexcept { return reinterpret_cast<const T*>(storage_) + i; }

    alignas(T) std::uint8_t storage_[sizeof(T) * N];
    std::size_t             size_ = 0;
};

// ============================================================================
// SmallVector<T, InlineN> — Inline-first Vector with Rare Heap Growth
// ----------------------------------------------------------------------------
// Stays 100% inline on the stack/object for size <= InlineN (zero malloc!).
// Seamlessly spills to heap only if capacity exceeds InlineN.
// ============================================================================
template <typename T, std::size_t InlineN>
class SmallVector {
public:
    using iterator = T*;
    using const_iterator = const T*;

    SmallVector() noexcept : data_(inline_ptr()), size_(0), cap_(InlineN) {}

    ~SmallVector() noexcept {
        clear();
        if (is_heap()) {
            ::operator delete(data_);
        }
    }

    SmallVector(const SmallVector&) = delete;
    SmallVector& operator=(const SmallVector&) = delete;

    SmallVector(SmallVector&& other) noexcept : data_(inline_ptr()), size_(0), cap_(InlineN) {
        if (other.is_heap()) {
            data_ = other.data_;
            size_ = other.size_;
            cap_  = other.cap_;
            other.data_ = other.inline_ptr();
            other.size_ = 0;
            other.cap_  = InlineN;
        } else {
            for (std::size_t i = 0; i < other.size_; ++i) {
                emplace_back(std::move(other.data_[i]));
            }
            other.clear();
        }
    }

    CHTTP_FORCE_INLINE void reserve(std::size_t new_cap) noexcept {
        if (new_cap <= cap_) return;
        grow(new_cap);
    }

    CHTTP_FORCE_INLINE void push_back(const T& v) noexcept {
        if (CHTTP_UNLIKELY(size_ == cap_)) grow(cap_ * 2);
        ::new (static_cast<void*>(data_ + size_)) T(v);
        ++size_;
    }

    CHTTP_FORCE_INLINE void push_back(T&& v) noexcept {
        if (CHTTP_UNLIKELY(size_ == cap_)) grow(cap_ * 2);
        ::new (static_cast<void*>(data_ + size_)) T(std::move(v));
        ++size_;
    }

    template <typename... Args>
    CHTTP_FORCE_INLINE T& emplace_back(Args&&... args) noexcept {
        if (CHTTP_UNLIKELY(size_ == cap_)) grow(cap_ * 2);
        T* p = ::new (static_cast<void*>(data_ + size_)) T(std::forward<Args>(args)...);
        ++size_;
        return *p;
    }

    CHTTP_FORCE_INLINE void clear() noexcept {
        if constexpr (!std::is_trivially_destructible_v<T>) {
            for (std::size_t i = size_; i > 0; --i) {
                data_[i - 1].~T();
            }
        }
        size_ = 0;
    }

    [[nodiscard]] CHTTP_FORCE_INLINE bool is_heap() const noexcept { return data_ != inline_ptr(); }
    [[nodiscard]] CHTTP_FORCE_INLINE T* data() noexcept { return data_; }
    [[nodiscard]] CHTTP_FORCE_INLINE const T* data() const noexcept { return data_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t size() const noexcept { return size_; }
    [[nodiscard]] CHTTP_FORCE_INLINE std::size_t capacity() const noexcept { return cap_; }
    [[nodiscard]] CHTTP_FORCE_INLINE bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] CHTTP_FORCE_INLINE T& operator[](std::size_t i) noexcept { return data_[i]; }
    [[nodiscard]] CHTTP_FORCE_INLINE const T& operator[](std::size_t i) const noexcept { return data_[i]; }
    [[nodiscard]] CHTTP_FORCE_INLINE iterator begin() noexcept { return data_; }
    [[nodiscard]] CHTTP_FORCE_INLINE iterator end() noexcept { return data_ + size_; }
    [[nodiscard]] CHTTP_FORCE_INLINE const_iterator begin() const noexcept { return data_; }
    [[nodiscard]] CHTTP_FORCE_INLINE const_iterator end() const noexcept { return data_ + size_; }

private:
    CHTTP_FORCE_INLINE T* inline_ptr() noexcept { return reinterpret_cast<T*>(inline_storage_); }
    CHTTP_FORCE_INLINE const T* inline_ptr() const noexcept { return reinterpret_cast<const T*>(inline_storage_); }

    CHTTP_NOINLINE void grow(std::size_t new_cap) noexcept {
        auto* next = static_cast<T*>(::operator new(sizeof(T) * new_cap));
        if constexpr (std::is_trivially_copyable_v<T>) {
            if (size_ > 0) std::memcpy(next, data_, sizeof(T) * size_);
        } else {
            for (std::size_t i = 0; i < size_; ++i) {
                ::new (static_cast<void*>(next + i)) T(std::move(data_[i]));
                data_[i].~T();
            }
        }
        if (is_heap()) ::operator delete(data_);
        data_ = next;
        cap_ = new_cap;
    }

    T*                      data_;
    std::size_t             size_;
    std::size_t             cap_;
    alignas(T) std::uint8_t inline_storage_[sizeof(T) * InlineN];
};

} // namespace chttp
