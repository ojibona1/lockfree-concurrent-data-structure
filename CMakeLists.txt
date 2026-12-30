cmake_minimum_required(VERSION 3.16)
project(lockfree_queue LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(LF_BUILD_TESTS "Build the test suite" ON)
option(LF_BUILD_BENCH "Build the benchmark" ON)
option(LF_TSAN "Build with ThreadSanitizer" OFF)
option(LF_ASAN "Build with AddressSanitizer + UndefinedBehaviorSanitizer" OFF)

if(LF_TSAN AND LF_ASAN)
    message(FATAL_ERROR "Choose at most one of LF_TSAN and LF_ASAN")
endif()
if(LF_TSAN)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=thread)
elseif(LF_ASAN)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -g)
    add_link_options(-fsanitize=address,undefined)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options(-Wall -Wextra -Wpedantic -Wconversion -Wshadow)
endif()

find_package(Threads REQUIRED)

add_library(lfqueue STATIC src/hazard_pointers.cpp)
target_include_directories(lfqueue PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(lfqueue PUBLIC cxx_std_17)
target_link_libraries(lfqueue PUBLIC Threads::Threads)

if(LF_BUILD_TESTS)
    enable_testing()
    add_executable(queue_tests tests/test_queue.cpp)
    target_link_libraries(queue_tests PRIVATE lfqueue)
    add_test(NAME queue_tests COMMAND queue_tests)
endif()

if(LF_BUILD_BENCH)
    add_executable(queue_bench bench/benchmark.cpp)
    target_link_libraries(queue_bench PRIVATE lfqueue)
endif()
