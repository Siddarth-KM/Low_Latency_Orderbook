cmake_minimum_required(VERSION 3.25)
project(orderbook LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
# Release CRT everywhere: the sanitizers do not support the debug CRT on Windows.
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreadedDLL)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

set(OB_ARCH "znver5" CACHE STRING "-march value; use x86-64-v3 for a portable AVX2 build")
set(OB_SANITIZE "" CACHE STRING "Comma-separated sanitizers")
set(OB_PGO "" CACHE STRING "generate | use")
set(OB_PGO_PROFILE "${CMAKE_SOURCE_DIR}/build/ob.profdata" CACHE FILEPATH "Merged profile for OB_PGO=use")
option(OB_LTO "ThinLTO" OFF)

# Global, not per-target: the MSVC STL refuses to link instrumented with uninstrumented code.
if(OB_SANITIZE)
  add_compile_options(-fsanitize=${OB_SANITIZE} -fno-sanitize-recover=all -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${OB_SANITIZE})
  if(WIN32)  # the ASan runtime is a DLL that is not on PATH
    get_filename_component(_llvm_bin ${CMAKE_CXX_COMPILER} DIRECTORY)
    file(GLOB _asan_dll ${_llvm_bin}/../lib/clang/*/lib/windows/clang_rt.asan_dynamic-x86_64.dll)
    file(COPY ${_asan_dll} DESTINATION ${CMAKE_BINARY_DIR}/bin)
  endif()
endif()

add_library(ob INTERFACE)
target_include_directories(ob INTERFACE include)
target_compile_options(ob INTERFACE -march=${OB_ARCH} -Wall -Wextra -Wpedantic -Wno-unused-parameter)
target_compile_definitions(ob INTERFACE _CRT_SECURE_NO_WARNINGS)
if(WIN32)
  target_link_options(ob INTERFACE -fuse-ld=lld)
  target_link_libraries(ob INTERFACE advapi32)
endif()
if(OB_LTO)
  target_compile_options(ob INTERFACE -flto=thin)
  target_link_options(ob INTERFACE -flto=thin)
endif()
if(OB_PGO STREQUAL "generate")
  target_compile_options(ob INTERFACE -fprofile-generate)
  target_link_options(ob INTERFACE -fprofile-generate)
elseif(OB_PGO STREQUAL "use")
  target_compile_options(ob INTERFACE -fprofile-use=${OB_PGO_PROFILE})
endif()

include(FetchContent)
FetchContent_Declare(googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.zip
  DOWNLOAD_EXTRACT_TIMESTAMP ON EXCLUDE_FROM_ALL)
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_Declare(zlib-ng
  URL https://github.com/zlib-ng/zlib-ng/archive/refs/tags/2.2.4.zip
  DOWNLOAD_EXTRACT_TIMESTAMP ON EXCLUDE_FROM_ALL)
set(ZLIB_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(ZLIBNG_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest zlib-ng)

add_executable(timer_check apps/timer_check.cpp)
target_link_libraries(timer_check PRIVATE ob)

add_executable(itch_filter apps/itch_filter.cpp)
target_link_libraries(itch_filter PRIVATE ob zlibstatic)
target_include_directories(itch_filter SYSTEM PRIVATE ${zlib-ng_BINARY_DIR} ${zlib-ng_SOURCE_DIR})

add_executable(itch_stress apps/itch_stress.cpp)
target_link_libraries(itch_stress PRIVATE ob zlibstatic)
target_include_directories(itch_stress SYSTEM PRIVATE ${zlib-ng_BINARY_DIR} ${zlib-ng_SOURCE_DIR})

add_executable(itch_replay apps/itch_replay.cpp)
target_link_libraries(itch_replay PRIVATE ob)

add_executable(itch_export apps/itch_export.cpp)
target_link_libraries(itch_export PRIVATE ob)

add_executable(simulate apps/simulate.cpp)
target_link_libraries(simulate PRIVATE ob)

add_executable(bench_latency apps/bench_latency.cpp)
target_link_libraries(bench_latency PRIVATE ob)

if(OB_ARCH MATCHES "znver[45]")  # compares AVX-512 with AVX2 and scalar, so it needs all three
  add_executable(bench_simd apps/bench_simd.cpp)
  target_link_libraries(bench_simd PRIVATE ob)
endif()

enable_testing()
include(GoogleTest)
add_executable(unit_tests tests/test_components.cpp tests/test_engine.cpp tests/test_simulator.cpp)
target_compile_definitions(unit_tests PRIVATE OB_PARAMS="${CMAKE_SOURCE_DIR}/config/AAPL.params")
target_link_libraries(unit_tests PRIVATE ob GTest::gtest_main)
gtest_discover_tests(unit_tests)

add_executable(fuzz_engine tests/fuzz_engine.cpp)
target_link_libraries(fuzz_engine PRIVATE ob)
add_test(NAME fuzz_engine COMMAND fuzz_engine 300000 1)
