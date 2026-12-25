cmake_minimum_required(VERSION 3.16)
project(bench_cinatra LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CINATRA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../deps/cinatra" CACHE PATH "Path to cinatra source")

add_executable(bench_cinatra main.cpp)
target_include_directories(bench_cinatra PRIVATE
    "${CINATRA_DIR}/include"
    "${CINATRA_DIR}/include/cinatra/ylt"
    "${CINATRA_DIR}/include/cinatra/ylt/standalone"
)
find_package(Threads REQUIRED)
target_link_libraries(bench_cinatra PRIVATE Threads::Threads)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(bench_cinatra PRIVATE -O3 -fcoroutines)
endif()
