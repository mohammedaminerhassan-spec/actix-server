#pragma once

#include "chttp/core/config.hpp"
#include "chttp/core/socket.hpp"
#include "chttp/core/timer_wheel.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace chttp {

enum EventFlags : std::uint32_t {
    kEvNone  = 0,
    kEvRead  = 1u << 0,
    kEvWrite = 1u << 1,
    kEvError = 1u << 2,
    kEvHup   = 1u << 3
};

using EventCallback = void (*)(chttp_socket_t fd, std::uint32_t events, void* user_data) noexcept;

// ============================================================================
// High-Performance Thread-Per-Core EventLoop (Reactor)
// ----------------------------------------------------------------------------
// - Linux: epoll (edge-triggered ready) / io_uring extension hook
// - Windows: WSAPoll compact flat array (zero heap alloc per poll iteration!)
// - Integrated O(1) TimerWheel with zero allocations on hot path
// ============================================================================
class alignas(kCacheLineSize) EventLoop {
public:
    explicit EventLoop(std::size_t max_fds = 4096) noexcept;
    ~EventLoop() noexcept;

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    bool add(chttp_socket_t fd, std::uint32_t events, EventCallback cb, void* user_data) noexcept;
    bool modify(chttp_socket_t fd, std::uint32_t events) noexcept;
    bool remove(chttp_socket_t fd) noexcept;

    // Poll once with timeout_ms; returns number of events dispatched
    int poll_once(int timeout_ms = 10, std::uint64_t now_ms_hint = 0) noexcept;

    // Run until stop() is called
    void run() noexcept;
    void stop() noexcept { running_.store(false, std::memory_order_release); }
    [[nodiscard]] bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }

    [[nodiscard]] TimerWheel& timers() noexcept { return timers_; }
    [[nodiscard]] std::size_t active_fds() const noexcept { return entries_.size(); }
    void set_spin_iters(int n) noexcept { spin_iters_ = n < 0 ? 0 : n; }

private:
    struct FdEntry {
        chttp_socket_t fd        = kInvalidSocket;
        std::uint32_t  events    = 0;
        EventCallback  cb        = nullptr;
        void*          user_data = nullptr;
    };

    std::atomic<bool>    running_{false};
    [[maybe_unused]] std::size_t max_fds_; // used by the Windows WSAPoll path only
    TimerWheel           timers_;
    std::vector<FdEntry> entries_;
    [[maybe_unused]] int  spin_iters_ = 32; // Linux spin-before-block budget (measured best on 4-core arena)
    [[maybe_unused]] bool had_events_ = false; // arms the Linux spin-before-block window

#if defined(CHTTP_PLATFORM_LINUX)
    int              epoll_fd_ = -1;
    std::vector<int> fd_to_idx_;
#endif
};

} // namespace chttp
