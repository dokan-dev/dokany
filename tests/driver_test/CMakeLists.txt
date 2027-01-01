cmake_minimum_required(VERSION 3.22)

project(dokan_driver_test LANGUAGES C CXX)

if(NOT WIN32)
  message(FATAL_ERROR
      "dokan_driver_test targets Windows kernel driver APIs and requires WIN32.")
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(PROJECT_IS_TOP_LEVEL)
  if(NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
  endif()

  get_property(_dt_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
  if(NOT _dt_is_multi_config AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build configuration" FORCE)
  endif()

  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
  set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/$<CONFIG>")
  set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/$<CONFIG>")
endif()

option(DRIVER_TEST_WERROR "Treat compiler warnings as errors" OFF)

# Reuse Layer 1 helpers (ntfs_helpers), fstest_cli_lib (JSON baseline/xfail
# engine and scorecard), and the single pinned GoogleTest / nlohmann/json
# definitions from tests/fstest/deps.json via EXCLUDE_FROM_ALL without building
# ntfs_suite, dokan_fstest, or fstest_self_test.
set(FSTEST_BUILD_CLI ON CACHE BOOL "" FORCE)
set(FSTEST_WERROR OFF CACHE BOOL "" FORCE)
set(gtest_force_shared_crt OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)

add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../fstest"
                 "${CMAKE_BINARY_DIR}/_deps/fstest-build"
                 EXCLUDE_FROM_ALL)

set(DRIVER_TEST_HARNESS_SOURCES
    src/harness/async_io.cpp
    src/harness/baseline_runner.cpp
    src/harness/controllable_fs.cpp
    src/harness/dokan_loader.cpp
    src/harness/event_log_helpers.cpp
    src/harness/gate.cpp
    src/harness/mount_allocator.cpp
    src/harness/notify_helpers.cpp
    src/harness/nt_object_directory.cpp
    src/harness/raw_ioctl.cpp
    src/harness/scoped_mount.cpp
    src/harness/subprocess_helpers.cpp
    src/harness/test_config.cpp
    src/harness/token_helpers.cpp)

# Drop-in list of regression suites (see README 'Adding Suites').
set(DRIVER_TEST_SUITE_SOURCES
    src/suites/smoke_test.cpp
    src/suites/cancel_test.cpp
    src/suites/teardown_and_mount_test.cpp
    src/suites/ioctl_security_and_bounds_test.cpp
    src/suites/notifications_test.cpp
    src/suites/paging_and_fcb_lock_test.cpp
    src/suites/dokan_filename_test.cpp
    src/suites/dokan_open_table_test.cpp
    src/suites/dokan_event_result_test.cpp
    src/suites/unc_routing_test.cpp
    src/suites/issue_tracking_test.cpp
    src/suites/controllable_fs_test.cpp
    src/suites/notify_helpers_test.cpp
    src/suites/rename_flags_test.cpp
    src/suites/security_dispatch_and_completion_test.cpp
    src/suites/directory_query_test.cpp
    src/suites/fileinfo_test.cpp
    src/suites/removable_media_test.cpp
    src/suites/sample_open_cancel_test.cpp
    src/suites/unload_test.cpp)

# Compile shared dokan/ and sys/core/ C sources in an OBJECT library so they do
# not inherit WIN32_LEAN_AND_MEAN (which hides NTSTATUS) from ntfs_helpers.
add_library(dokan_event_result_obj OBJECT
    "${CMAKE_CURRENT_SOURCE_DIR}/../../dokan/cleanup.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../dokan/create.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../dokan/dokan_event_result.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../dokan/security.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../dokan/setfile.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../dokan/volume.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../dokan/write.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../sys/core/create_rules.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../sys/core/irp_math.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../sys/core/path_rules.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../sys/core/wire_validate.c")
target_compile_definitions(dokan_event_result_obj PRIVATE
    DOKAN_EXPORTING
    UNICODE
    _UNICODE)
target_include_directories(dokan_event_result_obj PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../sys"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../dokan")
if(CMAKE_C_COMPILER_ID STREQUAL "Clang" AND MSVC)
  target_compile_options(dokan_event_result_obj PRIVATE
      /W4 /utf-8 /clang:-Wall /clang:-Wextra /clang:-Wno-unused-function)
  # Pre-existing unused-but-set `status` in DokanFsVolumeInformation
  # (dokan/volume.c); keep out-of-scope error-return behavior untouched here.
  set_source_files_properties(
      "${CMAKE_CURRENT_SOURCE_DIR}/../../dokan/volume.c"
      PROPERTIES COMPILE_OPTIONS "/clang:-Wno-unused-but-set-variable")
elseif(MSVC)
  target_compile_options(dokan_event_result_obj PRIVATE
      /W4 /utf-8 /MP /wd4505)
endif()
if(DRIVER_TEST_WERROR)
  target_compile_options(dokan_event_result_obj PRIVATE /WX)
endif()

# Compile dokan_memfs and dokan_mirror callback layers in separate OBJECT
# libraries (with DOKAN_EXPORTING so sample_open_cancel_test.cpp forwards
# Dokan* calls through GetDokanApi() without importing dokan3.dll, and a
# minimal no-op spdlog stub so the spdlog submodule is not required).
add_library(dokan_memfs_obj OBJECT
    "${CMAKE_CURRENT_SOURCE_DIR}/../../samples/dokan_memfs/filenode.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../samples/dokan_memfs/filenodes.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../samples/dokan_memfs/filenodes_create.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../samples/dokan_memfs/filenodes_move.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../samples/dokan_memfs/memfs.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../samples/dokan_memfs/memfs_helper.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../samples/dokan_memfs/memfs_operations.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../samples/dokan_memfs/memfs_security.cpp")
target_compile_definitions(dokan_memfs_obj PRIVATE
    DOKAN_EXPORTING
    UNICODE
    _UNICODE
    _ENABLE_ATOMIC_ALIGNMENT_FIX
    SPDLOG_WCHAR_TO_UTF8_SUPPORT)
target_include_directories(dokan_memfs_obj PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../.."
    "${CMAKE_CURRENT_SOURCE_DIR}/../../samples/dokan_memfs"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/sample_stubs")
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND MSVC)
  target_compile_options(dokan_memfs_obj PRIVATE /W3 /utf-8)
elseif(MSVC)
  target_compile_options(dokan_memfs_obj PRIVATE
      /W3 /utf-8 /MP /permissive- /Zc:__cplusplus)
endif()
if(DRIVER_TEST_WERROR)
  target_compile_options(dokan_memfs_obj PRIVATE /WX)
endif()

add_library(dokan_mirror_obj OBJECT
    "${CMAKE_CURRENT_SOURCE_DIR}/../../samples/dokan_mirror/mirror_io.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../samples/dokan_mirror/mirror_operations.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../samples/dokan_mirror/mirror_path.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../samples/dokan_mirror/mirror_security.c")
target_compile_definitions(dokan_mirror_obj PRIVATE
    DOKAN_EXPORTING
    UNICODE
    _UNICODE)
target_include_directories(dokan_mirror_obj PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../.."
    "${CMAKE_CURRENT_SOURCE_DIR}/../../samples/dokan_mirror")
if(CMAKE_C_COMPILER_ID STREQUAL "Clang" AND MSVC)
  target_compile_options(dokan_mirror_obj PRIVATE /W4 /utf-8)
elseif(MSVC)
  target_compile_options(dokan_mirror_obj PRIVATE /W4 /utf-8 /MP)
endif()
if(DRIVER_TEST_WERROR)
  target_compile_options(dokan_mirror_obj PRIVATE /WX)
endif()

# Compile-only C11 and C++20 checks for standalone dokan/dokan.h hygiene
# (WIN32_NO_STATUS preservation, _EXPORTING isolation, #pragma pack(push, 8),
# parenthesized error macros, and opaque DOKAN_HANDLE). Kept unlinked so
# dokan_driver_test retains zero static imports from dokan3.dll.
function(add_dokan_header_check target_name)
  add_library(${target_name} OBJECT
      src/header_checks/dokan_header_check_c11.c
      src/header_checks/dokan_header_check_cxx.cpp)
  target_compile_definitions(${target_name} PRIVATE
      UNICODE
      _UNICODE
      ${ARGN})
  target_include_directories(${target_name} PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/../..")
  if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND MSVC)
    target_compile_options(${target_name} PRIVATE
        /W4 /utf-8 /clang:-Wall /clang:-Wextra)
  elseif(MSVC)
    target_compile_options(${target_name} PRIVATE
        /W4 /utf-8 /MP
        $<$<COMPILE_LANGUAGE:CXX>:/permissive-;/Zc:__cplusplus>)
  endif()
  if(DRIVER_TEST_WERROR)
    target_compile_options(${target_name} PRIVATE /WX)
  endif()
endfunction()

add_dokan_header_check(dokan_header_check_default)
add_dokan_header_check(dokan_header_check_predef
    DOKAN_HEADER_CHECK_PREDEF WIN32_NO_STATUS=1 _EXPORTING)
add_dokan_header_check(dokan_header_check_pack1
    DOKAN_HEADER_CHECK_PACK1 _EXPORTING)
add_dokan_header_check(dokan_header_check_post_windows
    DOKAN_HEADER_CHECK_POST_WINDOWS)
add_dokan_header_check(dokan_header_check_post_windows_no_status
    DOKAN_HEADER_CHECK_POST_WINDOWS_NO_STATUS)

add_executable(dokan_driver_test
    src/main.cpp
    "${CMAKE_CURRENT_SOURCE_DIR}/../../dokan/dokan_filename.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../dokan/dokan_open_table.c"
    $<TARGET_OBJECTS:dokan_event_result_obj>
    $<TARGET_OBJECTS:dokan_memfs_obj>
    $<TARGET_OBJECTS:dokan_mirror_obj>
    ${DRIVER_TEST_HARNESS_SOURCES}
    ${DRIVER_TEST_SUITE_SOURCES})

add_dependencies(dokan_driver_test
    dokan_header_check_default
    dokan_header_check_predef
    dokan_header_check_pack1
    dokan_header_check_post_windows
    dokan_header_check_post_windows_no_status)

set_source_files_properties(
    "${CMAKE_CURRENT_SOURCE_DIR}/../../dokan/dokan_filename.c"
    PROPERTIES
      INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/../../sys")

set_source_files_properties(
    src/suites/dokan_event_result_test.cpp
    PROPERTIES
      INCLUDE_DIRECTORIES
        "${CMAKE_CURRENT_SOURCE_DIR}/../../sys;${CMAKE_CURRENT_SOURCE_DIR}/../../dokan")

if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND MSVC)
  set_source_files_properties(
      src/suites/dokan_event_result_test.cpp
      PROPERTIES COMPILE_OPTIONS "/clang:-Wno-unused-function")
elseif(MSVC)
  set_source_files_properties(
      src/suites/dokan_event_result_test.cpp
      PROPERTIES COMPILE_OPTIONS "/wd4505")
endif()

target_include_directories(dokan_driver_test PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/../..")

target_link_libraries(dokan_driver_test PRIVATE
    fstest_cli_lib
    ntfs_helpers
    GTest::gtest
    advapi32
    ntdll)

# Compiled with /utf-8 to match the linked ntfs_helpers and fstest_cli_lib
# targets and protect third-party (<nlohmann/json.hpp>) and shared
# tests/fstest/ headers across Windows DBCS code pages. driver_test's own
# .h/.cpp sources stay pure ASCII (enforced by validate-ci per CONTRIBUTING.md).
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND MSVC)
  target_compile_options(dokan_driver_test PRIVATE
      /W4 /utf-8 /clang:-Wall /clang:-Wextra)
  if(DRIVER_TEST_WERROR)
    target_compile_options(dokan_driver_test PRIVATE /WX)
  endif()
elseif(MSVC)
  target_compile_options(dokan_driver_test PRIVATE
      /W4 /utf-8 /MP
      $<$<COMPILE_LANGUAGE:CXX>:/permissive-;/Zc:__cplusplus>)
  if(DRIVER_TEST_WERROR)
    target_compile_options(dokan_driver_test PRIVATE /WX)
  endif()
  target_link_options(dokan_driver_test PRIVATE
      $<$<CONFIG:Release>:/OPT:REF;/OPT:ICF>)
endif()
