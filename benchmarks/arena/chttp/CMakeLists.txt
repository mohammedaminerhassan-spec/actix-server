cmake_minimum_required(VERSION 3.16)
project(bench_chttp LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CHTTP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CHTTP_BUILD_BENCHMARKS OFF CACHE BOOL "" FORCE)
set(CHTTP_NATIVE_ARCH ON CACHE BOOL "" FORCE)

add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../.." "${CMAKE_CURRENT_BINARY_DIR}/chttp_lib")

add_executable(bench_chttp main.cpp)
target_link_libraries(bench_chttp PRIVATE chttp)
