# SPDX-License-Identifier: LGPL-3.0-or-later
# Copyright (C) 2026 Dokan Project Contributors

cmake_minimum_required(VERSION 3.22)

project(dokan_sys_core_test LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(PROJECT_IS_TOP_LEVEL)
  if(MSVC AND NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  endif()
  get_property(_sys_core_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
  if(NOT _sys_core_is_multi_config AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Debug" CACHE STRING "Build configuration" FORCE)
  endif()
endif()

option(SYS_CORE_WERROR "Treat compiler warnings as errors" ON)
option(SYS_CORE_SANITIZERS "Enable ASan (and UBSan on Clang/GCC)" OFF)
option(SYS_CORE_USE_SYSTEM_GTEST
       "Use find_package(GTest REQUIRED) instead of FetchContent" OFF)
set(SYS_CORE_GTEST_SOURCE_DIR "" CACHE PATH
    "Optional local path to GoogleTest source tree")

# Reuse the single pinned GoogleTest version/SHA256 from tests/fstest/deps.json.
set(_deps_json_path "${CMAKE_CURRENT_SOURCE_DIR}/../fstest/deps.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_deps_json_path}")
file(READ "${_deps_json_path}" _deps_json)
string(JSON _gtest_version GET "${_deps_json}" googletest version)
string(JSON _gtest_url_default GET "${_deps_json}" googletest url)
string(JSON _gtest_sha256 GET "${_deps_json}" googletest sha256)

set(SYS_CORE_GTEST_URL
    "${_gtest_url_default}"
    CACHE STRING "GoogleTest v${_gtest_version} archive URL or local path")

set(_sys_core_acquired_gtest FALSE)
if(MSVC AND SYS_CORE_SANITIZERS)
  # Strip CMake's default /RTC* runtime checks before acquiring GoogleTest so
  # Debug + ASan builds do not fail with MSVC D8016 (/RTC1 vs /fsanitize=address).
  foreach(_flag_var IN ITEMS
      CMAKE_C_FLAGS CMAKE_CXX_FLAGS
      CMAKE_C_FLAGS_DEBUG CMAKE_CXX_FLAGS_DEBUG
      CMAKE_C_FLAGS_RELWITHDEBINFO CMAKE_CXX_FLAGS_RELWITHDEBINFO)
    if(DEFINED ${_flag_var} AND NOT "${${_flag_var}}" STREQUAL "")
      string(REGEX REPLACE "[ \t]+" " " ${_flag_var} " ${${_flag_var}} ")
      string(REGEX REPLACE " [/-]RTC[1csu]+ " " " ${_flag_var}
                           "${${_flag_var}}")
      string(STRIP "${${_flag_var}}" ${_flag_var})
    endif()
  endforeach()
endif()
if(NOT TARGET GTest::gtest_main)
  set(_sys_core_acquired_gtest TRUE)
  set(CMAKE_POLICY_DEFAULT_CMP0077 NEW)
  if(NOT DEFINED BUILD_GMOCK)
    set(BUILD_GMOCK OFF)
  endif()
  if(NOT DEFINED INSTALL_GTEST)
    set(INSTALL_GTEST OFF)
  endif()
  if(MSVC AND NOT DEFINED gtest_force_shared_crt)
    if(PROJECT_IS_TOP_LEVEL)
      set(gtest_force_shared_crt OFF)
    elseif(NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY OR
           CMAKE_MSVC_RUNTIME_LIBRARY MATCHES "DLL")
      set(gtest_force_shared_crt ON)
    else()
      set(gtest_force_shared_crt OFF)
    endif()
  endif()
  if(SYS_CORE_USE_SYSTEM_GTEST)
    find_package(GTest REQUIRED)
  elseif(SYS_CORE_GTEST_SOURCE_DIR)
    add_subdirectory("${SYS_CORE_GTEST_SOURCE_DIR}"
                     "${CMAKE_CURRENT_BINARY_DIR}/googletest"
                     EXCLUDE_FROM_ALL)
  else()
    include(FetchContent)
    set(_fetch_ts_arg)
    if(CMAKE_VERSION VERSION_GREATER_EQUAL "3.24")
      set(_fetch_ts_arg DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
    endif()
    FetchContent_Declare(
      googletest
      URL "${SYS_CORE_GTEST_URL}"
      URL_HASH "SHA256=${_gtest_sha256}"
      ${_fetch_ts_arg}
    )
    FetchContent_MakeAvailable(googletest)
  endif()
endif()

set(DOKAN_SYS_CORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../sys/core")

add_library(dokan_sys_core STATIC
  "${DOKAN_SYS_CORE_DIR}/create_rules.c"
  "${DOKAN_SYS_CORE_DIR}/fileinfo_rules.c"
  "${DOKAN_SYS_CORE_DIR}/irp_math.c"
  "${DOKAN_SYS_CORE_DIR}/path_rules.c"
  "${DOKAN_SYS_CORE_DIR}/volume_label.c"
  "${DOKAN_SYS_CORE_DIR}/wire_validate.c"
)
target_include_directories(dokan_sys_core PUBLIC "${DOKAN_SYS_CORE_DIR}")

add_executable(dokan_sys_core_test
  create_rules_test.cpp
  fileinfo_rules_test.cpp
  irp_math_test.cpp
  path_rules_test.cpp
  volume_label_test.cpp
  wire_validate_test.cpp
)
target_link_libraries(dokan_sys_core_test PRIVATE
  dokan_sys_core
  GTest::gtest_main
)

if(MSVC)
  target_compile_options(dokan_sys_core PRIVATE /W4 $<$<BOOL:${SYS_CORE_WERROR}>:/WX>)
  target_compile_options(dokan_sys_core_test PRIVATE /W4 $<$<BOOL:${SYS_CORE_WERROR}>:/WX>)
  if(SYS_CORE_SANITIZERS)
    target_compile_options(dokan_sys_core PRIVATE /fsanitize=address /Zi)
    target_compile_options(dokan_sys_core_test PRIVATE /fsanitize=address /Zi)
    target_link_options(dokan_sys_core_test PRIVATE /INCREMENTAL:NO /DEBUG)
    # Keep STL ASan container annotations consistent across in-tree gtest
    # objects to avoid MSVC LNK2038 (annotate_string/vector/optional).
    if(_sys_core_acquired_gtest)
      foreach(_gt_target IN ITEMS gtest gtest_main)
        if(TARGET ${_gt_target})
          get_target_property(_gt_imported ${_gt_target} IMPORTED)
          if(NOT _gt_imported)
            target_compile_options(${_gt_target} PRIVATE /fsanitize=address /Zi)
          endif()
        endif()
      endforeach()
    endif()
    # Copy MSVC's dynamic ASan runtime DLL next to the test executable before
    # gtest_discover_tests runs it so test discovery and ctest succeed even
    # when the Visual Studio toolchain bin directory is not on PATH.
    get_filename_component(_msvc_bin_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    file(GLOB _msvc_asan_dlls
         "${_msvc_bin_dir}/clang_rt.asan*dynamic*.dll")
    if(_msvc_asan_dlls)
      add_custom_command(TARGET dokan_sys_core_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
          ${_msvc_asan_dlls}
          $<TARGET_FILE_DIR:dokan_sys_core_test>
        COMMENT "Copying MSVC ASan runtime DLL(s) next to dokan_sys_core_test"
      )
    endif()
  endif()
else()
  target_compile_options(dokan_sys_core PRIVATE
    -Wall -Wextra -Wpedantic -Wconversion -Wshadow
    $<$<BOOL:${SYS_CORE_WERROR}>:-Werror>
  )
  target_compile_options(dokan_sys_core_test PRIVATE
    -Wall -Wextra -Wpedantic
    $<$<BOOL:${SYS_CORE_WERROR}>:-Werror>
  )
  if(SYS_CORE_SANITIZERS)
    set(_san_flags
      -fsanitize=address,undefined
      -fno-sanitize-recover=all
      -fno-omit-frame-pointer
    )
    target_compile_options(dokan_sys_core PRIVATE ${_san_flags})
    target_compile_options(dokan_sys_core_test PRIVATE ${_san_flags})
    target_link_options(dokan_sys_core_test PRIVATE ${_san_flags})
    if(_sys_core_acquired_gtest)
      foreach(_gt_target IN ITEMS gtest gtest_main)
        if(TARGET ${_gt_target})
          get_target_property(_gt_imported ${_gt_target} IMPORTED)
          if(NOT _gt_imported)
            target_compile_options(${_gt_target} PRIVATE ${_san_flags})
          endif()
        endif()
      endforeach()
    endif()
  endif()
endif()

enable_testing()
include(GoogleTest)
gtest_discover_tests(dokan_sys_core_test)
