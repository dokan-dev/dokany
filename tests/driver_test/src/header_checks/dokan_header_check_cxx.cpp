/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2026 Dokan Project Contributors

  http://dokan-dev.github.io

This program is free software; you can redistribute it and/or modify it under
the terms of the GNU Lesser General Public License as published by the Free
Software Foundation; either version 3 of the License, or (at your option) any
later version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
FOR A PARTICULAR PURPOSE. See the GNU Lesser General Public License for more
details.

You should have received a copy of the GNU Lesser General Public License along
with this program. If not, see <http://www.gnu.org/licenses/>.
*/

// Compile-only C++20 hygiene check for standalone dokan/dokan.h inclusion.

// Variadic form with leading "" avoids MSVC C4003/C2059 on empty macro
// expansions (such as `#define WIN32_NO_STATUS`) under the traditional C++
// preprocessor (default for /std:c++20 without /Zc:preprocessor).
#define DOKAN_HC_STR_IMPL(...) "" #__VA_ARGS__
#define DOKAN_HC_STR(...) DOKAN_HC_STR_IMPL(__VA_ARGS__)

#if defined(DOKAN_HEADER_CHECK_PACK1)
// Windows SDK headers assert natural alignment (e.g. LARGE_INTEGER), so
// include them at 8-byte packing before testing dokan/dokan.h under pack(1).
#define WIN32_NO_STATUS
#pragma pack(push, 8)
#include <windows.h>
#include <winternl.h>
#pragma pack(pop)
#pragma pack(push, 1)
#include "dokan/dokan.h"
struct DokanHeaderCheckPackSentinel {
  UCHAR Byte;
  ULONG64 Qword;
};
#pragma pack(pop)
#ifndef WIN32_NO_STATUS
#error "dokan/dokan.h must preserve caller-defined empty WIN32_NO_STATUS"
#endif
static_assert(sizeof(DOKAN_HC_STR(WIN32_NO_STATUS)) == 1,
              "dokan/dokan.h must preserve empty WIN32_NO_STATUS expansion");
#ifndef STATUS_SUCCESS
#error "dokan/dokan.h must still expose STATUS_SUCCESS under WIN32_NO_STATUS"
#endif
static_assert(sizeof(DokanHeaderCheckPackSentinel) == 9,
              "dokan/dokan.h must restore ambient #pragma pack(1)");

#elif defined(DOKAN_HEADER_CHECK_POST_WINDOWS)
#include <windows.h>
#include "dokan/dokan.h"
#ifdef WIN32_NO_STATUS
#error "dokan/dokan.h must not leak WIN32_NO_STATUS after <windows.h>"
#endif
#ifndef STATUS_SUCCESS
#error "dokan/dokan.h must expose STATUS_SUCCESS after <windows.h>"
#endif

#elif defined(DOKAN_HEADER_CHECK_POST_WINDOWS_NO_STATUS)
#include <windows.h>
#define WIN32_NO_STATUS
#include "dokan/dokan.h"
#ifndef WIN32_NO_STATUS
#error "dokan/dokan.h must preserve WIN32_NO_STATUS after <windows.h>"
#endif
static_assert(sizeof(DOKAN_HC_STR(WIN32_NO_STATUS)) == 1,
              "dokan/dokan.h must preserve empty WIN32_NO_STATUS expansion");
#ifndef STATUS_SUCCESS
#error "dokan/dokan.h must expose STATUS_SUCCESS after <windows.h>"
#endif

#elif defined(DOKAN_HEADER_CHECK_PREDEF)
#include "dokan/dokan.h"
#ifndef WIN32_NO_STATUS
#error "dokan/dokan.h must preserve caller-defined WIN32_NO_STATUS"
#endif
#if WIN32_NO_STATUS != 1
#error "dokan/dokan.h must preserve caller-defined WIN32_NO_STATUS value"
#endif
#ifndef STATUS_SUCCESS
#error "dokan/dokan.h must still expose STATUS_SUCCESS under WIN32_NO_STATUS"
#endif
#undef WIN32_NO_STATUS
#include <ntstatus.h>
#ifndef STATUS_UNSUCCESSFUL
#error "Subsequent <ntstatus.h> include must keep STATUS_* defined"
#endif

#else
#include "dokan/dokan.h"
#ifdef WIN32_NO_STATUS
#error "dokan/dokan.h must not leak WIN32_NO_STATUS"
#endif
#ifndef STATUS_SUCCESS
#error "dokan/dokan.h must expose STATUS_SUCCESS"
#endif
// Ensure <winternl.h> after dokan/dokan.h emits no macro redefinition warnings.
#include <winternl.h>
#endif

#ifdef DOKAN_RESTORE_WIN32_NO_STATUS_
#error "dokan/dokan.h must not leak DOKAN_RESTORE_WIN32_NO_STATUS_"
#endif

#if defined(DOKAN_EXCEPTION_NOT_INITIALIZED) ||       \
    defined(DOKAN_EXCEPTION_INITIALIZATION_FAILED) || \
    defined(DOKAN_EXCEPTION_SHUTDOWN_FAILED)
#error "dokan/dokan.h must not expose removed DOKAN_EXCEPTION_* macros"
#endif

#include <cstddef>
#include <string_view>
#include <type_traits>

static_assert(WAIT_OBJECT_0 == 0);

// _EXPORTING must not strip __declspec(dllimport); only DOKAN_EXPORTING does.
static_assert(std::string_view(DOKAN_HC_STR(DOKANAPI)) ==
              "__declspec(dllimport) __stdcall");

// Opaque DOKAN_HANDLE must be distinct from HANDLE, PVOID, and HMODULE, and
// reject implicit conversion from HANDLE/PVOID/HMODULE while staying
// pointer-sized.
static_assert(!std::is_same_v<DOKAN_HANDLE, HANDLE>);
static_assert(!std::is_same_v<DOKAN_HANDLE, PVOID>);
static_assert(!std::is_same_v<DOKAN_HANDLE, HMODULE>);
static_assert(!std::is_convertible_v<HANDLE, DOKAN_HANDLE>);
static_assert(!std::is_convertible_v<PVOID, DOKAN_HANDLE>);
static_assert(!std::is_convertible_v<HMODULE, DOKAN_HANDLE>);
static_assert(!std::is_convertible_v<DOKAN_HANDLE, HMODULE>);
static_assert(std::is_same_v<PDOKAN_HANDLE, DOKAN_HANDLE *>);
static_assert(sizeof(DOKAN_HANDLE) == sizeof(void *));
static_assert(alignof(DOKAN_HANDLE) == alignof(void *));

