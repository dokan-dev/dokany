# CMake package configuration for Dokan 3.x (installed under <prefix>/lib/cmake/Dokan).
#
# Imported targets:
#   Dokan::dokan - Native Win32/NT Dokan user-mode library (dokan3.lib / dokan3.dll)
#   Dokan::fuse  - Optional FUSE wrapper library (dokanfuse3.lib / dokanfuse3.dll)
#                  exposed when installed (also selectable via COMPONENTS fuse)
#
# Result variables:
#   Dokan_FOUND
#   Dokan_VERSION
#   Dokan_MAJOR_VERSION
#   Dokan_TARGET_ARCH        (x64, x86, or ARM64)
#   Dokan_INCLUDE_DIRS
#   Dokan_LIBRARIES
#   Dokan_DLL_DIR
#   Dokan_DOKANCTL_EXECUTABLE

cmake_policy(PUSH)
cmake_policy(VERSION 3.15)

function(_dokan_normalize_arch _raw _out_var)
  string(TOLOWER "${_raw}" _lower)
  if(_lower MATCHES "^(x64|amd64|x86_64|em64t)$")
    set(${_out_var} "x64" PARENT_SCOPE)
  elseif(_lower MATCHES "^(win32|x86|i386|i686)$")
    set(${_out_var} "x86" PARENT_SCOPE)
  elseif(_lower MATCHES "^(arm64|aarch64)$")
    set(${_out_var} "ARM64" PARENT_SCOPE)
  else()
    set(${_out_var} "" PARENT_SCOPE)
  endif()
endfunction()

get_filename_component(_dokan_prefix "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(_dokan_meta_file "${CMAKE_CURRENT_LIST_DIR}/DokanTargetsMeta.cmake")
set(_dokan_error "")
set(_dokan_target_arch "")
set(_dokan_bin_dir "")
set(_dokan_lib_dir "")
set(_dokan_include_root "${_dokan_prefix}/include")
set(_dokan_header "")
set(_dokan_implib "")
set(_dokan_dll "")
set(_dokan_fuse_header "")
set(_dokan_fuse_implib "")
set(_dokan_fuse_dll "")
set(_dokan_fuse_available FALSE)
set(_dokan_ctl "")

if(NOT EXISTS "${_dokan_meta_file}")
  set(_dokan_error "Missing Dokan metadata file: ${_dokan_meta_file}")
else()
  include("${_dokan_meta_file}")
endif()

if(NOT _dokan_error)
  set(_dokan_explicit_arch_var "")
  set(_dokan_explicit_arch_val "")
  if(CMAKE_VS_PLATFORM_NAME)
    set(_dokan_explicit_arch_var "CMAKE_VS_PLATFORM_NAME")
    set(_dokan_explicit_arch_val "${CMAKE_VS_PLATFORM_NAME}")
  elseif(CMAKE_C_COMPILER_ARCHITECTURE_ID)
    set(_dokan_explicit_arch_var "CMAKE_C_COMPILER_ARCHITECTURE_ID")
    set(_dokan_explicit_arch_val "${CMAKE_C_COMPILER_ARCHITECTURE_ID}")
  elseif(CMAKE_CXX_COMPILER_ARCHITECTURE_ID)
    set(_dokan_explicit_arch_var "CMAKE_CXX_COMPILER_ARCHITECTURE_ID")
    set(_dokan_explicit_arch_val "${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}")
  elseif(CMAKE_GENERATOR_PLATFORM)
    set(_dokan_explicit_arch_var "CMAKE_GENERATOR_PLATFORM")
    set(_dokan_explicit_arch_val "${CMAKE_GENERATOR_PLATFORM}")
  endif()

  if(_dokan_explicit_arch_var)
    _dokan_normalize_arch("${_dokan_explicit_arch_val}" _dokan_target_arch)
    if(NOT _dokan_target_arch)
      string(CONCAT _dokan_error
        "Unsupported Windows target architecture '${_dokan_explicit_arch_val}' "
        "from ${_dokan_explicit_arch_var} for Dokan ${_DOKAN_MAJOR_VERSION}.x "
        "(supported architectures: x64, x86, ARM64).")
    endif()
  elseif(CMAKE_SIZEOF_VOID_P EQUAL 4)
    string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _dokan_proc_lower)
    if(_dokan_proc_lower MATCHES "^arm")
      set(_dokan_target_arch "ARM32_UNSUPPORTED")
    else()
      set(_dokan_target_arch "x86")
    endif()
    unset(_dokan_proc_lower)
  elseif(CMAKE_SIZEOF_VOID_P EQUAL 8)
    _dokan_normalize_arch("${CMAKE_SYSTEM_PROCESSOR}" _dokan_target_arch)
    if(NOT _dokan_target_arch AND NOT CMAKE_SYSTEM_PROCESSOR)
      set(_dokan_target_arch "x64")
    endif()
  elseif(CMAKE_SYSTEM_PROCESSOR)
    _dokan_normalize_arch("${CMAKE_SYSTEM_PROCESSOR}" _dokan_target_arch)
  endif()

  unset(_dokan_explicit_arch_var)
  unset(_dokan_explicit_arch_val)

  if(NOT _dokan_error AND (NOT _dokan_target_arch OR _dokan_target_arch STREQUAL "ARM32_UNSUPPORTED"))
    string(CONCAT _dokan_error
      "Unable to determine a supported Windows target architecture for Dokan ${_DOKAN_MAJOR_VERSION}.x "
      "(CMAKE_VS_PLATFORM_NAME='${CMAKE_VS_PLATFORM_NAME}', "
      "CMAKE_C_COMPILER_ARCHITECTURE_ID='${CMAKE_C_COMPILER_ARCHITECTURE_ID}', "
      "CMAKE_CXX_COMPILER_ARCHITECTURE_ID='${CMAKE_CXX_COMPILER_ARCHITECTURE_ID}', "
      "CMAKE_GENERATOR_PLATFORM='${CMAKE_GENERATOR_PLATFORM}', "
      "CMAKE_SYSTEM_PROCESSOR='${CMAKE_SYSTEM_PROCESSOR}', "
      "CMAKE_SIZEOF_VOID_P='${CMAKE_SIZEOF_VOID_P}').")
  endif()
