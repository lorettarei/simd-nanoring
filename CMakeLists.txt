cmake_minimum_required(VERSION 3.10)
project(simd_nanoring)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED True)

# Platform-specific SIMD flags
if(CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64|ARM64")
    # ARM: NEON is always available on AArch64
    set(SIMD_FLAGS "")
    message(STATUS "Target: ARM64 (NEON intrinsics)")
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    set(SIMD_FLAGS "-mavx2 -mssse3")
    message(STATUS "Target: x86-64 (AVX2 intrinsics)")
endif()

# Compiler flags
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O3 ${SIMD_FLAGS} -march=native -Wall -Wextra -Wpedantic -Werror")

# Suppress specific warnings that fire in NEON intrinsic usage patterns
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-gnu-anonymous-struct -Wno-nested-anon-types")
endif()

# ------------------------------------------------------------------
# Sanitizers: -DNANORING_SANITIZE=address,undefined  or  =thread
# ------------------------------------------------------------------
set(NANORING_SANITIZE "" CACHE STRING "Sanitizers to enable (e.g. address,undefined or thread)")
if(NANORING_SANITIZE)
    message(STATUS "Sanitizers: ${NANORING_SANITIZE}")
    add_compile_options(-fsanitize=${NANORING_SANITIZE} -fno-sanitize-recover=all
                        -fno-omit-frame-pointer -g -O1)
    add_link_options(-fsanitize=${NANORING_SANITIZE})
endif()

# Threading
find_package(Threads REQUIRED)

# Main pipeline demo
add_executable(simd_nanoring src/main.cpp)
target_include_directories(simd_nanoring PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(simd_nanoring Threads::Threads)

# Experiment suite
add_executable(run_experiments src/experiments.cpp)
target_include_directories(run_experiments PRIVATE ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(run_experiments Threads::Threads)
# Default output path for benchmarks.md, independent of the working directory
target_compile_definitions(run_experiments PRIVATE NANORING_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# Mock data generator (kept for compatibility)
add_executable(generate_data tools/generator.cpp)
target_include_directories(generate_data PRIVATE ${CMAKE_SOURCE_DIR}/include)

# ------------------------------------------------------------------
# Tests (ctest)
# ------------------------------------------------------------------
enable_testing()

foreach(t test_units test_concurrency fuzz_book)
    add_executable(${t} tests/${t}.cpp)
    target_include_directories(${t} PRIVATE ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/tests)
    target_link_libraries(${t} Threads::Threads)
endforeach()

set(NANORING_FUZZ_MESSAGES 2000000 CACHE STRING "Messages for the fuzz_book ctest entry")
add_test(NAME units COMMAND test_units)
add_test(NAME concurrency COMMAND test_concurrency)
add_test(NAME fuzz_book COMMAND fuzz_book --messages ${NANORING_FUZZ_MESSAGES})