// Negative error macros must be parenthesized (DOKAN_HC_STR checks exact
// spelling; `-DOKAN_*` checks values only since `- -1` stays two tokens).
static_assert(DOKAN_SUCCESS == 0);
static_assert(-DOKAN_ERROR == 1);
static_assert(-DOKAN_DRIVE_LETTER_ERROR == 2);
static_assert(-DOKAN_DRIVER_INSTALL_ERROR == 3);
static_assert(-DOKAN_START_ERROR == 4);
static_assert(-DOKAN_MOUNT_ERROR == 5);
static_assert(-DOKAN_MOUNT_POINT_ERROR == 6);
static_assert(-DOKAN_VERSION_ERROR == 7);
static_assert(-DOKAN_NOT_INITIALIZED_ERROR == 8);
static_assert(-DOKAN_INVALID_PARAMETER_ERROR == 9);
static_assert(-DOKAN_RESOURCE_ERROR == 10);
static_assert(std::string_view(DOKAN_HC_STR(DOKAN_ERROR)) == "(-1)");
static_assert(std::string_view(DOKAN_HC_STR(DOKAN_DRIVE_LETTER_ERROR)) ==
              "(-2)");
static_assert(std::string_view(DOKAN_HC_STR(DOKAN_DRIVER_INSTALL_ERROR)) ==
              "(-3)");
static_assert(std::string_view(DOKAN_HC_STR(DOKAN_START_ERROR)) == "(-4)");
static_assert(std::string_view(DOKAN_HC_STR(DOKAN_MOUNT_ERROR)) == "(-5)");
static_assert(std::string_view(DOKAN_HC_STR(DOKAN_MOUNT_POINT_ERROR)) ==
              "(-6)");
static_assert(std::string_view(DOKAN_HC_STR(DOKAN_VERSION_ERROR)) == "(-7)");
static_assert(std::string_view(DOKAN_HC_STR(DOKAN_NOT_INITIALIZED_ERROR)) ==
              "(-8)");
static_assert(std::string_view(DOKAN_HC_STR(DOKAN_INVALID_PARAMETER_ERROR)) ==
              "(-9)");
static_assert(std::string_view(DOKAN_HC_STR(DOKAN_RESOURCE_ERROR)) == "(-10)");

// Log level and initialization option constants and layout (16 B on Win32,
// 24 B on x64/ARM64, zero implicit padding even under ambient pack(1)).
static_assert(DOKAN_LOG_LEVEL_DEFAULT == 0u);
static_assert(DOKAN_LOG_LEVEL_ERROR == 1u);
static_assert(DOKAN_LOG_LEVEL_WARNING == 2u);
static_assert(DOKAN_LOG_LEVEL_INFO == 3u);
static_assert(DOKAN_LOG_LEVEL_DEBUG == 4u);
static_assert(DOKAN_INIT_FLAG_DEBUG == (1u << 0));
static_assert(DOKAN_INIT_FLAG_STDERR == (1u << 1));
static_assert(sizeof(DOKAN_INIT_OPTIONS) == (sizeof(void *) == 8 ? 24u : 16u));
static_assert(alignof(DOKAN_INIT_OPTIONS) == sizeof(void *));
static_assert(DOKAN_INIT_OPTIONS_V3_0_SIZE == sizeof(DOKAN_INIT_OPTIONS));
static_assert(offsetof(DOKAN_INIT_OPTIONS, StructSize) == 0u);
static_assert(offsetof(DOKAN_INIT_OPTIONS, Flags) == 4u);
static_assert(offsetof(DOKAN_INIT_OPTIONS, LogCallback) == 8u);
static_assert(offsetof(DOKAN_INIT_OPTIONS, LogContext) == 8u + sizeof(void *));
static_assert(offsetof(DOKAN_INIT_OPTIONS, LogContext) + sizeof(PVOID) ==
              sizeof(DOKAN_INIT_OPTIONS));
static_assert(std::is_same_v<PDOKAN_INIT_OPTIONS, DOKAN_INIT_OPTIONS *>);
static_assert(std::is_same_v<DOKAN_LOG_CALLBACK,
                             VOID(DOKAN_CALLBACK *)(ULONG, LPCWSTR, PVOID)>);
static_assert(std::is_same_v<decltype(&DokanInit),
                             int(__stdcall *)(const DOKAN_INIT_OPTIONS *)>);
static_assert(std::is_same_v<decltype(&DokanShutdown), int(__stdcall *)()>);

// Packed DOKAN_VERSION encoding.
static_assert(DOKAN_MAKE_VERSION(3, 0, 0) == 0x00030000u);
static_assert(DOKAN_MAKE_VERSION(3, 12, 5) == 0x00030C05u);
static_assert(DOKAN_MAKE_VERSION(65535, 255, 255) == 0xFFFFFFFFu);
static_assert(DOKAN_VERSION_MAJOR(0x00030C05u) == 3u);
static_assert(DOKAN_VERSION_MINOR(0x00030C05u) == 12u);
static_assert(DOKAN_VERSION_PATCH(0x00030C05u) == 5u);
static_assert(DOKAN_VERSION_MAJOR(0xFFFFFEFDu) == 65535u);
static_assert(DOKAN_VERSION_MINOR(0xFFFFFEFDu) == 254u);
static_assert(DOKAN_VERSION_PATCH(0xFFFFFEFDu) == 253u);
static_assert(DOKAN_MAKE_VERSION(3, 0x102, 0x105) == 0x00030205u);
static_assert(DOKAN_VERSION_MAJOR(DOKAN_VERSION) == 3u);
static_assert(DOKAN_VERSION >= DOKAN_MINIMUM_COMPATIBLE_VERSION);
static_assert(DOKAN_MINIMUM_COMPATIBLE_VERSION == 0x00030000u);
#if DOKAN_VERSION < DOKAN_MAKE_VERSION(3, 0, 0) ||              \
    DOKAN_VERSION_MAJOR(DOKAN_VERSION) != 3u ||                 \
    DOKAN_VERSION_MINOR(DOKAN_MAKE_VERSION(3, 12, 5)) != 12u || \
    DOKAN_VERSION_PATCH(DOKAN_MAKE_VERSION(3, 12, 5)) != 5u ||  \
    DOKAN_MAKE_VERSION(65535, 255, 255) != 0xFFFFFFFFu
#error "DOKAN_VERSION macros must evaluate cleanly in #if expressions"
#endif