endif()

if(NOT _dokan_error)
  list(FIND _DOKAN_INSTALLED_ARCHS "${_dokan_target_arch}" _dokan_arch_idx)
  if(_dokan_arch_idx EQUAL -1)
    string(CONCAT _dokan_error
      "Dokan ${_DOKAN_MAJOR_VERSION}.x at '${_dokan_prefix}' provides architectures "
      "'${_DOKAN_INSTALLED_ARCHS}', which does not include target architecture '${_dokan_target_arch}'.")
  endif()
  unset(_dokan_arch_idx)
endif()

if(NOT _dokan_error)
  if(_dokan_target_arch STREQUAL "x86")
    set(_dokan_bin_dir "${_dokan_prefix}/x86")
    set(_dokan_lib_dir "${_dokan_prefix}/x86/lib")
  else()
    set(_dokan_bin_dir "${_dokan_prefix}")
    set(_dokan_lib_dir "${_dokan_prefix}/lib")
  endif()

  set(_dokan_header "${_dokan_include_root}/dokan/dokan.h")
  set(_dokan_implib "${_dokan_lib_dir}/dokan${_DOKAN_MAJOR_VERSION}.lib")
  set(_dokan_dll "${_dokan_bin_dir}/dokan${_DOKAN_MAJOR_VERSION}.dll")

  set(_dokan_missing "")
  foreach(_dokan_req_file IN ITEMS "${_dokan_header}" "${_dokan_implib}" "${_dokan_dll}")
    if(NOT EXISTS "${_dokan_req_file}")
      list(APPEND _dokan_missing "${_dokan_req_file}")
    endif()
  endforeach()
  unset(_dokan_req_file)

  if(_dokan_missing)
    string(CONCAT _dokan_error
      "Incomplete Dokan ${_DOKAN_MAJOR_VERSION}.x SDK at '${_dokan_prefix}' "
      "(ensure development files are installed with INSTALLDEVFILES=1). Missing: ${_dokan_missing}")
  endif()
  unset(_dokan_missing)
endif()

