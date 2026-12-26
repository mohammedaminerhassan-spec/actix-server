#pragma once

#include "chttp/core/config.hpp"

#include <chrono>
#include <cstdint>
#include <string_view>

namespace chttp {

// ============================================================================
// 1-Second Cached RFC 7231 / RFC 9110 HTTP Date Header
// ----------------------------------------------------------------------------
// Uses branchless civil-from-days arithmetic (no gmtime_r/strftime) so static
// binaries never pull glibc tzdata/locale pages or perform startup mallocs.
// Returns a ready-to-copy "Date: Fri, 25 Dec 2026 22:30:00 GMT\r\n" slice.
// ============================================================================
class DateCache {
public:
    static constexpr std::size_t kHeaderLen = 37; // "Date: DDD, DD MMM YYYY HH:MM:SS GMT\r\n"

    // Refresh thread-local cached Date header (call at ~1 s granularity).
    CHTTP_FORCE_INLINE static void refresh() noexcept {
        const std::int64_t now_sec = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        auto& st = state();
        if (CHTTP_UNLIKELY(now_sec != st.cached_sec)) {
            st.cached_sec = now_sec;
            format_http_date(now_sec, st.buf);
        }
    }

    // Current cached Unix second (initializes once if never refreshed).
    [[nodiscard]] CHTTP_FORCE_INLINE static std::int64_t current_sec() noexcept {
        auto& st = state();
        if (CHTTP_UNLIKELY(st.cached_sec < 0)) {
            refresh();
        }
        return st.cached_sec;
    }

    // Hot-path zero-syscall getter (initializes once if never refreshed).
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

    // Howard Hinnant's civil_from_days: zero libc tzdata, zero allocations.
    static void format_http_date(std::int64_t epoch_sec, char out[kHeaderLen + 1]) noexcept {
        static constexpr char kDays[7][4] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
        static constexpr char kMonths[12][4] = {
            "Jan", "Feb", "Mar", "Apr", "May", "Jun",
            "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
        };
        static constexpr char kDigits[201] =
            "0001020304050607080910111213141516171819"
            "2021222324252627282930313233343536373839"
            "4041424344454647484950515253545556575859"
            "6061626364656667686970717273747576777879"
            "8081828384858687888990919293949596979899";

        std::int64_t days = epoch_sec / 86400;
        std::int64_t sod  = epoch_sec % 86400;
        if (sod < 0) { sod += 86400; --days; }

        const unsigned hour = static_cast<unsigned>(sod / 3600);
        const unsigned rem  = static_cast<unsigned>(sod % 3600);
        const unsigned min  = rem / 60;
        const unsigned sec  = rem % 60;

        // 1970-01-01 was Thursday (4).
        const unsigned wday = static_cast<unsigned>(((days + 4) % 7 + 7) % 7);

        const std::int64_t z   = days + 719468;
        const std::int64_t era = (z >= 0 ? z : z - 146096) / 146097;
        const unsigned doe     = static_cast<unsigned>(z - era * 146097);
        const unsigned yoe     = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
        std::int64_t year      = static_cast<std::int64_t>(yoe) + era * 400;
        const unsigned doy     = doe - (365 * yoe + yoe / 4 - yoe / 100);
        const unsigned mp      = (5 * doy + 2) / 153;
        const unsigned mday    = doy - (153 * mp + 2) / 5 + 1;
        const unsigned mon     = mp < 10 ? mp + 3 : mp - 9;
        year += (mon <= 2);

        const char* dn = kDays[wday];
        const char* mn = kMonths[mon - 1];
        const unsigned yy_hi = static_cast<unsigned>((year / 100) % 100);
        const unsigned yy_lo = static_cast<unsigned>(year % 100);

        // "Date: DDD, DD MMM YYYY HH:MM:SS GMT\r\n"
        out[0] = 'D'; out[1] = 'a'; out[2] = 't'; out[3] = 'e'; out[4] = ':'; out[5] = ' ';
        out[6] = dn[0]; out[7] = dn[1]; out[8] = dn[2]; out[9] = ','; out[10] = ' ';
        out[11] = kDigits[mday * 2]; out[12] = kDigits[mday * 2 + 1]; out[13] = ' ';
        out[14] = mn[0]; out[15] = mn[1]; out[16] = mn[2]; out[17] = ' ';
        out[18] = kDigits[yy_hi * 2]; out[19] = kDigits[yy_hi * 2 + 1];
        out[20] = kDigits[yy_lo * 2]; out[21] = kDigits[yy_lo * 2 + 1]; out[22] = ' ';
        out[23] = kDigits[hour * 2]; out[24] = kDigits[hour * 2 + 1]; out[25] = ':';
        out[26] = kDigits[min * 2];  out[27] = kDigits[min * 2 + 1];  out[28] = ':';
        out[29] = kDigits[sec * 2];  out[30] = kDigits[sec * 2 + 1];
        out[31] = ' '; out[32] = 'G'; out[33] = 'M'; out[34] = 'T';
        out[35] = '\r'; out[36] = '\n'; out[37] = '\0';
    }
};

} // namespace chttp