// Option and feature bitmasks (bits 0..13 standard, bits 56..63 private).
static_assert(DOKAN_OPTION_POSIX_UNLINK_RENAME == (1ULL << 13));
static_assert(DOKAN_OPTION_PRIVATE_MASK == 0xFF00000000000000ULL);
static_assert(DOKAN_OPTION_VALID_STANDARD_MASK == 0x3FFFULL);
static_assert(
    (DOKAN_OPTION_DEBUG + DOKAN_OPTION_STDERR + DOKAN_OPTION_ALT_STREAM +
     DOKAN_OPTION_WRITE_PROTECT + DOKAN_OPTION_NETWORK +
     DOKAN_OPTION_REMOVABLE + DOKAN_OPTION_MOUNT_MANAGER +
     DOKAN_OPTION_CURRENT_SESSION + DOKAN_OPTION_FILELOCK_USER_MODE +
     DOKAN_OPTION_CASE_SENSITIVE + DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE +
     DOKAN_OPTION_DISPATCH_DRIVER_LOGS + DOKAN_OPTION_ALLOW_IPC_BATCHING +
     DOKAN_OPTION_POSIX_UNLINK_RENAME) == DOKAN_OPTION_VALID_STANDARD_MASK);
static_assert((DOKAN_OPTION_VALID_STANDARD_MASK & DOKAN_OPTION_PRIVATE_MASK) ==
              0ULL);
static_assert(DOKAN_FEATURE_NETWORK_FS == (1ULL << 0));
static_assert(DOKAN_FEATURE_OPTIONAL_FSCTLS == (1ULL << 1));
static_assert(DOKAN_FEATURE_PRIVATE_MASK == 0xFF00000000000000ULL);
static_assert(((DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS) &
               DOKAN_FEATURE_PRIVATE_MASK) == 0ULL);

// DOKAN_OPTIONS layout (88 B on Win32, 112 B on x64/ARM64, 0 implicit padding).
static_assert(sizeof(DOKAN_OPTIONS) == (sizeof(void *) == 8 ? 112u : 88u));
static_assert(DOKAN_OPTIONS_V3_0_SIZE == sizeof(DOKAN_OPTIONS));
static_assert(offsetof(DOKAN_OPTIONS, StructSize) == 0u);
static_assert(offsetof(DOKAN_OPTIONS, Version) == 4u);
static_assert(std::is_same_v<decltype(DOKAN_OPTIONS::Version), ULONG>);
static_assert(offsetof(DOKAN_OPTIONS, Options) == 8u);
static_assert(offsetof(DOKAN_OPTIONS, GlobalContext) == 16u);
static_assert(offsetof(DOKAN_OPTIONS, RequestedFeatures) == 24u);
static_assert(offsetof(DOKAN_OPTIONS, RequiredFeatures) == 32u);
static_assert(offsetof(DOKAN_OPTIONS, Timeout) == 40u);
static_assert(offsetof(DOKAN_OPTIONS, AllocationUnitSize) == 44u);
static_assert(offsetof(DOKAN_OPTIONS, SectorSize) == 48u);
static_assert(offsetof(DOKAN_OPTIONS, VolumeSecurityDescriptorLength) == 52u);
static_assert(offsetof(DOKAN_OPTIONS, LogLevel) == 56u);
static_assert(offsetof(DOKAN_OPTIONS, SingleThread) == 60u);
static_assert(offsetof(DOKAN_OPTIONS, Reserved0) == 61u);
static_assert(sizeof(DOKAN_OPTIONS::Reserved0) == 3u);
static_assert(offsetof(DOKAN_OPTIONS, MountPoint) == 64u);
static_assert(offsetof(DOKAN_OPTIONS, UNCName) == 64u + sizeof(void *));
static_assert(offsetof(DOKAN_OPTIONS, VolumeSecurityDescriptor) ==
              64u + 2u * sizeof(void *));
static_assert(offsetof(DOKAN_OPTIONS, LogCallback) ==
              64u + 3u * sizeof(void *));
static_assert(offsetof(DOKAN_OPTIONS, LogContext) == 64u + 4u * sizeof(void *));
static_assert(offsetof(DOKAN_OPTIONS, ReservedPtr) ==
              64u + 5u * sizeof(void *));
static_assert(offsetof(DOKAN_OPTIONS, ReservedPtr) + sizeof(PVOID) ==
              sizeof(DOKAN_OPTIONS));
static_assert(std::is_same_v<decltype(DOKAN_OPTIONS::VolumeSecurityDescriptor),
                             const VOID *>);

// DOKAN_FILE_INFO flags and layout (56 B on Win32, 64 B on x64/ARM64, 0
// implicit padding even under ambient pack(1)).
static_assert(DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED == (1u << 0));
static_assert(DOKAN_FILE_INFO_FLAG_CHILD_PROBE == (1u << 1));
static_assert(DOKAN_FILE_INFO_FLAG_NESTED == (1u << 2));
static_assert(DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE == (1u << 3));
static_assert((DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED +
               DOKAN_FILE_INFO_FLAG_CHILD_PROBE + DOKAN_FILE_INFO_FLAG_NESTED +
               DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE) ==
              (DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED |
               DOKAN_FILE_INFO_FLAG_CHILD_PROBE | DOKAN_FILE_INFO_FLAG_NESTED |
               DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE));
#if DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED != 1u || \
    DOKAN_FILE_INFO_FLAG_CHILD_PROBE != 2u ||    \
    DOKAN_FILE_INFO_FLAG_NESTED != 4u ||         \
    DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE != 8u
#error "DOKAN_FILE_INFO_FLAG_* macros must evaluate cleanly in #if expressions"
#endif
#if defined(DOKAN_FILE_INFO_FLAG_UNLINKED) ||           \
    defined(DOKAN_FILE_INFO_FLAG_HAS_ACTIVE_SECTION) || \
    defined(DOKAN_FILE_INFO_FLAG_STREAM_RENAME) ||      \
    defined(DOKAN_FILE_INFO_FLAG_FLUSH_AND_PURGE)
#error "Reserved 3.x DOKAN_FILE_INFO_FLAG_* bits must remain comment-only"
#endif
static_assert(sizeof(DOKAN_FILE_INFO) == (sizeof(void *) == 8 ? 64u : 56u));
static_assert(sizeof(DOKAN_FILE_INFO) == 48u + 2u * sizeof(PVOID));
static_assert((sizeof(DOKAN_FILE_INFO) & 7u) == 0u);
static_assert(DOKAN_FILE_INFO_V3_0_SIZE == sizeof(DOKAN_FILE_INFO));
static_assert(offsetof(DOKAN_FILE_INFO, StructSize) == 0u);
static_assert(offsetof(DOKAN_FILE_INFO, Flags) == 4u);
static_assert(offsetof(DOKAN_FILE_INFO, Context) == 8u);
static_assert(offsetof(DOKAN_FILE_INFO, DokanContext) == 16u);
static_assert(offsetof(DOKAN_FILE_INFO, FcbId) == 24u);
static_assert(offsetof(DOKAN_FILE_INFO, ProcessId) == 32u);
static_assert(offsetof(DOKAN_FILE_INFO, LockKey) == 36u);
static_assert(offsetof(DOKAN_FILE_INFO, IsDirectory) == 40u);
static_assert(offsetof(DOKAN_FILE_INFO, DeletePending) == 41u);
static_assert(offsetof(DOKAN_FILE_INFO, PagingIo) == 42u);
static_assert(offsetof(DOKAN_FILE_INFO, SynchronousIo) == 43u);
static_assert(offsetof(DOKAN_FILE_INFO, Nocache) == 44u);
static_assert(offsetof(DOKAN_FILE_INFO, WriteToEndOfFile) == 45u);
static_assert(offsetof(DOKAN_FILE_INFO, CaseSensitive) == 46u);
static_assert(offsetof(DOKAN_FILE_INFO, Reserved0) == 47u);
static_assert(offsetof(DOKAN_FILE_INFO, DokanOptions) == 48u);
static_assert(offsetof(DOKAN_FILE_INFO, ReservedPtr) == 48u + sizeof(void *));
static_assert(offsetof(DOKAN_FILE_INFO, ReservedPtr) + sizeof(PVOID) ==
              sizeof(DOKAN_FILE_INFO));