if(NOT _dokan_error)
  set(_dokan_fuse_header "${_dokan_include_root}/fuse/fuse.h")
  set(_dokan_fuse_implib "${_dokan_lib_dir}/dokanfuse${_DOKAN_MAJOR_VERSION}.lib")
  set(_dokan_fuse_dll "${_dokan_bin_dir}/dokanfuse${_DOKAN_MAJOR_VERSION}.dll")
  if(EXISTS "${_dokan_fuse_header}" AND EXISTS "${_dokan_fuse_implib}" AND EXISTS "${_dokan_fuse_dll}")
    set(_dokan_fuse_available TRUE)
  endif()

  # Validate requested components before creating targets or exporting variables
  # so a failed find_package(... QUIET COMPONENTS ...) never leaks state.
  foreach(_dokan_comp IN LISTS Dokan_FIND_COMPONENTS)
    if(_dokan_comp STREQUAL "dokan")
      # Core component is guaranteed present when the SDK file checks above pass.
    elseif(_dokan_comp STREQUAL "fuse")
      if(NOT _dokan_fuse_available AND Dokan_FIND_REQUIRED_fuse)
        set(_dokan_error "Required Dokan component 'fuse' is not installed under '${_dokan_prefix}'.")
        break()
      endif()
    else()
      if(Dokan_FIND_REQUIRED_${_dokan_comp})
        set(_dokan_error "Unsupported Dokan component '${_dokan_comp}' (valid components: dokan, fuse).")
        break()
      endif()
    endif()
  endforeach()
  unset(_dokan_comp)
endif()

if(_dokan_error)
  set(Dokan_FOUND FALSE)
  set(Dokan_NOT_FOUND_MESSAGE "${_dokan_error}")
else()
  if(NOT TARGET Dokan::dokan)
    add_library(Dokan::dokan SHARED IMPORTED)
    set_target_properties(Dokan::dokan PROPERTIES
      IMPORTED_IMPLIB "${_dokan_implib}"
      IMPORTED_LOCATION "${_dokan_dll}"
      INTERFACE_INCLUDE_DIRECTORIES "${_dokan_include_root};${_dokan_include_root}/dokan"
    )
  endif()
  set(Dokan_dokan_FOUND TRUE)

  if(_dokan_fuse_available)
    if(NOT TARGET Dokan::fuse)
      add_library(Dokan::fuse SHARED IMPORTED)
      set_target_properties(Dokan::fuse PROPERTIES
        IMPORTED_IMPLIB "${_dokan_fuse_implib}"
        IMPORTED_LOCATION "${_dokan_fuse_dll}"
        INTERFACE_INCLUDE_DIRECTORIES "${_dokan_include_root};${_dokan_include_root}/fuse"
        INTERFACE_COMPILE_DEFINITIONS "_FILE_OFFSET_BITS=64"
        INTERFACE_LINK_LIBRARIES "Dokan::dokan"
      )
    endif()
    set(Dokan_fuse_FOUND TRUE)
  else()
    set(Dokan_fuse_FOUND FALSE)
  endif()

  foreach(_dokan_comp IN LISTS Dokan_FIND_COMPONENTS)
    if(NOT _dokan_comp STREQUAL "dokan" AND NOT _dokan_comp STREQUAL "fuse")
      set(Dokan_${_dokan_comp}_FOUND FALSE)
    endif()
  endforeach()
  unset(_dokan_comp)

  set(Dokan_VERSION "${_DOKAN_PACKAGE_VERSION}")
  set(Dokan_MAJOR_VERSION "${_DOKAN_MAJOR_VERSION}")
  set(Dokan_TARGET_ARCH "${_dokan_target_arch}")
  set(Dokan_INCLUDE_DIRS "${_dokan_include_root}" "${_dokan_include_root}/dokan")
  set(Dokan_LIBRARIES Dokan::dokan)
  set(Dokan_DLL_DIR "${_dokan_bin_dir}")

  set(_dokan_ctl "${_dokan_bin_dir}/dokanctl.exe")
  if(EXISTS "${_dokan_ctl}")
    set(Dokan_DOKANCTL_EXECUTABLE "${_dokan_ctl}")
  endif()

  set(Dokan_FOUND TRUE)
endif()

unset(_dokan_prefix)
unset(_dokan_meta_file)
unset(_dokan_error)
unset(_dokan_target_arch)
unset(_dokan_bin_dir)
unset(_dokan_lib_dir)
unset(_dokan_include_root)
unset(_dokan_header)
unset(_dokan_implib)
unset(_dokan_dll)
unset(_dokan_fuse_header)
unset(_dokan_fuse_implib)
unset(_dokan_fuse_dll)
unset(_dokan_fuse_available)
unset(_dokan_ctl)
unset(_DOKAN_PACKAGE_VERSION)
unset(_DOKAN_MAJOR_VERSION)
unset(_DOKAN_INSTALLED_ARCHS)

cmake_policy(POP)
