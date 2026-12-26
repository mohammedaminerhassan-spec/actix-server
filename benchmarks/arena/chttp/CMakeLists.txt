cmake_minimum_required(VERSION 3.16)
project(bench_chttp LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CHTTP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CHTTP_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(CHTTP_ENABLE_TLS OFF CACHE BOOL "" FORCE) # Plain HTTP arena — match Cinatra without unused OpenSSL RSS
set(CHTTP_NATIVE_ARCH ON CACHE BOOL "" FORCE)

add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../.." "${CMAKE_CURRENT_BINARY_DIR}/chttp_lib")

add_executable(bench_chttp main.cpp)
target_link_libraries(bench_chttp PRIVATE chttp)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(chttp PRIVATE $<$<CONFIG:Release>:-flto>)
    target_compile_options(bench_chttp PRIVATE $<$<CONFIG:Release>:-O3 -flto>)
    target_link_options(bench_chttp PRIVATE $<$<CONFIG:Release>:-flto>)
endif()

# Fully static binary on Linux: no ld.so/libstdc++.so faulted pages at idle
# (lower Idle RSS), same hot code. Arena-only (library users stay dynamic).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_link_options(bench_chttp PRIVATE $<$<CONFIG:Release>:-static>)
endif()

# Profile-guided optimization (GCC only): build with -DCHTTP_PGO=generate, run
# a short wrk training load (graceful exit flushes .gcda), then rebuild the
# SAME build dir with -DCHTTP_PGO=use so hot paths get profile-based layout.
set(CHTTP_PGO "" CACHE STRING "PGO stage: generate, use, or empty")
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
    if(CHTTP_PGO STREQUAL "generate")
        target_compile_options(chttp PRIVATE -fprofile-generate)
        target_compile_options(bench_chttp PRIVATE -fprofile-generate)
        target_link_options(bench_chttp PRIVATE -fprofile-generate)
    elseif(CHTTP_PGO STREQUAL "use")
        target_compile_options(chttp PRIVATE -fprofile-use -fprofile-correction)
        target_compile_options(bench_chttp PRIVATE -fprofile-use -fprofile-correction)
        target_link_options(bench_chttp PRIVATE -fprofile-use -fprofile-correction)
    endif()
endif()
