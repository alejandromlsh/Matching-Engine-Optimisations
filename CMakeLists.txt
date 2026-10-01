# 3.20: `ctest --test-dir`, used in the README, needs it (Ubuntu 22.04 ships 3.22).
cmake_minimum_required(VERSION 3.20)
project(MatchingEngine VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)  # the code uses no C++23 feature
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Default to an optimised build: a plain `cmake ..` would otherwise use no -O flag at all.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(BUILD_TESTING "Build tests" ON)
option(ME_HUGE_PAGES "Request transparent huge pages for the large preallocated arrays" ON)
option(ME_SANITIZE "Build every target with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

# Compiler warnings
set(ENGINE_WARNING_FLAGS
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wsign-conversion
    -Wshadow
    -Werror=return-type
)

# Header-only core library
add_library(engine_core INTERFACE)
target_include_directories(engine_core INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_compile_options(engine_core INTERFACE
    ${ENGINE_WARNING_FLAGS}
    $<$<CONFIG:Release>:-O3 -march=native>
    $<$<CONFIG:Debug>:-O0 -g3>
)
if(NOT ME_HUGE_PAGES)
    target_compile_definitions(engine_core INTERFACE ME_HUGE_PAGES=0)
endif()
# Checked build, best with -DCMAKE_BUILD_TYPE=Debug (asserts on): any memory error or
# undefined behaviour aborts the program, so ctest fails on it.
if(ME_SANITIZE)
    target_compile_options(engine_core INTERFACE
        -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(engine_core INTERFACE -fsanitize=address,undefined)
endif()

# The application (optimised order book)
add_executable(matching_engine src/main.cpp)
target_link_libraries(matching_engine PRIVATE engine_core)

# Reference build with the baseline order book. Development tool only:
# scripts/run_benchmarks.sh uses it to check identical output and to compare speed.
add_executable(matching_engine_baseline bench/main_baseline.cpp)
target_link_libraries(matching_engine_baseline PRIVATE engine_core)

# Development tool: the application with the huge-page advice compiled out, so
# scripts/run_benchmarks.sh can measure both in the same session (A/B).
add_executable(matching_engine_nothp src/main.cpp)
target_link_libraries(matching_engine_nothp PRIVATE engine_core)
target_compile_definitions(matching_engine_nothp PRIVATE ME_HUGE_PAGES=0)

# Development tool: per-message latency percentiles of the three books.
# scripts/run_benchmarks.sh adds its tables to the report.
add_executable(bench_latency bench/bench_latency.cpp)
target_link_libraries(bench_latency PRIVATE engine_core)

# Tests
if(BUILD_TESTING)
    enable_testing()
    add_subdirectory(tests)
endif()




