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

# ITCH tools: synthetic day-file writer and replay / verify / load-balance report
add_executable(make_itch tools/make_itch.cpp)
target_include_directories(make_itch PRIVATE ${CMAKE_SOURCE_DIR}/include)
add_executable(itch_replay tools/itch_replay.cpp)
target_include_directories(itch_replay PRIVATE ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/tests)

# ------------------------------------------------------------------
# Tests (ctest)
# ------------------------------------------------------------------
enable_testing()

foreach(t test_units test_itch test_concurrency fuzz_book)
    add_executable(${t} tests/${t}.cpp)
    target_include_directories(${t} PRIVATE ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/tests)
    target_link_libraries(${t} Threads::Threads)
endforeach()

set(NANORING_FUZZ_MESSAGES 2000000 CACHE STRING "Messages for the fuzz_book ctest entry")
add_test(NAME units COMMAND test_units)
add_test(NAME itch COMMAND test_itch)
add_test(NAME concurrency COMMAND test_concurrency)
add_test(NAME fuzz_book COMMAND fuzz_book --messages ${NANORING_FUZZ_MESSAGES})

# End to end: synthetic ITCH file -> mmap -> parser -> books, verified.
add_test(NAME itch_make COMMAND make_itch ${CMAKE_BINARY_DIR}/synthetic.itch --messages 1000000 --symbols 800)
add_test(NAME itch_replay_verify COMMAND itch_replay ${CMAKE_BINARY_DIR}/synthetic.itch --verify)
set_tests_properties(itch_make PROPERTIES FIXTURES_SETUP synthetic_itch)
set_tests_properties(itch_replay_verify PROPERTIES FIXTURES_REQUIRED synthetic_itch)
# ...and the checks must actually catch problems: a corrupted file must fail.
add_test(NAME itch_make_corrupt COMMAND make_itch ${CMAKE_BINARY_DIR}/corrupt.itch --messages 100000 --corrupt)
add_test(NAME itch_replay_detects_corruption COMMAND itch_replay ${CMAKE_BINARY_DIR}/corrupt.itch --verify)
set_tests_properties(itch_make_corrupt PROPERTIES FIXTURES_SETUP corrupt_itch)
# Pass only if the verifier ran to completion and reported exactly the two
# injected faults (a crash or sanitizer abort must not count as "detected").
set_tests_properties(itch_replay_detects_corruption PROPERTIES FIXTURES_REQUIRED corrupt_itch
    PASS_REGULAR_EXPRESSION "refs to unknown orders +1[^0-9].*crossed during mkt hours +1[^0-9].*=> FAIL")
