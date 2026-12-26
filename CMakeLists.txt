cmake_minimum_required(VERSION 3.16)
project(chttp LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(CHTTP_ENABLE_TLS "Enable OpenSSL TLS 1.3 + ALPN support" ON)
option(CHTTP_BUILD_TESTS "Build unit and integration tests" ON)
option(CHTTP_BUILD_BENCHMARKS "Build microbenchmarks" ON)
option(CHTTP_NATIVE_ARCH "Optimize for host CPU (x86-64-v3 baseline + native tuning)" ON)
option(CHTTP_ENABLE_LTO "Enable Link-Time Optimization in Release builds" ON)
option(CHTTP_MINIMAL_RAM "Minimize static binary size & idle RSS (-fno-exceptions, no unwind tables, strip)" OFF)

# Architecture flags: on x86-64 use the portable x86-64-v3 baseline (AVX2/BMI2,
# covers every explicit SIMD path in this codebase) with native tuning.
# -march=native additionally spams GCC ≥15 with '-mavx10.1 is aliased to 512
# bit' warnings on AVX10 hosts and bakes in a non-portable ISA.
set(CHTTP_ARCH_FLAGS "")
if(CHTTP_NATIVE_ARCH AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|amd64|i[3-6]86")
        set(CHTTP_ARCH_FLAGS -march=x86-64-v3 -mtune=native)
    else()
        set(CHTTP_ARCH_FLAGS -march=native)
    endif()
endif()
set(CHTTP_ARCH_FLAGS_RELEASE "")
foreach(_f IN LISTS CHTTP_ARCH_FLAGS)
    list(APPEND CHTTP_ARCH_FLAGS_RELEASE "$<$<CONFIG:Release>:${_f}>")
endforeach()

# GCC: -flto=auto parallelizes LTRANS jobs (no more serial-compilation note).
# Clang has no =auto jobserver mode; plain -flto there.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(CHTTP_LTO_FLAG -flto=auto)
else()
    set(CHTTP_LTO_FLAG -flto)
endif()

# ============================================================================
# simdjson (vendored singleheader)
# ============================================================================
add_library(chttp_simdjson STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/simdjson/simdjson.cpp"
)
target_include_directories(chttp_simdjson PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/simdjson"
)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(chttp_simdjson PRIVATE -O3 $<$<CONFIG:Release>:-ffunction-sections -fdata-sections>)
endif()

# ============================================================================
# yyjson (vendored C library for ultra-fast small-DOM parsing & serialization)
# ============================================================================
add_library(chttp_yyjson STATIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/yyjson/yyjson.c"
)
target_include_directories(chttp_yyjson PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/yyjson"
)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(chttp_yyjson PRIVATE -O3 ${CHTTP_ARCH_FLAGS} $<$<CONFIG:Release>:-ffunction-sections -fdata-sections>)
endif()

# ============================================================================
# Chttp Core Library
# ============================================================================
add_library(chttp STATIC
    src/core/socket.cpp
    src/core/event_loop.cpp
    src/tls/tls_context.cpp
    src/http/http1_parser.cpp
    src/http/http2_codec.cpp
    src/http/http2_session.cpp
    src/http/router.cpp
    src/http/http_server.cpp
    src/http/http_client.cpp
    src/ws/websocket.cpp
    src/ws/ws_client.cpp
)

target_include_directories(chttp PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

# LTO in Release: cross-TU inlining (parser/router/builder) for consumers that
# link chttp. The arena bench CMake also passes -flto (duplicates are harmless).
if(CHTTP_ENABLE_LTO AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(chttp PUBLIC $<$<CONFIG:Release>:${CHTTP_LTO_FLAG}>)
    target_link_options(chttp PUBLIC $<$<CONFIG:Release>:${CHTTP_LTO_FLAG}>)
    target_compile_options(chttp_simdjson PRIVATE $<$<CONFIG:Release>:${CHTTP_LTO_FLAG}>)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(chttp_yyjson PRIVATE $<$<CONFIG:Release>:${CHTTP_LTO_FLAG}>)
    endif()
endif()

target_link_libraries(chttp PUBLIC chttp_simdjson chttp_yyjson)

# GCC 14/15 false-positive -Wstringop-overflow in Http1Builder::write_raw's
# word-copy loop (bounds are proven by the pos_+n>cap_ entry check; the
# analyzer cannot track pos_ across inlined build_response). The in-header
# pragma does not survive LTO, so silence it at compile + link (LTO phase).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_options(chttp PUBLIC -Wno-stringop-overflow)
    target_link_options(chttp PUBLIC -Wno-stringop-overflow)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(chttp PUBLIC
        -Wall -Wextra -Wpedantic
        $<$<CONFIG:Release>:-O3 -fno-rtti -ffunction-sections -fdata-sections>
    )
    if(CHTTP_MINIMAL_RAM)
        target_compile_options(chttp PRIVATE
            $<$<CONFIG:Release>:-fno-exceptions -fno-asynchronous-unwind-tables -fno-unwind-tables>
        )
        target_compile_options(chttp_simdjson PRIVATE
            $<$<CONFIG:Release>:-fno-exceptions -fno-asynchronous-unwind-tables -fno-unwind-tables>
        )
        if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(chttp_yyjson PRIVATE
                $<$<CONFIG:Release>:-fno-asynchronous-unwind-tables -fno-unwind-tables>
            )
        endif()
    endif()
    if(NOT APPLE AND NOT WIN32)
        target_link_options(chttp PUBLIC $<$<CONFIG:Release>:-Wl,--gc-sections>)
        if(CHTTP_MINIMAL_RAM)
            target_link_options(chttp PUBLIC $<$<CONFIG:Release>:-Wl,-s>)
        endif()
    endif()
    if(CHTTP_NATIVE_ARCH)
        target_compile_options(chttp PUBLIC ${CHTTP_ARCH_FLAGS_RELEASE})
    endif()
endif()

if(WIN32)
    target_link_libraries(chttp PUBLIC ws2_32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(chttp PUBLIC Threads::Threads)
    # Optional io_uring backend (Linux): batched recv across connections.
    # Missing liburing (or kernel without io_uring) falls back to epoll.
    # Prefer the static archive: consumers may link fully static binaries
    # (the arena bench does), where a shared liburing.so cannot be used.
    set(_chttp_uring_suffixes ${CMAKE_FIND_LIBRARY_SUFFIXES})
    set(CMAKE_FIND_LIBRARY_SUFFIXES ".a;.so")
    find_library(CHTTP_URING_LIBRARY NAMES uring)
    set(CMAKE_FIND_LIBRARY_SUFFIXES ${_chttp_uring_suffixes})
    if(CHTTP_URING_LIBRARY)
        message(STATUS "Chttp: liburing found (${CHTTP_URING_LIBRARY}) — io_uring backend enabled")
        target_link_libraries(chttp PUBLIC ${CHTTP_URING_LIBRARY})
        target_compile_definitions(chttp PUBLIC CHTTP_HAS_LIBURING=1)
    else()
        message(STATUS "Chttp: liburing not found — epoll backend only")
    endif()
endif()

if(CHTTP_ENABLE_TLS)
    find_package(OpenSSL QUIET)
    if(OpenSSL_FOUND)
        message(STATUS "Chttp: OpenSSL found (${OPENSSL_VERSION}) — TLS 1.3 + ALPN enabled")
        target_compile_definitions(chttp PUBLIC CHTTP_ENABLE_TLS=1)
        target_link_libraries(chttp PUBLIC OpenSSL::SSL OpenSSL::Crypto)
    else()
        message(STATUS "Chttp: OpenSSL not found — building without TLS")
    endif()
endif()

# ============================================================================
# Tests & Benchmarks
# ============================================================================
if(CHTTP_BUILD_TESTS)
    add_executable(chttp_tests tests/test_all.cpp)
    target_link_libraries(chttp_tests PRIVATE chttp)
endif()

if(CHTTP_BUILD_BENCHMARKS)
    add_executable(chttp_bench benchmarks/bench_all.cpp)
    target_link_libraries(chttp_bench PRIVATE chttp)
endif()
