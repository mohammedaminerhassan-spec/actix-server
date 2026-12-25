cmake_minimum_required(VERSION 3.16)
project(bench_drogon LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Drogon CONFIG REQUIRED)

add_executable(bench_drogon main.cpp)
target_link_libraries(bench_drogon PRIVATE Drogon::Drogon)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(bench_drogon PRIVATE -O3)
endif()
