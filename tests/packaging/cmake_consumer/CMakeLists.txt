cmake_minimum_required(VERSION 3.15)
project(dokan_cmake_consumer LANGUAGES C)

option(DOKAN_TEST_FUSE "Require optional Dokan::fuse component" OFF)

if(DOKAN_TEST_FUSE)
  find_package(Dokan 3.0 CONFIG REQUIRED COMPONENTS dokan fuse)
else()
  find_package(Dokan 3.0 CONFIG REQUIRED)
endif()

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
