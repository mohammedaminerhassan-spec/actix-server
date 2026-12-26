#ifndef _GNU_SOURCE
  #define _GNU_SOURCE 1
#endif
#include "chttp/core/event_loop.hpp"

#include <algorithm>

#if defined(CHTTP_PLATFORM_WINDOWS)
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <winsock2.h>
#elif defined(CHTTP_PLATFORM_LINUX)
  #include <sched.h>
  #include <sys/epoll.h>
  #include <unistd.h>
  #ifndef EPOLLBUSYWAIT
    #define EPOLLBUSYWAIT 0x00400000u // linux/eventpoll.h (some glibc headers omit it)
  #endif
#endif

namespace chttp {

EventLoop::EventLoop(std::size_t max_fds) noexcept
    : max_fds_(max_fds)
    , timers_(50, max_fds) {
    // Start compact (128 slots) to minimize idle RSS; grows lazily on demand.
    entries_.reserve(max_fds < 128 ? max_fds : 128);
#if defined(CHTTP_PLATFORM_LINUX)
    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    fd_to_idx_.assign(max_fds < 128 ? max_fds : 128, -1);
#endif
}

EventLoop::~EventLoop() noexcept {
#if defined(CHTTP_PLATFORM_LINUX)
    if (epoll_fd_ >= 0) ::close(epoll_fd_);
#endif
}

bool EventLoop::add(chttp_socket_t fd, std::uint32_t events, EventCallback cb, void* user_data) noexcept {
    if (fd == kInvalidSocket || !cb) return false;
#if defined(CHTTP_PLATFORM_LINUX)
    if (epoll_fd_ < 0 || fd < 0) return false;
    const auto fdi = static_cast<std::size_t>(fd);
    // Prepare tracking storage before epoll_ctl so tracking stays consistent.
    if (fdi >= fd_to_idx_.size()) {
        fd_to_idx_.resize(fdi * 2 + 16, -1);
    }
    if (entries_.size() == entries_.capacity()) {
        entries_.reserve(entries_.capacity() == 0 ? 128 : entries_.capacity() * 2);
    }
    epoll_event ev{};
    // Store fd (never a dangling heap/vector pointer!)
    ev.data.u64 = static_cast<std::uint64_t>(fd);
    ev.events = ((events & kEvRead) ? static_cast<std::uint32_t>(EPOLLIN) : 0u) |
                ((events & kEvWrite) ? static_cast<std::uint32_t>(EPOLLOUT) : 0u) |
                static_cast<std::uint32_t>(EPOLLERR | EPOLLHUP | EPOLLET | EPOLLBUSYWAIT);
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) != 0) {
        return false;
    }
    fd_to_idx_[fdi] = static_cast<int>(entries_.size());
    entries_.push_back(FdEntry{fd, events, cb, user_data});
    return true;
#else
    if (entries_.size() >= max_fds_) return false;
    entries_.push_back(FdEntry{fd, events, cb, user_data});
    return true;
#endif
}

bool EventLoop::modify(chttp_socket_t fd, std::uint32_t events) noexcept {
#if defined(CHTTP_PLATFORM_LINUX)
    const auto fdi = static_cast<std::size_t>(fd);
    if (fd < 0 || fdi >= fd_to_idx_.size()) return false;
    const int idx = fd_to_idx_[fdi];
    if (idx < 0 || static_cast<std::size_t>(idx) >= entries_.size()) return false;
    auto& e = entries_[static_cast<std::size_t>(idx)];
    if (e.events == events) return true; // skip redundant syscall!
    e.events = events;
    epoll_event ev{};
    ev.data.u64 = static_cast<std::uint64_t>(fd);
    ev.events = ((events & kEvRead) ? static_cast<std::uint32_t>(EPOLLIN) : 0u) |
                ((events & kEvWrite) ? static_cast<std::uint32_t>(EPOLLOUT) : 0u) |
                static_cast<std::uint32_t>(EPOLLERR | EPOLLHUP | EPOLLET | EPOLLBUSYWAIT);
    return ::epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ev) == 0;
#else
    for (auto& e : entries_) {
        if (e.fd == fd) {
            if (e.events == events) return true; // skip redundant syscall!
            e.events = events;
            return true;
        }
    }
    return false;
#endif
}

bool EventLoop::remove(chttp_socket_t fd) noexcept {
#if defined(CHTTP_PLATFORM_LINUX)
    if (epoll_fd_ >= 0) {
        ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
    }
    const auto fdi = static_cast<std::size_t>(fd);
    if (fd < 0 || fdi >= fd_to_idx_.size()) return false;
    const int idx = fd_to_idx_[fdi];
    if (idx < 0) return false;
    const auto uidx = static_cast<std::size_t>(idx);
    const auto last_idx = entries_.size() - 1;
    if (uidx != last_idx) {
        entries_[uidx] = entries_[last_idx];
        fd_to_idx_[static_cast<std::size_t>(entries_[uidx].fd)] = idx;
    }
    entries_.pop_back();
    fd_to_idx_[fdi] = -1;
    return true;
#else
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].fd == fd) {
            entries_[i] = entries_.back();
            entries_.pop_back();
            return true;
        }
    }
    return false;
#endif
}

