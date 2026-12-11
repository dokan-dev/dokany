# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Dokan Project Contributors

cmake_minimum_required(VERSION 3.22)

project(dokan_bench LANGUAGES CXX)

if(NOT WIN32)
  message(FATAL_ERROR
      "dokan_bench targets Windows Win32/NT filesystem APIs and requires WIN32.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(PROJECT_IS_TOP_LEVEL)
  if(NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  endif()

  get_property(_bench_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
  if(NOT _bench_is_multi_config AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build configuration" FORCE)
  endif()

  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
  set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/$<CONFIG>")
  set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/$<CONFIG>")
endif()

option(BENCH_WERROR "Treat compiler warnings as errors" OFF)
option(BENCH_BUILD_TESTS "Build bench_self_test hermetic unit tests" ON)

# Reuse Layer 1 helpers (ntfs_helpers) and GoogleTest pinned in
# tests/fstest/deps.json via EXCLUDE_FROM_ALL without configuring fstest CLI or
# registering fstest_self_test under ctest.
set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
set(FSTEST_BUILD_CLI OFF)
set(FSTEST_WERROR OFF)
if(PROJECT_IS_TOP_LEVEL)
  set(gtest_force_shared_crt OFF)
  set(BUILD_GMOCK OFF)
  set(INSTALL_GTEST OFF)
endif()

add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../fstest"
                 "${CMAKE_BINARY_DIR}/_deps/fstest-build"
                 EXCLUDE_FROM_ALL)

# Acquire nlohmann/json using the exact pin in tests/fstest/deps.json (single
# source of truth; CMAKE_CONFIGURE_DEPENDS is already registered by the
# ../fstest subdirectory above), honoring FSTEST_JSON_SOURCE_DIR /
# FSTEST_JSON_URL / FSTEST_USE_SYSTEM_JSON passed by build_bench.ps1.
set(_bench_deps_json_path "${CMAKE_CURRENT_SOURCE_DIR}/../fstest/deps.json")
file(READ "${_bench_deps_json_path}" _bench_deps_json)
string(JSON _bench_json_url_default GET "${_bench_deps_json}" nlohmann_json url)
string(JSON _bench_json_sha256 GET "${_bench_deps_json}" nlohmann_json sha256)

set(_bench_fetch_ts_arg)
if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.24")
  set(_bench_fetch_ts_arg DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
endif()

add_library(bench_nlohmann_json INTERFACE)
if(TARGET nlohmann_json::nlohmann_json)
  target_link_libraries(bench_nlohmann_json INTERFACE
                        nlohmann_json::nlohmann_json)
elseif(FSTEST_USE_SYSTEM_JSON)
  find_package(nlohmann_json REQUIRED)
  target_link_libraries(bench_nlohmann_json INTERFACE
                        nlohmann_json::nlohmann_json)
elseif(FSTEST_JSON_SOURCE_DIR)
  if(EXISTS "${FSTEST_JSON_SOURCE_DIR}/include/nlohmann/json.hpp")
    target_include_directories(bench_nlohmann_json SYSTEM INTERFACE
                               "${FSTEST_JSON_SOURCE_DIR}/include")
  elseif(EXISTS "${FSTEST_JSON_SOURCE_DIR}/nlohmann/json.hpp")
    target_include_directories(bench_nlohmann_json SYSTEM INTERFACE
                               "${FSTEST_JSON_SOURCE_DIR}")
  else()
    message(FATAL_ERROR
        "FSTEST_JSON_SOURCE_DIR ('${FSTEST_JSON_SOURCE_DIR}') does not "
        "contain nlohmann/json.hpp or include/nlohmann/json.hpp")
  endif()
else()
  set(_bench_json_url "${_bench_json_url_default}")
  if(FSTEST_JSON_URL)
    set(_bench_json_url "${FSTEST_JSON_URL}")
  endif()
  include(FetchContent)
  FetchContent_Declare(
      nlohmann_json
      URL "${_bench_json_url}"
      URL_HASH "SHA256=${_bench_json_sha256}"
      ${_bench_fetch_ts_arg})
  FetchContent_MakeAvailable(nlohmann_json)
  if(EXISTS "${nlohmann_json_SOURCE_DIR}/include/nlohmann/json.hpp")
    target_include_directories(bench_nlohmann_json SYSTEM INTERFACE
                               "${nlohmann_json_SOURCE_DIR}/include")
  elseif(EXISTS "${nlohmann_json_SOURCE_DIR}/nlohmann/json.hpp")
    target_include_directories(bench_nlohmann_json SYSTEM INTERFACE
                               "${nlohmann_json_SOURCE_DIR}")
  else()
    message(FATAL_ERROR
        "Could not locate nlohmann/json.hpp inside '${nlohmann_json_SOURCE_DIR}'")
  endif()
endif()

function(bench_apply_compiler_flags target_name)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND MSVC)
    target_compile_options(${target_name} PRIVATE
        /W4 /utf-8 /clang:-Wall /clang:-Wextra)
    if(BENCH_WERROR)
      target_compile_options(${target_name} PRIVATE /WX)
    endif()
  elseif(MSVC)
    target_compile_options(${target_name} PRIVATE
        /W4 /permissive- /utf-8 /Zc:__cplusplus /MP)
    if(BENCH_WERROR)
      target_compile_options(${target_name} PRIVATE /WX)
    endif()
  endif()
endfunction()

add_library(dokan_bench_lib STATIC
    src/cli_args.cpp
    src/env_info.cpp
    src/json_report.cpp
    src/process_metrics.cpp
    src/stats.cpp
    src/workload.cpp
    src/workload_io.cpp
    src/workloads/concurrency_workloads.cpp
    src/workloads/data_io_workloads.cpp
    src/workloads/dir_enum_workloads.cpp
    src/workloads/metadata_workloads.cpp
    src/workloads/micro_ops_workloads.cpp)

target_include_directories(dokan_bench_lib PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src")

target_link_libraries(dokan_bench_lib PUBLIC
    ntfs_helpers
    bench_nlohmann_json)

bench_apply_compiler_flags(dokan_bench_lib)

add_executable(dokan_bench
    src/main.cpp)

target_link_libraries(dokan_bench PRIVATE
    dokan_bench_lib)

bench_apply_compiler_flags(dokan_bench)
if(MSVC)
  target_link_options(dokan_bench PRIVATE
      $<$<CONFIG:Release>:/OPT:REF;/OPT:ICF>)
endif()

if(BENCH_BUILD_TESTS)
  add_executable(bench_self_test
      unit_tests/cli_args_test.cpp
      unit_tests/json_report_test.cpp
      unit_tests/process_metrics_test.cpp
      unit_tests/stats_test.cpp
      unit_tests/workloads_smoke_test.cpp)

  target_link_libraries(bench_self_test PRIVATE
      dokan_bench_lib
      GTest::gtest_main)

  bench_apply_compiler_flags(bench_self_test)
  if(MSVC)
    target_link_options(bench_self_test PRIVATE
        $<$<CONFIG:Release>:/OPT:REF;/OPT:ICF>)
  endif()

  if(PROJECT_IS_TOP_LEVEL)
    enable_testing()
  endif()
  add_test(NAME bench_self_test COMMAND bench_self_test)
endif()
