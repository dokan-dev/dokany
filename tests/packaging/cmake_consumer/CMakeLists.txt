cmake_minimum_required(VERSION 3.15)
project(dokan_cmake_consumer LANGUAGES C)

option(DOKAN_TEST_FUSE "Require optional Dokan::fuse component" OFF)

if(DOKAN_TEST_FUSE)
  find_package(Dokan 3.0 CONFIG REQUIRED COMPONENTS dokan fuse)
else()
  find_package(Dokan 3.0 CONFIG REQUIRED)
endif()

if(NOT Dokan_FOUND)
  message(FATAL_ERROR "Dokan_FOUND is not true after find_package(Dokan)")
endif()
if(NOT Dokan_dokan_FOUND)
  message(FATAL_ERROR "Dokan_dokan_FOUND is not true")
endif()
if(NOT Dokan_VERSION MATCHES "^3\\.[0-9]+\\.[0-9]+")
  message(FATAL_ERROR "Unexpected Dokan_VERSION='${Dokan_VERSION}'")
endif()
if(NOT Dokan_MAJOR_VERSION STREQUAL "3")
  message(FATAL_ERROR "Expected Dokan_MAJOR_VERSION='3', got '${Dokan_MAJOR_VERSION}'")
endif()
if(NOT Dokan_TARGET_ARCH MATCHES "^(x64|x86|ARM64)$")
  message(FATAL_ERROR "Unexpected Dokan_TARGET_ARCH='${Dokan_TARGET_ARCH}'")
endif()
if(NOT Dokan_INCLUDE_DIRS)
  message(FATAL_ERROR "Dokan_INCLUDE_DIRS is empty")
endif()
foreach(_inc IN LISTS Dokan_INCLUDE_DIRS)
  if(NOT EXISTS "${_inc}")
    message(FATAL_ERROR "Dokan_INCLUDE_DIRS entry does not exist: '${_inc}'")
  endif()
endforeach()
if(NOT Dokan_LIBRARIES STREQUAL "Dokan::dokan")
  message(FATAL_ERROR "Expected Dokan_LIBRARIES='Dokan::dokan', got '${Dokan_LIBRARIES}'")
endif()
if(NOT Dokan_DLL_DIR OR NOT EXISTS "${Dokan_DLL_DIR}/dokan3.dll")
  message(FATAL_ERROR "Dokan_DLL_DIR invalid or missing dokan3.dll: '${Dokan_DLL_DIR}'")
endif()
if(NOT Dokan_DOKANCTL_EXECUTABLE OR NOT EXISTS "${Dokan_DOKANCTL_EXECUTABLE}")
  message(FATAL_ERROR "Dokan_DOKANCTL_EXECUTABLE invalid: '${Dokan_DOKANCTL_EXECUTABLE}'")
endif()
if(DOKAN_TEST_FUSE AND NOT Dokan_fuse_FOUND)
  message(FATAL_ERROR "Dokan_fuse_FOUND is not true when DOKAN_TEST_FUSE=ON")
endif()
message(STATUS "DOKAN_RESOLVED_DIR=${Dokan_DIR}")

add_executable(dokan_cmake_consumer main.c)
target_link_libraries(dokan_cmake_consumer PRIVATE Dokan::dokan)

# Test-only DLL copy so this smoke test verifies $<TARGET_FILE:Dokan::dokan>
# resolution and runs against an unregistered or admin-extracted SDK prefix.
# Production applications should prefer the MSI-installed System32/SysWOW64
# DLLs (see documentations/packaging.md).
add_custom_command(TARGET dokan_cmake_consumer POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    $<TARGET_FILE:Dokan::dokan>
    $<TARGET_FILE_DIR:dokan_cmake_consumer>
)

if(DOKAN_TEST_FUSE)
  target_link_libraries(dokan_cmake_consumer PRIVATE Dokan::fuse)
  target_compile_definitions(dokan_cmake_consumer PRIVATE DOKAN_TEST_FUSE)
  add_custom_command(TARGET dokan_cmake_consumer POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_FILE:Dokan::fuse>
      $<TARGET_FILE_DIR:dokan_cmake_consumer>
  )
endif()
