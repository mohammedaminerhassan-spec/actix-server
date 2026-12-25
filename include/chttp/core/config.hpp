#pragma once

#include <cstddef>
#include <cstdint>

// ============================================================================
// Platform & Architecture Detection
// ============================================================================
#if defined(_WIN32) || defined(_WIN64)
  #define CHTTP_PLATFORM_WINDOWS 1
#elif defined(__linux__)
  #define CHTTP_PLATFORM_LINUX 1
#elif defined(__APPLE__)
  #define CHTTP_PLATFORM_MACOS 1
#endif

#if defined(__x86_64__) || defined(_M_X64)
  #define CHTTP_ARCH_X64 1
#elif defined(__aarch64__) || defined(_M_ARM64)
  #define CHTTP_ARCH_ARM64 1
#endif

// ============================================================================
// Compiler Hints & Hot-Path Macros
// ============================================================================
#if defined(__GNUC__) || defined(__clang__)
  #define CHTTP_LIKELY(x)   __builtin_expect(!!(x), 1)
  #define CHTTP_UNLIKELY(x) __builtin_expect(!!(x), 0)
  #define CHTTP_FORCE_INLINE inline __attribute__((always_inline))
  #define CHTTP_NOINLINE    __attribute__((noinline))
  #define CHTTP_HOT         __attribute__((hot))
  #define CHTTP_COLD        __attribute__((cold))
  #define CHTTP_RESTRICT    __restrict__
  #define CHTTP_PREFETCH_R(addr) __builtin_prefetch((addr), 0, 3)
  #define CHTTP_PREFETCH_W(addr) __builtin_prefetch((addr), 1, 3)
  #define CHTTP_UNREACHABLE() __builtin_unreachable()
#elif defined(_MSC_VER)
  #define CHTTP_LIKELY(x)   (x)
  #define CHTTP_UNLIKELY(x) (x)
  #define CHTTP_FORCE_INLINE __forceinline
  #define CHTTP_NOINLINE    __declspec(noinline)
  #define CHTTP_HOT
  #define CHTTP_COLD
  #define CHTTP_RESTRICT    __restrict
  #define CHTTP_PREFETCH_R(addr) (void)(addr)
  #define CHTTP_PREFETCH_W(addr) (void)(addr)
  #define CHTTP_UNREACHABLE() __assume(0)
#else
  #define CHTTP_LIKELY(x)   (x)
  #define CHTTP_UNLIKELY(x) (x)
  #define CHTTP_FORCE_INLINE inline
  #define CHTTP_NOINLINE
  #define CHTTP_HOT
  #define CHTTP_COLD
  #define CHTTP_RESTRICT
  #define CHTTP_PREFETCH_R(addr) (void)(addr)
  #define CHTTP_PREFETCH_W(addr) (void)(addr)
  #define CHTTP_UNREACHABLE() ((void)0)
#endif

// ============================================================================
// Hardware Cache & Tuning Constants
// ============================================================================
namespace chttp {

inline constexpr std::size_t kCacheLineSize      = 64;
inline constexpr std::size_t kPageSize           = 4096;
inline constexpr std::size_t kDefaultArenaSize   = 8192;   // 8 KB per request arena
inline constexpr std::size_t kDefaultRecvBufSize = 16384;  // 16 KB power-of-2 ring buffer
inline constexpr std::size_t kDefaultSendBufSize = 16384;  // 16 KB power-of-2 ring buffer
inline constexpr std::size_t kMaxHeaders         = 64;
inline constexpr std::size_t kMaxRouteParams     = 16;
inline constexpr std::size_t kMaxUriLength       = 8192;
inline constexpr std::size_t kDefaultMaxConns    = 16384;
inline constexpr std::size_t kH2MaxFrameSize     = 16384;
inline constexpr std::size_t kH2HeaderTableSize  = 4096;   // Strict RAM cap per H2 conn

} // namespace chttp