static_assert(std::is_same_v<decltype(DOKAN_FILE_INFO::StructSize), ULONG>);
static_assert(std::is_same_v<decltype(DOKAN_FILE_INFO::Flags), ULONG>);
static_assert(std::is_same_v<decltype(DOKAN_FILE_INFO::FcbId), ULONG64>);
static_assert(std::is_same_v<decltype(DOKAN_FILE_INFO::LockKey), ULONG>);
static_assert(std::is_same_v<decltype(DOKAN_FILE_INFO::Reserved0), UCHAR>);
static_assert(std::is_same_v<decltype(DOKAN_FILE_INFO::DokanOptions),
                             const DOKAN_OPTIONS *>);
static_assert(!std::is_convertible_v<decltype(DOKAN_FILE_INFO::DokanOptions),
                                     PDOKAN_OPTIONS>);
static_assert(std::is_same_v<decltype(DOKAN_FILE_INFO::ReservedPtr), PVOID>);
template <typename T>
concept HasProcessingContext = requires(const T &v) { v.ProcessingContext; };
static_assert(!HasProcessingContext<DOKAN_FILE_INFO>);

// Metadata struct layouts (0 implicit padding even under ambient pack(1)) and
// unified NTSTATUS fill-callback signatures.
static_assert(DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS == (1u << 0));
#if DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS != 1u || \
    DOKAN_BASIC_INFORMATION_V3_0_SIZE != 40u ||   \
    DOKAN_FILE_INFORMATION_V3_0_SIZE != 80u
#error "Metadata ABI macros must evaluate cleanly in #if expressions"
#endif
#if defined(_WIN64) || defined(__LP64__)
#if DOKAN_FIND_DATA_V3_0_SIZE != 88u || DOKAN_STREAM_DATA_V3_0_SIZE != 40u
#error "64-bit FIND_DATA/STREAM_DATA V3_0_SIZE mismatch in #if"
#endif
#else
#if DOKAN_FIND_DATA_V3_0_SIZE != 80u || DOKAN_STREAM_DATA_V3_0_SIZE != 32u
#error "32-bit FIND_DATA/STREAM_DATA V3_0_SIZE mismatch in #if"
#endif
#endif

static_assert(sizeof(DOKAN_BASIC_INFORMATION) == 40u);
static_assert((sizeof(DOKAN_BASIC_INFORMATION) & 7u) == 0u);
static_assert(DOKAN_BASIC_INFORMATION_V3_0_SIZE ==
              sizeof(DOKAN_BASIC_INFORMATION));
static_assert(offsetof(DOKAN_BASIC_INFORMATION, StructSize) == 0u);
static_assert(offsetof(DOKAN_BASIC_INFORMATION, FileAttributes) == 4u);
static_assert(offsetof(DOKAN_BASIC_INFORMATION, CreationTime) == 8u);
static_assert(offsetof(DOKAN_BASIC_INFORMATION, LastAccessTime) == 16u);
static_assert(offsetof(DOKAN_BASIC_INFORMATION, LastWriteTime) == 24u);
static_assert(offsetof(DOKAN_BASIC_INFORMATION, ChangeTime) == 32u);
static_assert(offsetof(DOKAN_BASIC_INFORMATION, ChangeTime) +
                  sizeof(LARGE_INTEGER) ==
              sizeof(DOKAN_BASIC_INFORMATION));
static_assert(
    std::is_same_v<decltype(DOKAN_BASIC_INFORMATION::StructSize), ULONG>);
static_assert(
    std::is_same_v<decltype(DOKAN_BASIC_INFORMATION::FileAttributes), ULONG>);

static_assert(sizeof(DOKAN_FILE_INFORMATION) == 80u);
static_assert((sizeof(DOKAN_FILE_INFORMATION) & 7u) == 0u);
static_assert(DOKAN_FILE_INFORMATION_V3_0_SIZE ==
              sizeof(DOKAN_FILE_INFORMATION));
static_assert(offsetof(DOKAN_FILE_INFORMATION, StructSize) == 0u);
static_assert(offsetof(DOKAN_FILE_INFORMATION, Flags) == 4u);
static_assert(offsetof(DOKAN_FILE_INFORMATION, FileAttributes) == 8u);
static_assert(offsetof(DOKAN_FILE_INFORMATION, NumberOfLinks) == 12u);
static_assert(offsetof(DOKAN_FILE_INFORMATION, CreationTime) == 16u);
static_assert(offsetof(DOKAN_FILE_INFORMATION, LastAccessTime) == 24u);
static_assert(offsetof(DOKAN_FILE_INFORMATION, LastWriteTime) == 32u);
static_assert(offsetof(DOKAN_FILE_INFORMATION, ChangeTime) == 40u);
static_assert(offsetof(DOKAN_FILE_INFORMATION, AllocationSize) == 48u);
static_assert(offsetof(DOKAN_FILE_INFORMATION, EndOfFile) == 56u);
static_assert(offsetof(DOKAN_FILE_INFORMATION, FileIndex) == 64u);
static_assert(offsetof(DOKAN_FILE_INFORMATION, ReparseTag) == 72u);
static_assert(offsetof(DOKAN_FILE_INFORMATION, EffectiveAccess) == 76u);
static_assert(offsetof(DOKAN_FILE_INFORMATION, EffectiveAccess) +
                  sizeof(ACCESS_MASK) ==
              sizeof(DOKAN_FILE_INFORMATION));
static_assert(
    std::is_same_v<decltype(DOKAN_FILE_INFORMATION::StructSize), ULONG>);