int EventLoop::poll_once(int timeout_ms, std::uint64_t now_ms_hint) noexcept {
#if defined(CHTTP_PLATFORM_LINUX)
    if (epoll_fd_ < 0) return -1;
    static constexpr int kMaxEvents = 256;
    epoll_event evs[kMaxEvents];
    int n = 0;
    // Spin-before-block: after a busy poll, briefly re-check with timeout 0
    // before sleeping in epoll_wait. Closed-loop clients typically send the
    // next request within a few microseconds of our reply; catching it here
    // skips the sleep/wakeup latency entirely. sched_yield() between empty
    // checks lets a co-resident client thread (wrk on shared cores) run and
    // produce the next request instead of being starved by the spinner.
    // Under load the first non-blocking check succeeds, so it costs nothing.
    if (timeout_ms > 0 && had_events_ && spin_iters_ > 0) {
        for (int s = 0; s < spin_iters_; ++s) {
            n = ::epoll_wait(epoll_fd_, evs, kMaxEvents, 0);
            if (n != 0) break;
            ::sched_yield();
        }
    }
    if (n == 0) n = ::epoll_wait(epoll_fd_, evs, kMaxEvents, timeout_ms);
    had_events_ = n > 0;
    if (n > 0) {
        // Single-pass dispatch directly from kernel `evs[]` (no 6 KB stack copy pass!).
        // Re-reading `fd_to_idx_[fd]` before each callback also guards against an earlier
        // callback in the same batch closing another ready fd.
        for (int i = 0; i < n; ++i) {
            const auto fd = static_cast<chttp_socket_t>(evs[i].data.u64);
            const auto fdi = static_cast<std::size_t>(fd);
            if (fd < 0 || fdi >= fd_to_idx_.size()) continue;
            const int idx = fd_to_idx_[fdi];
            if (idx < 0 || static_cast<std::size_t>(idx) >= entries_.size()) continue;
            const auto e = entries_[static_cast<std::size_t>(idx)];
            if (e.fd != fd || !e.cb) continue;
            std::uint32_t flags = kEvNone;
            if (evs[i].events & EPOLLIN)  flags |= kEvRead;
            if (evs[i].events & EPOLLOUT) flags |= kEvWrite;
            if (evs[i].events & EPOLLERR) flags |= kEvError;
            if (evs[i].events & EPOLLHUP) flags |= kEvHup;
            e.cb(fd, flags, e.user_data);
        }
    }
    timers_.tick(now_ms_hint ? now_ms_hint : steady_now_ms());
    return n;
#elif defined(CHTTP_PLATFORM_WINDOWS)
    const std::size_t count = entries_.size();
    if (count == 0) {
        if (timeout_ms > 0) ::Sleep(static_cast<DWORD>(timeout_ms));
        timers_.tick(now_ms_hint ? now_ms_hint : steady_now_ms());
        return 0;
    }

    WSAPOLLFD stack_pfds[256];
    std::vector<WSAPOLLFD> heap_pfds;
    WSAPOLLFD* pfds = stack_pfds;
    if (count > 256) {
        heap_pfds.resize(count);
        pfds = heap_pfds.data();
    }

    for (std::size_t i = 0; i < count; ++i) {
        pfds[i].fd = static_cast<SOCKET>(entries_[i].fd);
        short ev = 0;
        if (entries_[i].events & kEvRead)  ev |= POLLIN;
        if (entries_[i].events & kEvWrite) ev |= POLLOUT;
        pfds[i].events = ev;
        pfds[i].revents = 0;
    }

    const int n = ::WSAPoll(pfds, static_cast<ULONG>(count), timeout_ms);
    if (n > 0) {
        struct Dispatch { chttp_socket_t fd; std::uint32_t rev; EventCallback cb; void* ud; };
        Dispatch stack_disp[128];
        std::vector<Dispatch> heap_disp;
        std::size_t dcount = 0;

        for (std::size_t i = 0; i < count; ++i) {
            if (pfds[i].revents == 0) continue;
            std::uint32_t rev = kEvNone;
            if (pfds[i].revents & POLLIN)  rev |= kEvRead;
            if (pfds[i].revents & POLLOUT) rev |= kEvWrite;
            if (pfds[i].revents & POLLERR) rev |= kEvError;
            if (pfds[i].revents & POLLHUP) rev |= kEvHup;
            if (dcount < 128 && heap_disp.empty()) {
                stack_disp[dcount++] = {entries_[i].fd, rev, entries_[i].cb, entries_[i].user_data};
            } else {
                if (heap_disp.empty()) heap_disp.assign(stack_disp, stack_disp + dcount);
                heap_disp.push_back({entries_[i].fd, rev, entries_[i].cb, entries_[i].user_data});
            }
        }

        if (heap_disp.empty()) {
            for (std::size_t i = 0; i < dcount; ++i) {
                stack_disp[i].cb(stack_disp[i].fd, stack_disp[i].rev, stack_disp[i].ud);
            }
        } else {
            for (const auto& d : heap_disp) {
                d.cb(d.fd, d.rev, d.ud);
            }
        }
    }
    timers_.tick(now_ms_hint ? now_ms_hint : steady_now_ms());
    return n;
#else
    (void)timeout_ms;
    timers_.tick(now_ms_hint ? now_ms_hint : steady_now_ms());
    return 0;
#endif
}

void EventLoop::run() noexcept {
    running_.store(true, std::memory_order_release);
    while (running_.load(std::memory_order_acquire)) {
        poll_once(10);
    }
}

} // namespace chttp
