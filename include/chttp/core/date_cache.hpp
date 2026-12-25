#pragma once

#include "chttp/core/config.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string_view>

namespace chttp {

// ============================================================================
// 1-Second Cached RFC 7231 HTTP Date Header
// ----------------------------------------------------------------------------
// Eliminates expensive gmtime()/strftime() on every HTTP response!
// Returns a ready-to-copy "Date: Fri, 25 Dec 2026 22:30:00 GMT\r\n" slice.
// ============================================================================
class DateCache {
public:
    static constexpr std::size_t kHeaderLen = 37; // "Date: DDD, DD MMM YYYY HH:MM:SS GMT\r\n"

    // Refresh thread-local cached Date header (call occasionally, e.g. once per EventLoop poll)
    CHTTP_FORCE_INLINE static void refresh() noexcept {
        const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        auto& st = state();
        if (CHTTP_UNLIKELY(now_sec != st.cached_sec)) {
            st.cached_sec = now_sec;
            std::time_t t = static_cast<std::time_t>(now_sec);
            std::tm gmt{};
#if defined(CHTTP_PLATFORM_WINDOWS)
            gmtime_s(&gmt, &t);
#else
            gmtime_r(&t, &gmt);
#endif
            std::strftime(st.buf, sizeof(st.buf), "Date: %a, %d %b %Y %H:%M:%S GMT\r\n", &gmt);
        }
    }

    // Hot-path zero-syscall getter (initializes once if never refreshed)
    [[nodiscard]] CHTTP_FORCE_INLINE static std::string_view header_line() noexcept {
        auto& st = state();
        if (CHTTP_UNLIKELY(st.cached_sec < 0)) {
            refresh();
        }
        return {st.buf, kHeaderLen};
    }

private:
    struct State {
        std::int64_t cached_sec = -1;
        char         buf[kHeaderLen + 1]{};
    };

    CHTTP_FORCE_INLINE static State& state() noexcept {
        thread_local State s;
        return s;
    }
};

} // namespace chttp