static_assert(std::is_same_v<decltype(DOKAN_FILE_INFORMATION::Flags), ULONG>);
static_assert(std::is_same_v<decltype(DOKAN_FILE_INFORMATION::EffectiveAccess),
                             ACCESS_MASK>);

static_assert(sizeof(DOKAN_FIND_DATA) == (sizeof(void *) == 8 ? 88u : 80u));
static_assert(sizeof(DOKAN_FIND_DATA) == 72u + 2u * sizeof(PVOID));
static_assert((sizeof(DOKAN_FIND_DATA) & 7u) == 0u);
static_assert(DOKAN_FIND_DATA_V3_0_SIZE == sizeof(DOKAN_FIND_DATA));
static_assert(offsetof(DOKAN_FIND_DATA, StructSize) == 0u);
static_assert(offsetof(DOKAN_FIND_DATA, Flags) == 4u);
static_assert(offsetof(DOKAN_FIND_DATA, FileAttributes) == 8u);
static_assert(offsetof(DOKAN_FIND_DATA, ReparseTag) == 12u);
static_assert(offsetof(DOKAN_FIND_DATA, CreationTime) == 16u);
static_assert(offsetof(DOKAN_FIND_DATA, LastAccessTime) == 24u);
static_assert(offsetof(DOKAN_FIND_DATA, LastWriteTime) == 32u);
static_assert(offsetof(DOKAN_FIND_DATA, ChangeTime) == 40u);
static_assert(offsetof(DOKAN_FIND_DATA, AllocationSize) == 48u);
static_assert(offsetof(DOKAN_FIND_DATA, EndOfFile) == 56u);
static_assert(offsetof(DOKAN_FIND_DATA, FileIndex) == 64u);
static_assert(offsetof(DOKAN_FIND_DATA, FileName) == 72u);
static_assert(offsetof(DOKAN_FIND_DATA, ReservedPtr) == 72u + sizeof(void *));
static_assert(offsetof(DOKAN_FIND_DATA, ReservedPtr) + sizeof(PVOID) ==
              sizeof(DOKAN_FIND_DATA));
static_assert(std::is_same_v<decltype(DOKAN_FIND_DATA::StructSize), ULONG>);
static_assert(std::is_same_v<decltype(DOKAN_FIND_DATA::Flags), ULONG>);
static_assert(std::is_same_v<decltype(DOKAN_FIND_DATA::FileName), LPCWSTR>);
static_assert(std::is_same_v<decltype(DOKAN_FIND_DATA::ReservedPtr), PVOID>);

static_assert(sizeof(DOKAN_STREAM_DATA) == (sizeof(void *) == 8 ? 40u : 32u));
static_assert(sizeof(DOKAN_STREAM_DATA) == 24u + 2u * sizeof(PVOID));
static_assert((sizeof(DOKAN_STREAM_DATA) & 7u) == 0u);
static_assert(DOKAN_STREAM_DATA_V3_0_SIZE == sizeof(DOKAN_STREAM_DATA));
static_assert(offsetof(DOKAN_STREAM_DATA, StructSize) == 0u);
static_assert(offsetof(DOKAN_STREAM_DATA, Flags) == 4u);
static_assert(offsetof(DOKAN_STREAM_DATA, StreamSize) == 8u);
static_assert(offsetof(DOKAN_STREAM_DATA, StreamAllocationSize) == 16u);
static_assert(offsetof(DOKAN_STREAM_DATA, StreamName) == 24u);
static_assert(offsetof(DOKAN_STREAM_DATA, ReservedPtr) == 24u + sizeof(void *));
static_assert(offsetof(DOKAN_STREAM_DATA, ReservedPtr) + sizeof(PVOID) ==
              sizeof(DOKAN_STREAM_DATA));
static_assert(std::is_same_v<decltype(DOKAN_STREAM_DATA::StructSize), ULONG>);
static_assert(std::is_same_v<decltype(DOKAN_STREAM_DATA::Flags), ULONG>);
static_assert(std::is_same_v<decltype(DOKAN_STREAM_DATA::StreamName), LPCWSTR>);
static_assert(std::is_same_v<decltype(DOKAN_STREAM_DATA::ReservedPtr), PVOID>);

static_assert(std::is_same_v<PFillFindData,
                             NTSTATUS(__stdcall *)(const DOKAN_FIND_DATA *,
                                                   const DOKAN_FILE_INFO *)>);
static_assert(std::is_same_v<PFillFindStreamData,
                             NTSTATUS(__stdcall *)(const DOKAN_STREAM_DATA *,
                                                   const DOKAN_FILE_INFO *)>);
static_assert(std::is_same_v<decltype(DOKAN_OPERATIONS::FindStreams),
                             NTSTATUS(__stdcall *)(LPCWSTR, PFillFindStreamData,
                                                   const DOKAN_FILE_INFO *)>);

// Fixed non-extensible NT-mirror security structs and transitive constness.
static_assert(sizeof(DOKAN_UNICODE_STRING) == (sizeof(void *) == 8 ? 16u : 8u));
static_assert(std::is_same_v<decltype(DOKAN_UNICODE_STRING::Buffer), PCWSTR>);
static_assert(sizeof(DOKAN_ACCESS_STATE) == (sizeof(void *) == 8 ? 64u : 40u));
static_assert(std::is_same_v<decltype(DOKAN_ACCESS_STATE::SecurityDescriptor),
                             const VOID *>);
static_assert(sizeof(DOKAN_IO_SECURITY_CONTEXT) ==
              (sizeof(void *) == 8 ? 72u : 44u));

// DOKAN_CREATE_PARAMS layout (48 B on Win32, 56 B on x64/ARM64, 0 padding).
static_assert(DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED == (1u << 0));
static_assert(sizeof(DOKAN_CREATE_PARAMS) == (sizeof(void *) == 8 ? 56u : 48u));
static_assert(DOKAN_CREATE_PARAMS_V3_0_SIZE == sizeof(DOKAN_CREATE_PARAMS));
static_assert(offsetof(DOKAN_CREATE_PARAMS, StructSize) == 0u);
static_assert(offsetof(DOKAN_CREATE_PARAMS, Flags) == 4u);
static_assert(offsetof(DOKAN_CREATE_PARAMS, DesiredAccess) == 8u);
static_assert(offsetof(DOKAN_CREATE_PARAMS, FileAttributes) == 12u);
static_assert(offsetof(DOKAN_CREATE_PARAMS, ShareAccess) == 16u);
static_assert(offsetof(DOKAN_CREATE_PARAMS, CreateDisposition) == 20u);
static_assert(offsetof(DOKAN_CREATE_PARAMS, CreateOptions) == 24u);
static_assert(offsetof(DOKAN_CREATE_PARAMS, SdAssignStatus) == 28u);
static_assert(offsetof(DOKAN_CREATE_PARAMS, AllocationSize) == 32u);
static_assert(offsetof(DOKAN_CREATE_PARAMS, SecurityContext) == 40u);
static_assert(offsetof(DOKAN_CREATE_PARAMS, ReservedPtr) ==
              40u + sizeof(void *));
