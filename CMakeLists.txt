cmake_minimum_required(VERSION 3.16)
project(chttp LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(CHTTP_ENABLE_TLS "Enable OpenSSL TLS 1.3 + ALPN support" ON)
option(CHTTP_BUILD_TESTS "Build unit and integration tests" ON)
option(CHTTP_BUILD_BENCHMARKS "Build microbenchmarks" ON)
option(CHTTP_NATIVE_ARCH "Optimize for host CPU (-march=native)" ON)
option(CHTTP_ENABLE_LTO "Enable Link-Time Optimization in Release builds" ON)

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
    target_compile_options(chttp_simdjson PRIVATE -O3)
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
    target_compile_options(chttp_yyjson PRIVATE -O3 $<$<BOOL:${CHTTP_NATIVE_ARCH}>:-march=native>)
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
    target_compile_options(chttp PUBLIC $<$<CONFIG:Release>:-flto>)
    target_link_options(chttp PUBLIC $<$<CONFIG:Release>:-flto>)
    target_compile_options(chttp_simdjson PRIVATE $<$<CONFIG:Release>:-flto>)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(chttp_yyjson PRIVATE $<$<CONFIG:Release>:-flto>)
    endif()
endif()

target_link_libraries(chttp PUBLIC chttp_simdjson chttp_yyjson)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(chttp PUBLIC
        -Wall -Wextra -Wpedantic
        $<$<CONFIG:Release>:-O3 -fno-rtti>
    )
    if(CHTTP_NATIVE_ARCH)
        target_compile_options(chttp PUBLIC $<$<CONFIG:Release>:-march=native>)
    endif()
endif()

if(WIN32)
    target_link_libraries(chttp PUBLIC ws2_32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(chttp PUBLIC Threads::Threads)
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
