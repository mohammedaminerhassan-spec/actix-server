cmake_minimum_required(VERSION 3.16)
project(bench_chttp LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CHTTP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CHTTP_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(CHTTP_ENABLE_TLS OFF CACHE BOOL "" FORCE) # Plain HTTP arena — match Cinatra without unused OpenSSL RSS
set(CHTTP_NATIVE_ARCH ON CACHE BOOL "" FORCE)
set(CHTTP_MINIMAL_RAM ON CACHE BOOL "" FORCE) # Arena-only: -fno-exceptions/unwind + strip for the RSS column

add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../.." "${CMAKE_CURRENT_BINARY_DIR}/chttp_lib")

add_executable(bench_chttp main.cpp)
target_link_libraries(bench_chttp PRIVATE chttp)
# GCC: -flto=auto parallelizes LTRANS (silences serial-compilation note).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(BENCH_LTO_FLAG -flto=auto)
else()
    set(BENCH_LTO_FLAG -flto)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(chttp PRIVATE $<$<CONFIG:Release>:${BENCH_LTO_FLAG}>)
    target_compile_options(bench_chttp PRIVATE $<$<CONFIG:Release>:-O3 ${BENCH_LTO_FLAG}>)
    target_link_options(bench_chttp PRIVATE $<$<CONFIG:Release>:${BENCH_LTO_FLAG}>)
endif()

# Fully static binary on Linux: no ld.so/libstdc++.so faulted pages at idle
# (lower Idle RSS), same hot code. Arena-only (library users stay dynamic).
# Per-function sections + --gc-sections also drop the unused client path
# from the static binary. -w silences glibc's benign static getaddrinfo
# linker warning (bfd ld has no --no-warn long form; the numeric fast path
# in socket.cpp means the fallback is never taken for IP literals).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_link_options(bench_chttp PRIVATE $<$<CONFIG:Release>:-static -Wl,--gc-sections -Wl,-w>)
    target_compile_options(chttp PRIVATE $<$<CONFIG:Release>:-ffunction-sections -fdata-sections>)
    target_compile_options(bench_chttp PRIVATE $<$<CONFIG:Release>:-ffunction-sections -fdata-sections>)
endif()

# Profile-guided optimization: build with -DCHTTP_PGO=generate, run a short
# wrk training load (graceful exit flushes profile data), then rebuild the
# SAME build dir with -DCHTTP_PGO=use so hot paths get profile-based layout.
#   GCC:   -fprofile-generate / -fprofile-use */
#   Clang: -fprofile-instr-generate / -fprofile-instr-use=<merged .profdata>
set(CHTTP_PGO "" CACHE STRING "PGO stage: generate, use, or empty")
set(CHTTP_PROFDATA "" CACHE FILEPATH "Merged .profdata path (Clang PGO use stage)")
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU")
    if(CHTTP_PGO STREQUAL "generate")
        target_compile_options(chttp PRIVATE -fprofile-generate)
        target_compile_options(bench_chttp PRIVATE -fprofile-generate)
        target_link_options(bench_chttp PRIVATE -fprofile-generate)
    elseif(CHTTP_PGO STREQUAL "use")
        # -fprofile-partial-training: TUs never run during training (clients)
        # have no .gcda — treat them as unexecuted instead of warning.
        target_compile_options(chttp PRIVATE -fprofile-use -fprofile-correction -fprofile-partial-training -Wno-missing-profile)
        target_compile_options(bench_chttp PRIVATE -fprofile-use -fprofile-correction -fprofile-partial-training -Wno-missing-profile)
        target_link_options(bench_chttp PRIVATE -fprofile-use -fprofile-correction)
    endif()
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    if(CHTTP_PGO STREQUAL "generate")
        target_compile_options(chttp PRIVATE -fprofile-instr-generate)
        target_compile_options(bench_chttp PRIVATE -fprofile-instr-generate)
        target_link_options(bench_chttp PRIVATE -fprofile-instr-generate)
    elseif(CHTTP_PGO STREQUAL "use" AND CHTTP_PROFDATA)
        # -Wno-profile-instr-unprofiled: client TUs never run during training.
        target_compile_options(chttp PRIVATE -fprofile-instr-use=${CHTTP_PROFDATA} -Wno-profile-instr-unprofiled)
        target_compile_options(bench_chttp PRIVATE -fprofile-instr-use=${CHTTP_PROFDATA} -Wno-profile-instr-unprofiled)
        target_link_options(bench_chttp PRIVATE -fprofile-instr-use=${CHTTP_PROFDATA})
    endif()
endif()