static_assert(offsetof(DOKAN_CREATE_PARAMS, ReservedPtr) + sizeof(PVOID) ==
              sizeof(DOKAN_CREATE_PARAMS));
static_assert(
    std::is_same_v<decltype(DOKAN_CREATE_PARAMS::SdAssignStatus), NTSTATUS>);
static_assert(std::is_same_v<decltype(DOKAN_CREATE_PARAMS::AllocationSize),
                             LARGE_INTEGER>);
static_assert(std::is_same_v<decltype(DOKAN_CREATE_PARAMS::SecurityContext),
                             const DOKAN_IO_SECURITY_CONTEXT *>);
static_assert(
    std::is_same_v<decltype(DOKAN_CREATE_PARAMS::ReservedPtr), PVOID>);

// DOKAN_CREATE_RESULT layout (32 B on Win32/x64/ARM64, 0 padding).
static_assert(DOKAN_CREATE_RESULT_HAS_INFORMATION == (1u << 0));
static_assert(DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS == (1u << 1));
static_assert(DOKAN_CREATE_RESULT_HAS_SIZES == (1u << 2));
static_assert(sizeof(DOKAN_CREATE_RESULT) == 32u);
static_assert(DOKAN_CREATE_RESULT_V3_0_SIZE == sizeof(DOKAN_CREATE_RESULT));
static_assert(offsetof(DOKAN_CREATE_RESULT, StructSize) == 0u);
static_assert(offsetof(DOKAN_CREATE_RESULT, Flags) == 4u);
static_assert(offsetof(DOKAN_CREATE_RESULT, Information) == 8u);
static_assert(offsetof(DOKAN_CREATE_RESULT, GrantedAccess) == 12u);
static_assert(offsetof(DOKAN_CREATE_RESULT, EndOfFile) == 16u);
static_assert(offsetof(DOKAN_CREATE_RESULT, AllocationSize) == 24u);
static_assert(offsetof(DOKAN_CREATE_RESULT, AllocationSize) +
                  sizeof(LARGE_INTEGER) ==
              sizeof(DOKAN_CREATE_RESULT));
static_assert(
    std::is_same_v<decltype(DOKAN_CREATE_RESULT::GrantedAccess), ACCESS_MASK>);

// DOKAN_WRITE_RESULT layout (40 B on Win32/x64/ARM64, 0 padding).
static_assert(DOKAN_WRITE_RESULT_HAS_END_OFFSET == (1u << 0));
static_assert(DOKAN_WRITE_RESULT_HAS_SIZES == (1u << 1));
static_assert(DOKAN_WRITE_RESULT_GROWTH_KNOWN == (1u << 2));
static_assert(DOKAN_WRITE_RESULT_EOF_EXTENDED == (1u << 3));
static_assert(sizeof(DOKAN_WRITE_RESULT) == 40u);
static_assert(DOKAN_WRITE_RESULT_V3_0_SIZE == sizeof(DOKAN_WRITE_RESULT));
static_assert(offsetof(DOKAN_WRITE_RESULT, StructSize) == 0u);
static_assert(offsetof(DOKAN_WRITE_RESULT, Flags) == 4u);
static_assert(offsetof(DOKAN_WRITE_RESULT, BytesWritten) == 8u);
static_assert(offsetof(DOKAN_WRITE_RESULT, Reserved0) == 12u);
static_assert(offsetof(DOKAN_WRITE_RESULT, EndOffset) == 16u);
static_assert(offsetof(DOKAN_WRITE_RESULT, EndOfFile) == 24u);
static_assert(offsetof(DOKAN_WRITE_RESULT, AllocationSize) == 32u);
static_assert(offsetof(DOKAN_WRITE_RESULT, AllocationSize) +
                  sizeof(LARGE_INTEGER) ==
              sizeof(DOKAN_WRITE_RESULT));
static_assert(
    std::is_same_v<decltype(DOKAN_WRITE_RESULT::BytesWritten), ULONG>);
static_assert(
    std::is_same_v<decltype(DOKAN_WRITE_RESULT::EndOffset), LARGE_INTEGER>);

// DOKAN_MUTATION_RESULT layout (32 B on Win32/x64/ARM64, 0 padding).
static_assert(DOKAN_MUTATION_RESULT_HAS_SIZES == (1u << 0));
static_assert(DOKAN_CLEANUP_OUTCOME_UNKNOWN == 0u);
static_assert(DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING == 1u);
static_assert(DOKAN_CLEANUP_OUTCOME_DECLINED == 2u);
static_assert(DOKAN_CLEANUP_OUTCOME_REMOVED == 3u);
static_assert(sizeof(DOKAN_MUTATION_RESULT) == 32u);
static_assert(DOKAN_MUTATION_RESULT_V3_0_SIZE == sizeof(DOKAN_MUTATION_RESULT));
static_assert(offsetof(DOKAN_MUTATION_RESULT, StructSize) == 0u);
static_assert(offsetof(DOKAN_MUTATION_RESULT, Flags) == 4u);
static_assert(offsetof(DOKAN_MUTATION_RESULT, Outcome) == 8u);
static_assert(offsetof(DOKAN_MUTATION_RESULT, NotifyFilter) == 12u);
static_assert(offsetof(DOKAN_MUTATION_RESULT, EndOfFile) == 16u);
static_assert(offsetof(DOKAN_MUTATION_RESULT, AllocationSize) == 24u);
static_assert(offsetof(DOKAN_MUTATION_RESULT, AllocationSize) +
                  sizeof(LARGE_INTEGER) ==
              sizeof(DOKAN_MUTATION_RESULT));
static_assert(std::is_same_v<decltype(DOKAN_MUTATION_RESULT::Outcome), ULONG>);
static_assert(
    std::is_same_v<decltype(DOKAN_MUTATION_RESULT::NotifyFilter), ULONG>);

static_assert(std::is_same_v<
              decltype(DOKAN_OPERATIONS::ZwCreateFile),
              NTSTATUS(__stdcall *)(LPCWSTR, const DOKAN_CREATE_PARAMS *,
                                    DOKAN_CREATE_RESULT *, DOKAN_FILE_INFO *)>);
static_assert(std::is_same_v<decltype(DOKAN_OPERATIONS::Cleanup),
                             VOID(__stdcall *)(LPCWSTR, DOKAN_MUTATION_RESULT *,
                                               const DOKAN_FILE_INFO *)>);
static_assert(
    std::is_same_v<decltype(DOKAN_OPERATIONS::CloseFile),
                   VOID(__stdcall *)(LPCWSTR, const DOKAN_FILE_INFO *)>);
static_assert(
    std::is_same_v<decltype(DOKAN_OPERATIONS::WriteFile),
                   NTSTATUS(__stdcall *)(LPCWSTR, LPCVOID, DWORD, LONGLONG,
                                         DOKAN_WRITE_RESULT *,
                                         const DOKAN_FILE_INFO *)>);
static_assert(std::is_same_v<decltype(DOKAN_OPERATIONS::SetAllocationSize),
                             NTSTATUS(__stdcall *)(LPCWSTR, LONGLONG,
                                                   DOKAN_MUTATION_RESULT *,
                                                   const DOKAN_FILE_INFO *)>);
static_assert(
    std::is_same_v<decltype(DOKAN_OPERATIONS::GetFileSecurity),
                   NTSTATUS(__stdcall *)(LPCWSTR, SECURITY_INFORMATION,
                                         PSECURITY_DESCRIPTOR, ULONG, PULONG,
                                         const DOKAN_FILE_INFO *)>);
static_assert(std::is_same_v<
              decltype(DOKAN_OPERATIONS::SetFileSecurity),
              NTSTATUS(__stdcall *)(LPCWSTR, SECURITY_INFORMATION, const VOID *,
                                    ULONG, const DOKAN_FILE_INFO *)>);

// DOKAN_VOLUME_INFORMATION layout (56 B on Win32, 64 B on x64/ARM64, 0 tail
// padding) and DOKAN_LOCK_* / LockFile / UnlockFile / GetVolumeInformation.
#if defined(SL_FAIL_IMMEDIATELY) || defined(SL_EXCLUSIVE_LOCK)
#error "dokan/dokan.h must not leak WDK SL_* lock flags"
#endif
static_assert(DOKAN_VOLUME_INFO_HAS_CREATION_TIME == (1u << 0));
static_assert(DOKAN_LOCK_EXCLUSIVE == (1u << 0));
static_assert(DOKAN_LOCK_FAIL_IMMEDIATELY == (1u << 1));
static_assert(sizeof(DOKAN_VOLUME_INFORMATION) ==
              (sizeof(void *) == 8 ? 64u : 56u));
static_assert(DOKAN_VOLUME_INFORMATION_V3_0_SIZE ==
              sizeof(DOKAN_VOLUME_INFORMATION));
static_assert(offsetof(DOKAN_VOLUME_INFORMATION, StructSize) == 0u);
static_assert(offsetof(DOKAN_VOLUME_INFORMATION, Flags) == 4u);
static_assert(offsetof(DOKAN_VOLUME_INFORMATION, VolumeSerialNumber) == 8u);
static_assert(offsetof(DOKAN_VOLUME_INFORMATION, VolumeCreationTime) == 16u);
static_assert(offsetof(DOKAN_VOLUME_INFORMATION, MaximumComponentLength) ==
              24u);
static_assert(offsetof(DOKAN_VOLUME_INFORMATION, FileSystemFlags) == 28u);
static_assert(offsetof(DOKAN_VOLUME_INFORMATION, VolumeNameSize) == 32u);
static_assert(offsetof(DOKAN_VOLUME_INFORMATION, FileSystemNameSize) == 36u);
static_assert(offsetof(DOKAN_VOLUME_INFORMATION, SupportsObjects) == 40u);
static_assert(offsetof(DOKAN_VOLUME_INFORMATION, Reserved0) == 41u);
static_assert(sizeof(DOKAN_VOLUME_INFORMATION::Reserved0) == 7u);
static_assert(offsetof(DOKAN_VOLUME_INFORMATION, VolumeNameBuffer) == 48u);
static_assert(offsetof(DOKAN_VOLUME_INFORMATION, FileSystemNameBuffer) ==
              48u + sizeof(void *));
static_assert(offsetof(DOKAN_VOLUME_INFORMATION, FileSystemNameBuffer) +
                  sizeof(LPWSTR) ==
              sizeof(DOKAN_VOLUME_INFORMATION));
static_assert(std::is_same_v<
              decltype(DOKAN_VOLUME_INFORMATION::VolumeSerialNumber), ULONG64>);
static_assert(
    std::is_same_v<decltype(DOKAN_VOLUME_INFORMATION::VolumeCreationTime),
                   LARGE_INTEGER>);
static_assert(std::is_same_v<
              decltype(DOKAN_VOLUME_INFORMATION::SupportsObjects), BOOLEAN>);
static_assert(std::is_same_v<
              decltype(DOKAN_VOLUME_INFORMATION::VolumeNameBuffer), LPWSTR>);
static_assert(
    std::is_same_v<decltype(DOKAN_VOLUME_INFORMATION::FileSystemNameBuffer),
                   LPWSTR>);
static_assert(
    std::is_same_v<PDOKAN_VOLUME_INFORMATION, DOKAN_VOLUME_INFORMATION *>);
static_assert(
    std::is_same_v<decltype(DOKAN_OPERATIONS::LockFile),
                   NTSTATUS(__stdcall *)(LPCWSTR, ULONGLONG, ULONGLONG, ULONG,
                                         ULONG, const DOKAN_FILE_INFO *)>);
static_assert(
    std::is_same_v<decltype(DOKAN_OPERATIONS::UnlockFile),
                   NTSTATUS(__stdcall *)(LPCWSTR, ULONGLONG, ULONGLONG, ULONG,
                                         const DOKAN_FILE_INFO *)>);
static_assert(std::is_same_v<decltype(DOKAN_OPERATIONS::GetVolumeInformation),
                             NTSTATUS(__stdcall *)(DOKAN_VOLUME_INFORMATION *,
                                                   const DOKAN_FILE_INFO *)>);

// DOKAN_OPERATIONS layout (104 B on Win32, 200 B on x64/ARM64, 0 tail padding).
static_assert(sizeof(DOKAN_OPERATIONS) == (sizeof(void *) == 8 ? 200u : 104u));
static_assert(DOKAN_OPERATIONS_V3_0_SIZE == sizeof(DOKAN_OPERATIONS));
static_assert(offsetof(DOKAN_OPERATIONS, StructSize) == 0u);
static_assert(offsetof(DOKAN_OPERATIONS, Reserved0) == 4u);
static_assert(offsetof(DOKAN_OPERATIONS, ZwCreateFile) == 8u);
static_assert(offsetof(DOKAN_OPERATIONS, FindStreams) ==
              8u + 23u * sizeof(void *));
static_assert(offsetof(DOKAN_OPERATIONS, FindStreams) + sizeof(void *) ==
              sizeof(DOKAN_OPERATIONS));

static_assert(std::is_same_v<decltype(&DokanMain),
                             int(__stdcall *)(const DOKAN_OPTIONS *,
                                              const DOKAN_OPERATIONS *)>);
static_assert(
    std::is_same_v<decltype(&DokanCreateFileSystem),
                   int(__stdcall *)(const DOKAN_OPTIONS *,
                                    const DOKAN_OPERATIONS *, DOKAN_HANDLE *)>);
static_assert(std::is_same_v<decltype(&DokanGetActiveFeatures),
                             BOOL(__stdcall *)(DOKAN_HANDLE, PULONG64)>);

// File system type constants and DOKAN_MOUNT_POINT_INFO arena layout (40 B on
// Win32, 56 B on x64/ARM64, 0 implicit padding even under ambient pack(1)).
static_assert(DOKAN_DISK_FILE_SYSTEM == 0u);
static_assert(DOKAN_NETWORK_FILE_SYSTEM == 1u);
#if DOKAN_DISK_FILE_SYSTEM != 0u || DOKAN_NETWORK_FILE_SYSTEM != 1u
#error "DOKAN_*_FILE_SYSTEM macros must evaluate cleanly in #if expressions"
#endif
static_assert(sizeof(DOKAN_MOUNT_POINT_INFO) ==
              (sizeof(void *) == 8 ? 56u : 40u));
static_assert(DOKAN_MOUNT_POINT_INFO_V3_0_SIZE ==
              sizeof(DOKAN_MOUNT_POINT_INFO));
static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, StructSize) == 0u);
static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, NextEntryOffset) == 4u);
static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, Type) == 8u);
static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, SessionId) == 12u);
static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, MountOptions) == 16u);
static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, MountPoint) == 24u);
static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, UNCName) ==
              24u + sizeof(void *));
static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, DeviceName) ==
              24u + 2u * sizeof(void *));
static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, ReservedPtr) ==
              24u + 3u * sizeof(void *));
static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, ReservedPtr) + sizeof(PVOID) ==
              sizeof(DOKAN_MOUNT_POINT_INFO));
static_assert(
    std::is_same_v<decltype(DOKAN_MOUNT_POINT_INFO::MountPoint), LPCWSTR>);
static_assert(
    std::is_same_v<decltype(DOKAN_MOUNT_POINT_INFO::UNCName), LPCWSTR>);
static_assert(
    std::is_same_v<decltype(DOKAN_MOUNT_POINT_INFO::DeviceName), LPCWSTR>);
static_assert(
    std::is_same_v<decltype(DOKAN_MOUNT_POINT_INFO::ReservedPtr), PVOID>);
static_assert(
    std::is_same_v<PDOKAN_MOUNT_POINT_INFO, DOKAN_MOUNT_POINT_INFO *>);
static_assert(
    std::is_same_v<PCDOKAN_MOUNT_POINT_INFO, const DOKAN_MOUNT_POINT_INFO *>);
// Unevaluated declaration; DOKAN_NEXT_MOUNT_POINT_INFO requires non-NULL.
extern const DOKAN_MOUNT_POINT_INFO *dokan_header_check_mp_entry;
static_assert(std::is_same_v<decltype(DOKAN_NEXT_MOUNT_POINT_INFO(
                                 dokan_header_check_mp_entry)),
                             const DOKAN_MOUNT_POINT_INFO *>);
static_assert(
    std::is_same_v<decltype(&DokanGetMountPointList),
                   const DOKAN_MOUNT_POINT_INFO *(__stdcall *)(BOOL, PULONG)>);
static_assert(
    std::is_same_v<decltype(&DokanReleaseMountPointList),
                   VOID(__stdcall *)(const DOKAN_MOUNT_POINT_INFO *)>);

// Published IRP timeout constants (exercised against the driver in
// cancel_test.cpp).
static_assert(DOKAN_IRP_TIMEOUT_DEFAULT_MS == 15000u);
static_assert(DOKAN_IRP_TIMEOUT_MIN_MS == 15000u);
static_assert(DOKAN_IRP_TIMEOUT_MAX_MS == 300000u);

// Additive NT create-information and create-option constants match WDK values.
static_assert(FILE_SUPERSEDED == 0x00000000);
static_assert(FILE_OPENED == 0x00000001);
static_assert(FILE_CREATED == 0x00000002);
static_assert(FILE_OVERWRITTEN == 0x00000003);
static_assert(FILE_EXISTS == 0x00000004);
static_assert(FILE_DOES_NOT_EXIST == 0x00000005);
static_assert(FILE_COMPLETE_IF_OPLOCKED == 0x00000100);
static_assert(FILE_OPEN_FOR_BACKUP_INTENT == 0x00004000);
static_assert(FILE_NO_COMPRESSION == 0x00008000);
static_assert(FILE_OPEN_REQUIRING_OPLOCK == 0x00010000);
static_assert(FILE_DISALLOW_EXCLUSIVE == 0x00020000);
static_assert(FILE_SESSION_AWARE == 0x00040000);
static_assert(FILE_RESERVE_OPFILTER == 0x00100000);
static_assert(FILE_OPEN_REPARSE_POINT == 0x00200000);
static_assert(FILE_OPEN_NO_RECALL == 0x00400000);
static_assert(FILE_OPEN_FOR_FREE_SPACE_QUERY == 0x00800000);
static_assert(FILE_SUPPORTS_POSIX_UNLINK_RENAME == 0x00000400);

// All public structs keep natural /Zp8 alignment even under ambient pack(1).
static_assert(alignof(DOKAN_UNICODE_STRING) == sizeof(void *));
static_assert(alignof(DOKAN_ACCESS_STATE) == sizeof(void *));
static_assert(alignof(DOKAN_IO_SECURITY_CONTEXT) == sizeof(void *));
static_assert(alignof(DOKAN_CREATE_PARAMS) == 8);
static_assert(alignof(DOKAN_CREATE_RESULT) == 8);
static_assert(alignof(DOKAN_WRITE_RESULT) == 8);
static_assert(alignof(DOKAN_MUTATION_RESULT) == 8);
static_assert(alignof(DOKAN_VOLUME_INFORMATION) == 8);
static_assert(alignof(DOKAN_MOUNT_POINT_INFO) == 8);
static_assert(alignof(DOKAN_BASIC_INFORMATION) == 8);
static_assert(alignof(DOKAN_OPTIONS) == 8);
static_assert(alignof(DOKAN_FILE_INFO) == 8);
static_assert(alignof(DOKAN_FILE_INFORMATION) == 8);
static_assert(alignof(DOKAN_FIND_DATA) == 8);
static_assert(alignof(DOKAN_STREAM_DATA) == 8);
static_assert(alignof(DOKAN_OPERATIONS) == sizeof(void *));
