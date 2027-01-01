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

// Compile-only C11 hygiene check for standalone dokan/dokan.h inclusion.

// Variadic form with leading "" keeps empty macro expansion (such as
// `#define WIN32_NO_STATUS`) valid under MSVC's traditional preprocessor too.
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
typedef struct DokanHeaderCheckPackSentinel {
  UCHAR Byte;
  ULONG64 Qword;
} DokanHeaderCheckPackSentinel;
#pragma pack(pop)
#ifndef WIN32_NO_STATUS
#error "dokan/dokan.h must preserve caller-defined empty WIN32_NO_STATUS"
#endif
_Static_assert(sizeof(DOKAN_HC_STR(WIN32_NO_STATUS)) == 1,
               "dokan/dokan.h must preserve empty WIN32_NO_STATUS expansion");
#ifndef STATUS_SUCCESS
#error "dokan/dokan.h must still expose STATUS_SUCCESS under WIN32_NO_STATUS"
#endif
_Static_assert(sizeof(DokanHeaderCheckPackSentinel) == 9,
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
_Static_assert(sizeof(DOKAN_HC_STR(WIN32_NO_STATUS)) == 1,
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

#include <stddef.h>

_Static_assert(WAIT_OBJECT_0 == 0, "WAIT_OBJECT_0 must remain usable");

// _EXPORTING must not strip __declspec(dllimport); only DOKAN_EXPORTING does.
_Static_assert(sizeof(DOKAN_HC_STR(DOKANAPI)) ==
                   sizeof("__declspec(dllimport) __stdcall"),
               "DOKANAPI must retain __declspec(dllimport) without "
               "DOKAN_EXPORTING");

// Opaque DOKAN_HANDLE must be distinct from HANDLE, PVOID, and HMODULE while
// staying pointer-sized.
_Static_assert(_Generic((DOKAN_HANDLE)0, HANDLE: 0, DOKAN_HANDLE: 1) == 1,
               "DOKAN_HANDLE must be distinct from HANDLE");
_Static_assert(_Generic((DOKAN_HANDLE)0, PVOID: 0, DOKAN_HANDLE: 1) == 1,
               "DOKAN_HANDLE must be distinct from PVOID");
_Static_assert(_Generic((DOKAN_HANDLE)0, HMODULE: 0, DOKAN_HANDLE: 1) == 1,
               "DOKAN_HANDLE must be distinct from HMODULE");
_Static_assert(_Generic((PDOKAN_HANDLE)0, DOKAN_HANDLE *: 1, default: 0) == 1,
               "PDOKAN_HANDLE must be DOKAN_HANDLE *");
_Static_assert(sizeof(DOKAN_HANDLE) == sizeof(void *),
               "DOKAN_HANDLE must remain pointer-sized");
_Static_assert(_Alignof(DOKAN_HANDLE) == _Alignof(void *),
               "DOKAN_HANDLE must retain pointer alignment");

// Negative error macros must be parenthesized. `-DOKAN_*` checks values only
// (`- -1` remains two preprocessing tokens); the DOKAN_HC_STR assertions below
// enforce the surrounding parentheses (exact spelling is checked in C++20).
_Static_assert(DOKAN_SUCCESS == 0, "DOKAN_SUCCESS");
_Static_assert(-DOKAN_ERROR == 1, "DOKAN_ERROR value");
_Static_assert(-DOKAN_DRIVE_LETTER_ERROR == 2,
               "DOKAN_DRIVE_LETTER_ERROR value");
_Static_assert(-DOKAN_DRIVER_INSTALL_ERROR == 3,
               "DOKAN_DRIVER_INSTALL_ERROR value");
_Static_assert(-DOKAN_START_ERROR == 4, "DOKAN_START_ERROR value");
_Static_assert(-DOKAN_MOUNT_ERROR == 5, "DOKAN_MOUNT_ERROR value");
_Static_assert(-DOKAN_MOUNT_POINT_ERROR == 6, "DOKAN_MOUNT_POINT_ERROR value");
_Static_assert(-DOKAN_VERSION_ERROR == 7, "DOKAN_VERSION_ERROR value");
_Static_assert(-DOKAN_NOT_INITIALIZED_ERROR == 8,
               "DOKAN_NOT_INITIALIZED_ERROR value");
_Static_assert(-DOKAN_INVALID_PARAMETER_ERROR == 9,
               "DOKAN_INVALID_PARAMETER_ERROR value");
_Static_assert(-DOKAN_RESOURCE_ERROR == 10, "DOKAN_RESOURCE_ERROR value");
_Static_assert(sizeof(DOKAN_HC_STR(DOKAN_ERROR)) == sizeof("(-1)"),
               "DOKAN_ERROR must be parenthesized");
_Static_assert(sizeof(DOKAN_HC_STR(DOKAN_DRIVE_LETTER_ERROR)) == sizeof("(-2)"),
               "DOKAN_DRIVE_LETTER_ERROR must be parenthesized");
_Static_assert(sizeof(DOKAN_HC_STR(DOKAN_DRIVER_INSTALL_ERROR)) ==
                   sizeof("(-3)"),
               "DOKAN_DRIVER_INSTALL_ERROR must be parenthesized");
_Static_assert(sizeof(DOKAN_HC_STR(DOKAN_START_ERROR)) == sizeof("(-4)"),
               "DOKAN_START_ERROR must be parenthesized");
_Static_assert(sizeof(DOKAN_HC_STR(DOKAN_MOUNT_ERROR)) == sizeof("(-5)"),
               "DOKAN_MOUNT_ERROR must be parenthesized");
_Static_assert(sizeof(DOKAN_HC_STR(DOKAN_MOUNT_POINT_ERROR)) == sizeof("(-6)"),
               "DOKAN_MOUNT_POINT_ERROR must be parenthesized");
_Static_assert(sizeof(DOKAN_HC_STR(DOKAN_VERSION_ERROR)) == sizeof("(-7)"),
               "DOKAN_VERSION_ERROR must be parenthesized");
_Static_assert(sizeof(DOKAN_HC_STR(DOKAN_NOT_INITIALIZED_ERROR)) ==
                   sizeof("(-8)"),
               "DOKAN_NOT_INITIALIZED_ERROR must be parenthesized");
_Static_assert(sizeof(DOKAN_HC_STR(DOKAN_INVALID_PARAMETER_ERROR)) ==
                   sizeof("(-9)"),
               "DOKAN_INVALID_PARAMETER_ERROR must be parenthesized");
_Static_assert(sizeof(DOKAN_HC_STR(DOKAN_RESOURCE_ERROR)) == sizeof("(-10)"),
               "DOKAN_RESOURCE_ERROR must be parenthesized");

// Log level and initialization option constants and layout (16 B on Win32,
// 24 B on x64/ARM64, zero implicit padding even under ambient pack(1)).
_Static_assert(DOKAN_LOG_LEVEL_DEFAULT == 0u, "DOKAN_LOG_LEVEL_DEFAULT");
_Static_assert(DOKAN_LOG_LEVEL_ERROR == 1u, "DOKAN_LOG_LEVEL_ERROR");
_Static_assert(DOKAN_LOG_LEVEL_WARNING == 2u, "DOKAN_LOG_LEVEL_WARNING");
_Static_assert(DOKAN_LOG_LEVEL_INFO == 3u, "DOKAN_LOG_LEVEL_INFO");
_Static_assert(DOKAN_LOG_LEVEL_DEBUG == 4u, "DOKAN_LOG_LEVEL_DEBUG");
_Static_assert(DOKAN_INIT_FLAG_DEBUG == (1u << 0), "DOKAN_INIT_FLAG_DEBUG");
_Static_assert(DOKAN_INIT_FLAG_STDERR == (1u << 1), "DOKAN_INIT_FLAG_STDERR");
_Static_assert(sizeof(DOKAN_INIT_OPTIONS) == (sizeof(void *) == 8 ? 24u : 16u),
               "DOKAN_INIT_OPTIONS size");
_Static_assert(_Alignof(DOKAN_INIT_OPTIONS) == sizeof(void *),
               "DOKAN_INIT_OPTIONS alignment");
_Static_assert(DOKAN_INIT_OPTIONS_V3_0_SIZE == sizeof(DOKAN_INIT_OPTIONS),
               "DOKAN_INIT_OPTIONS_V3_0_SIZE");
_Static_assert(offsetof(DOKAN_INIT_OPTIONS, StructSize) == 0u,
               "DOKAN_INIT_OPTIONS.StructSize offset");
_Static_assert(offsetof(DOKAN_INIT_OPTIONS, Flags) == 4u,
               "DOKAN_INIT_OPTIONS.Flags offset");
_Static_assert(offsetof(DOKAN_INIT_OPTIONS, LogCallback) == 8u,
               "DOKAN_INIT_OPTIONS.LogCallback offset");
_Static_assert(offsetof(DOKAN_INIT_OPTIONS, LogContext) == 8u + sizeof(void *),
               "DOKAN_INIT_OPTIONS.LogContext offset");
_Static_assert(offsetof(DOKAN_INIT_OPTIONS, LogContext) + sizeof(PVOID) ==
                   sizeof(DOKAN_INIT_OPTIONS),
               "DOKAN_INIT_OPTIONS zero tail padding");
_Static_assert(_Generic((PDOKAN_INIT_OPTIONS)0,
                       DOKAN_INIT_OPTIONS *: 1,
                       default: 0) == 1,
               "PDOKAN_INIT_OPTIONS must be DOKAN_INIT_OPTIONS *");
_Static_assert(_Generic((DOKAN_LOG_CALLBACK)0,
                       VOID(DOKAN_CALLBACK *)(ULONG, LPCWSTR, PVOID): 1,
                       default: 0) == 1,
               "DOKAN_LOG_CALLBACK signature");
_Static_assert(_Generic(&DokanInit,
                       int(__stdcall *)(const DOKAN_INIT_OPTIONS *): 1,
                       default: 0) == 1,
               "DokanInit signature");
_Static_assert(_Generic(&DokanShutdown,
                       int(__stdcall *)(void): 1,
                       default: 0) == 1,
               "DokanShutdown signature");

// Packed DOKAN_VERSION encoding.
_Static_assert(DOKAN_MAKE_VERSION(3, 0, 0) == 0x00030000u,
               "DOKAN_MAKE_VERSION(3, 0, 0)");
_Static_assert(DOKAN_MAKE_VERSION(3, 12, 5) == 0x00030C05u,
               "DOKAN_MAKE_VERSION(3, 12, 5)");
_Static_assert(DOKAN_MAKE_VERSION(65535, 255, 255) == 0xFFFFFFFFu,
               "DOKAN_MAKE_VERSION max");
_Static_assert(DOKAN_VERSION_MAJOR(0x00030C05u) == 3u, "DOKAN_VERSION_MAJOR");
_Static_assert(DOKAN_VERSION_MINOR(0x00030C05u) == 12u, "DOKAN_VERSION_MINOR");
_Static_assert(DOKAN_VERSION_PATCH(0x00030C05u) == 5u, "DOKAN_VERSION_PATCH");
_Static_assert(DOKAN_VERSION_MAJOR(0xFFFFFEFDu) == 65535u,
               "DOKAN_VERSION_MAJOR max");
_Static_assert(DOKAN_VERSION_MINOR(0xFFFFFEFDu) == 254u,
               "DOKAN_VERSION_MINOR high");
_Static_assert(DOKAN_VERSION_PATCH(0xFFFFFEFDu) == 253u,
               "DOKAN_VERSION_PATCH high");
_Static_assert(DOKAN_MAKE_VERSION(3, 0x102, 0x105) == 0x00030205u,
               "DOKAN_MAKE_VERSION masks components");
_Static_assert(DOKAN_VERSION_MAJOR(DOKAN_VERSION) == 3u,
               "DOKAN_VERSION major must be 3");
_Static_assert(DOKAN_VERSION >= DOKAN_MINIMUM_COMPATIBLE_VERSION,
               "DOKAN_VERSION >= DOKAN_MINIMUM_COMPATIBLE_VERSION");
_Static_assert(DOKAN_MINIMUM_COMPATIBLE_VERSION == 0x00030000u,
               "DOKAN_MINIMUM_COMPATIBLE_VERSION");
#if DOKAN_VERSION < DOKAN_MAKE_VERSION(3, 0, 0) ||              \
    DOKAN_VERSION_MAJOR(DOKAN_VERSION) != 3u ||                 \
    DOKAN_VERSION_MINOR(DOKAN_MAKE_VERSION(3, 12, 5)) != 12u || \
    DOKAN_VERSION_PATCH(DOKAN_MAKE_VERSION(3, 12, 5)) != 5u ||  \
    DOKAN_MAKE_VERSION(65535, 255, 255) != 0xFFFFFFFFu
#error "DOKAN_VERSION macros must evaluate cleanly in #if expressions"
#endif

// Option and feature bitmasks (bits 0..13 standard, bits 56..63 private).
_Static_assert(DOKAN_OPTION_POSIX_UNLINK_RENAME == (1ULL << 13),
               "DOKAN_OPTION_POSIX_UNLINK_RENAME");
_Static_assert(DOKAN_OPTION_PRIVATE_MASK == 0xFF00000000000000ULL,
               "DOKAN_OPTION_PRIVATE_MASK");
_Static_assert(DOKAN_OPTION_VALID_STANDARD_MASK == 0x3FFFULL,
               "DOKAN_OPTION_VALID_STANDARD_MASK");
_Static_assert(
    (DOKAN_OPTION_DEBUG + DOKAN_OPTION_STDERR + DOKAN_OPTION_ALT_STREAM +
     DOKAN_OPTION_WRITE_PROTECT + DOKAN_OPTION_NETWORK +
     DOKAN_OPTION_REMOVABLE + DOKAN_OPTION_MOUNT_MANAGER +
     DOKAN_OPTION_CURRENT_SESSION + DOKAN_OPTION_FILELOCK_USER_MODE +
     DOKAN_OPTION_CASE_SENSITIVE + DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE +
     DOKAN_OPTION_DISPATCH_DRIVER_LOGS + DOKAN_OPTION_ALLOW_IPC_BATCHING +
     DOKAN_OPTION_POSIX_UNLINK_RENAME) == DOKAN_OPTION_VALID_STANDARD_MASK,
    "DOKAN_OPTION_* bits must be distinct (sum == OR)");
_Static_assert((DOKAN_OPTION_VALID_STANDARD_MASK & DOKAN_OPTION_PRIVATE_MASK) ==
                   0ULL,
               "DOKAN_OPTION_VALID_STANDARD_MASK disjoint from private mask");
_Static_assert(DOKAN_FEATURE_NETWORK_FS == (1ULL << 0),
               "DOKAN_FEATURE_NETWORK_FS");
_Static_assert(DOKAN_FEATURE_OPTIONAL_FSCTLS == (1ULL << 1),
               "DOKAN_FEATURE_OPTIONAL_FSCTLS");
_Static_assert(DOKAN_FEATURE_PRIVATE_MASK == 0xFF00000000000000ULL,
               "DOKAN_FEATURE_PRIVATE_MASK");
_Static_assert(((DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS) &
                DOKAN_FEATURE_PRIVATE_MASK) == 0ULL,
               "DOKAN_FEATURE_* disjoint from private mask");

// DOKAN_OPTIONS layout (88 B on Win32, 112 B on x64/ARM64, 0 implicit padding).
_Static_assert(sizeof(DOKAN_OPTIONS) == (sizeof(void *) == 8 ? 112u : 88u),
               "DOKAN_OPTIONS size");
_Static_assert(DOKAN_OPTIONS_V3_0_SIZE == sizeof(DOKAN_OPTIONS),
               "DOKAN_OPTIONS_V3_0_SIZE");
_Static_assert(offsetof(DOKAN_OPTIONS, StructSize) == 0u,
               "DOKAN_OPTIONS.StructSize offset");
_Static_assert(offsetof(DOKAN_OPTIONS, Version) == 4u,
               "DOKAN_OPTIONS.Version offset");
_Static_assert(sizeof(((DOKAN_OPTIONS *)0)->Version) == 4u,
               "DOKAN_OPTIONS.Version size");
_Static_assert(offsetof(DOKAN_OPTIONS, Options) == 8u,
               "DOKAN_OPTIONS.Options offset");
_Static_assert(offsetof(DOKAN_OPTIONS, GlobalContext) == 16u,
               "DOKAN_OPTIONS.GlobalContext offset");
_Static_assert(offsetof(DOKAN_OPTIONS, RequestedFeatures) == 24u,
               "DOKAN_OPTIONS.RequestedFeatures offset");
_Static_assert(offsetof(DOKAN_OPTIONS, RequiredFeatures) == 32u,
               "DOKAN_OPTIONS.RequiredFeatures offset");
_Static_assert(offsetof(DOKAN_OPTIONS, Timeout) == 40u,
               "DOKAN_OPTIONS.Timeout offset");
_Static_assert(offsetof(DOKAN_OPTIONS, AllocationUnitSize) == 44u,
               "DOKAN_OPTIONS.AllocationUnitSize offset");
_Static_assert(offsetof(DOKAN_OPTIONS, SectorSize) == 48u,
               "DOKAN_OPTIONS.SectorSize offset");
_Static_assert(offsetof(DOKAN_OPTIONS, VolumeSecurityDescriptorLength) == 52u,
               "DOKAN_OPTIONS.VolumeSecurityDescriptorLength offset");
_Static_assert(offsetof(DOKAN_OPTIONS, LogLevel) == 56u,
               "DOKAN_OPTIONS.LogLevel offset");
_Static_assert(offsetof(DOKAN_OPTIONS, SingleThread) == 60u,
               "DOKAN_OPTIONS.SingleThread offset");
_Static_assert(offsetof(DOKAN_OPTIONS, Reserved0) == 61u,
               "DOKAN_OPTIONS.Reserved0 offset");
_Static_assert(sizeof(((DOKAN_OPTIONS *)0)->Reserved0) == 3u,
               "DOKAN_OPTIONS.Reserved0 size");
_Static_assert(offsetof(DOKAN_OPTIONS, MountPoint) == 64u,
               "DOKAN_OPTIONS.MountPoint offset");
_Static_assert(offsetof(DOKAN_OPTIONS, UNCName) == 64u + sizeof(void *),
               "DOKAN_OPTIONS.UNCName offset");
_Static_assert(offsetof(DOKAN_OPTIONS, VolumeSecurityDescriptor) ==
                   64u + 2u * sizeof(void *),
               "DOKAN_OPTIONS.VolumeSecurityDescriptor offset");
_Static_assert(offsetof(DOKAN_OPTIONS, LogCallback) ==
                   64u + 3u * sizeof(void *),
               "DOKAN_OPTIONS.LogCallback offset");
_Static_assert(offsetof(DOKAN_OPTIONS, LogContext) == 64u + 4u * sizeof(void *),
               "DOKAN_OPTIONS.LogContext offset");
_Static_assert(offsetof(DOKAN_OPTIONS, ReservedPtr) ==
                   64u + 5u * sizeof(void *),
               "DOKAN_OPTIONS.ReservedPtr offset");
_Static_assert(offsetof(DOKAN_OPTIONS, ReservedPtr) + sizeof(PVOID) ==
                   sizeof(DOKAN_OPTIONS),
               "DOKAN_OPTIONS zero tail padding");
_Static_assert(_Generic(((DOKAN_OPTIONS *)0)->VolumeSecurityDescriptor,
                       const VOID *: 1,
                       default: 0) == 1,
               "DOKAN_OPTIONS.VolumeSecurityDescriptor must be const VOID *");

// DOKAN_FILE_INFO flags and layout (56 B on Win32, 64 B on x64/ARM64, 0
// implicit padding even under ambient pack(1)).
_Static_assert(DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED == (1u << 0),
               "DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED");
_Static_assert(DOKAN_FILE_INFO_FLAG_CHILD_PROBE == (1u << 1),
               "DOKAN_FILE_INFO_FLAG_CHILD_PROBE");
_Static_assert(DOKAN_FILE_INFO_FLAG_NESTED == (1u << 2),
               "DOKAN_FILE_INFO_FLAG_NESTED");
_Static_assert(DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE == (1u << 3),
               "DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE");
_Static_assert((DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED +
                DOKAN_FILE_INFO_FLAG_CHILD_PROBE + DOKAN_FILE_INFO_FLAG_NESTED +
                DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE) ==
                   (DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED |
                    DOKAN_FILE_INFO_FLAG_CHILD_PROBE |
                    DOKAN_FILE_INFO_FLAG_NESTED |
                    DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE),
               "DOKAN_FILE_INFO_FLAG_* bits must be distinct (sum == OR)");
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
_Static_assert(sizeof(DOKAN_FILE_INFO) == (sizeof(void *) == 8 ? 64u : 56u),
               "DOKAN_FILE_INFO size");
_Static_assert(sizeof(DOKAN_FILE_INFO) == 48u + 2u * sizeof(PVOID),
               "DOKAN_FILE_INFO scalar + even pointer size");
_Static_assert((sizeof(DOKAN_FILE_INFO) & 7u) == 0u,
               "DOKAN_FILE_INFO size must be a multiple of 8");
_Static_assert(DOKAN_FILE_INFO_V3_0_SIZE == sizeof(DOKAN_FILE_INFO),
               "DOKAN_FILE_INFO_V3_0_SIZE");
_Static_assert(offsetof(DOKAN_FILE_INFO, StructSize) == 0u,
               "DOKAN_FILE_INFO.StructSize offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, Flags) == 4u,
               "DOKAN_FILE_INFO.Flags offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, Context) == 8u,
               "DOKAN_FILE_INFO.Context offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, DokanContext) == 16u,
               "DOKAN_FILE_INFO.DokanContext offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, FcbId) == 24u,
               "DOKAN_FILE_INFO.FcbId offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, ProcessId) == 32u,
               "DOKAN_FILE_INFO.ProcessId offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, LockKey) == 36u,
               "DOKAN_FILE_INFO.LockKey offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, IsDirectory) == 40u,
               "DOKAN_FILE_INFO.IsDirectory offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, DeletePending) == 41u,
               "DOKAN_FILE_INFO.DeletePending offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, PagingIo) == 42u,
               "DOKAN_FILE_INFO.PagingIo offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, SynchronousIo) == 43u,
               "DOKAN_FILE_INFO.SynchronousIo offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, Nocache) == 44u,
               "DOKAN_FILE_INFO.Nocache offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, WriteToEndOfFile) == 45u,
               "DOKAN_FILE_INFO.WriteToEndOfFile offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, CaseSensitive) == 46u,
               "DOKAN_FILE_INFO.CaseSensitive offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, Reserved0) == 47u,
               "DOKAN_FILE_INFO.Reserved0 offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, DokanOptions) == 48u,
               "DOKAN_FILE_INFO.DokanOptions offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, ReservedPtr) == 48u + sizeof(void *),
               "DOKAN_FILE_INFO.ReservedPtr offset");
_Static_assert(offsetof(DOKAN_FILE_INFO, ReservedPtr) + sizeof(PVOID) ==
                   sizeof(DOKAN_FILE_INFO),
               "DOKAN_FILE_INFO zero tail padding");
_Static_assert(_Generic(((DOKAN_FILE_INFO *)0)->StructSize,
                       ULONG: 1,
                       default: 0) == 1,
               "DOKAN_FILE_INFO.StructSize must be ULONG");
_Static_assert(_Generic(((DOKAN_FILE_INFO *)0)->Flags, ULONG: 1, default: 0) ==
                   1,
               "DOKAN_FILE_INFO.Flags must be ULONG");
_Static_assert(_Generic(((DOKAN_FILE_INFO *)0)->FcbId,
                       ULONG64: 1,
                       default: 0) == 1,
               "DOKAN_FILE_INFO.FcbId must be ULONG64");
_Static_assert(_Generic(((DOKAN_FILE_INFO *)0)->LockKey,
                       ULONG: 1,
                       default: 0) == 1,
               "DOKAN_FILE_INFO.LockKey must be ULONG");
_Static_assert(_Generic(((DOKAN_FILE_INFO *)0)->Reserved0,
                       UCHAR: 1,
                       default: 0) == 1,
               "DOKAN_FILE_INFO.Reserved0 must be UCHAR");
_Static_assert(_Generic(((DOKAN_FILE_INFO *)0)->DokanOptions,
                       const DOKAN_OPTIONS *: 1,
                       default: 0) == 1,
               "DOKAN_FILE_INFO.DokanOptions must be const DOKAN_OPTIONS *");
_Static_assert(_Generic(((DOKAN_FILE_INFO *)0)->ReservedPtr,
                       PVOID: 1,
                       default: 0) == 1,
               "DOKAN_FILE_INFO.ReservedPtr must be PVOID");

// Metadata struct layouts (0 implicit padding even under ambient pack(1)) and
// unified NTSTATUS fill-callback signatures.
_Static_assert(DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS == (1u << 0),
               "DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS");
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

_Static_assert(sizeof(DOKAN_BASIC_INFORMATION) == 40u,
               "DOKAN_BASIC_INFORMATION size");
_Static_assert((sizeof(DOKAN_BASIC_INFORMATION) & 7u) == 0u,
               "DOKAN_BASIC_INFORMATION size must be a multiple of 8");
_Static_assert(DOKAN_BASIC_INFORMATION_V3_0_SIZE ==
                   sizeof(DOKAN_BASIC_INFORMATION),
               "DOKAN_BASIC_INFORMATION_V3_0_SIZE");
_Static_assert(offsetof(DOKAN_BASIC_INFORMATION, StructSize) == 0u,
               "DOKAN_BASIC_INFORMATION.StructSize offset");
_Static_assert(offsetof(DOKAN_BASIC_INFORMATION, FileAttributes) == 4u,
               "DOKAN_BASIC_INFORMATION.FileAttributes offset");
_Static_assert(offsetof(DOKAN_BASIC_INFORMATION, CreationTime) == 8u,
               "DOKAN_BASIC_INFORMATION.CreationTime offset");
_Static_assert(offsetof(DOKAN_BASIC_INFORMATION, LastAccessTime) == 16u,
               "DOKAN_BASIC_INFORMATION.LastAccessTime offset");
_Static_assert(offsetof(DOKAN_BASIC_INFORMATION, LastWriteTime) == 24u,
               "DOKAN_BASIC_INFORMATION.LastWriteTime offset");
_Static_assert(offsetof(DOKAN_BASIC_INFORMATION, ChangeTime) == 32u,
               "DOKAN_BASIC_INFORMATION.ChangeTime offset");
_Static_assert(offsetof(DOKAN_BASIC_INFORMATION, ChangeTime) +
                       sizeof(LARGE_INTEGER) ==
                   sizeof(DOKAN_BASIC_INFORMATION),
               "DOKAN_BASIC_INFORMATION zero tail padding");
_Static_assert(_Generic(((DOKAN_BASIC_INFORMATION *)0)->StructSize,
                       ULONG: 1,
                       default: 0) == 1,
               "DOKAN_BASIC_INFORMATION.StructSize must be ULONG");
_Static_assert(_Generic(((DOKAN_BASIC_INFORMATION *)0)->FileAttributes,
                       ULONG: 1,
                       default: 0) == 1,
               "DOKAN_BASIC_INFORMATION.FileAttributes must be ULONG");

_Static_assert(sizeof(DOKAN_FILE_INFORMATION) == 80u,
               "DOKAN_FILE_INFORMATION size");
_Static_assert((sizeof(DOKAN_FILE_INFORMATION) & 7u) == 0u,
               "DOKAN_FILE_INFORMATION size must be a multiple of 8");
_Static_assert(DOKAN_FILE_INFORMATION_V3_0_SIZE ==
                   sizeof(DOKAN_FILE_INFORMATION),
               "DOKAN_FILE_INFORMATION_V3_0_SIZE");
_Static_assert(offsetof(DOKAN_FILE_INFORMATION, StructSize) == 0u,
               "DOKAN_FILE_INFORMATION.StructSize offset");
_Static_assert(offsetof(DOKAN_FILE_INFORMATION, Flags) == 4u,
               "DOKAN_FILE_INFORMATION.Flags offset");
_Static_assert(offsetof(DOKAN_FILE_INFORMATION, FileAttributes) == 8u,
               "DOKAN_FILE_INFORMATION.FileAttributes offset");
_Static_assert(offsetof(DOKAN_FILE_INFORMATION, NumberOfLinks) == 12u,
               "DOKAN_FILE_INFORMATION.NumberOfLinks offset");
_Static_assert(offsetof(DOKAN_FILE_INFORMATION, CreationTime) == 16u,
               "DOKAN_FILE_INFORMATION.CreationTime offset");
_Static_assert(offsetof(DOKAN_FILE_INFORMATION, LastAccessTime) == 24u,
               "DOKAN_FILE_INFORMATION.LastAccessTime offset");
_Static_assert(offsetof(DOKAN_FILE_INFORMATION, LastWriteTime) == 32u,
               "DOKAN_FILE_INFORMATION.LastWriteTime offset");
_Static_assert(offsetof(DOKAN_FILE_INFORMATION, ChangeTime) == 40u,
               "DOKAN_FILE_INFORMATION.ChangeTime offset");
_Static_assert(offsetof(DOKAN_FILE_INFORMATION, AllocationSize) == 48u,
               "DOKAN_FILE_INFORMATION.AllocationSize offset");
_Static_assert(offsetof(DOKAN_FILE_INFORMATION, EndOfFile) == 56u,
               "DOKAN_FILE_INFORMATION.EndOfFile offset");
_Static_assert(offsetof(DOKAN_FILE_INFORMATION, FileIndex) == 64u,
               "DOKAN_FILE_INFORMATION.FileIndex offset");
_Static_assert(offsetof(DOKAN_FILE_INFORMATION, ReparseTag) == 72u,
               "DOKAN_FILE_INFORMATION.ReparseTag offset");
_Static_assert(offsetof(DOKAN_FILE_INFORMATION, EffectiveAccess) == 76u,
               "DOKAN_FILE_INFORMATION.EffectiveAccess offset");
_Static_assert(offsetof(DOKAN_FILE_INFORMATION, EffectiveAccess) +
                       sizeof(ACCESS_MASK) ==
                   sizeof(DOKAN_FILE_INFORMATION),
               "DOKAN_FILE_INFORMATION zero tail padding");
_Static_assert(_Generic(((DOKAN_FILE_INFORMATION *)0)->StructSize,
                       ULONG: 1,
                       default: 0) == 1,
               "DOKAN_FILE_INFORMATION.StructSize must be ULONG");
_Static_assert(_Generic(((DOKAN_FILE_INFORMATION *)0)->Flags,
                       ULONG: 1,
                       default: 0) == 1,
               "DOKAN_FILE_INFORMATION.Flags must be ULONG");
_Static_assert(_Generic(((DOKAN_FILE_INFORMATION *)0)->EffectiveAccess,
                       ACCESS_MASK: 1,
                       default: 0) == 1,
               "DOKAN_FILE_INFORMATION.EffectiveAccess must be ACCESS_MASK");

_Static_assert(sizeof(DOKAN_FIND_DATA) == (sizeof(void *) == 8 ? 88u : 80u),
               "DOKAN_FIND_DATA size");
_Static_assert(sizeof(DOKAN_FIND_DATA) == 72u + 2u * sizeof(PVOID),
               "DOKAN_FIND_DATA scalar + even pointer size");
_Static_assert((sizeof(DOKAN_FIND_DATA) & 7u) == 0u,
               "DOKAN_FIND_DATA size must be a multiple of 8");
_Static_assert(DOKAN_FIND_DATA_V3_0_SIZE == sizeof(DOKAN_FIND_DATA),
               "DOKAN_FIND_DATA_V3_0_SIZE");
_Static_assert(offsetof(DOKAN_FIND_DATA, StructSize) == 0u,
               "DOKAN_FIND_DATA.StructSize offset");
_Static_assert(offsetof(DOKAN_FIND_DATA, Flags) == 4u,
               "DOKAN_FIND_DATA.Flags offset");
_Static_assert(offsetof(DOKAN_FIND_DATA, FileAttributes) == 8u,
               "DOKAN_FIND_DATA.FileAttributes offset");
_Static_assert(offsetof(DOKAN_FIND_DATA, ReparseTag) == 12u,
               "DOKAN_FIND_DATA.ReparseTag offset");
_Static_assert(offsetof(DOKAN_FIND_DATA, CreationTime) == 16u,
               "DOKAN_FIND_DATA.CreationTime offset");
_Static_assert(offsetof(DOKAN_FIND_DATA, LastAccessTime) == 24u,
               "DOKAN_FIND_DATA.LastAccessTime offset");
_Static_assert(offsetof(DOKAN_FIND_DATA, LastWriteTime) == 32u,
               "DOKAN_FIND_DATA.LastWriteTime offset");
_Static_assert(offsetof(DOKAN_FIND_DATA, ChangeTime) == 40u,
               "DOKAN_FIND_DATA.ChangeTime offset");
_Static_assert(offsetof(DOKAN_FIND_DATA, AllocationSize) == 48u,
               "DOKAN_FIND_DATA.AllocationSize offset");
_Static_assert(offsetof(DOKAN_FIND_DATA, EndOfFile) == 56u,
               "DOKAN_FIND_DATA.EndOfFile offset");
_Static_assert(offsetof(DOKAN_FIND_DATA, FileIndex) == 64u,
               "DOKAN_FIND_DATA.FileIndex offset");
_Static_assert(offsetof(DOKAN_FIND_DATA, FileName) == 72u,
               "DOKAN_FIND_DATA.FileName offset");
_Static_assert(offsetof(DOKAN_FIND_DATA, ReservedPtr) == 72u + sizeof(void *),
               "DOKAN_FIND_DATA.ReservedPtr offset");
_Static_assert(offsetof(DOKAN_FIND_DATA, ReservedPtr) + sizeof(PVOID) ==
                   sizeof(DOKAN_FIND_DATA),
               "DOKAN_FIND_DATA zero tail padding");
_Static_assert(_Generic(((DOKAN_FIND_DATA *)0)->StructSize,
                       ULONG: 1,
                       default: 0) == 1,
               "DOKAN_FIND_DATA.StructSize must be ULONG");
_Static_assert(_Generic(((DOKAN_FIND_DATA *)0)->Flags, ULONG: 1, default: 0) ==
                   1,
               "DOKAN_FIND_DATA.Flags must be ULONG");
_Static_assert(_Generic(((DOKAN_FIND_DATA *)0)->FileName,
                       LPCWSTR: 1,
                       default: 0) == 1,
               "DOKAN_FIND_DATA.FileName must be LPCWSTR");
_Static_assert(_Generic(((DOKAN_FIND_DATA *)0)->ReservedPtr,
                       PVOID: 1,
                       default: 0) == 1,
               "DOKAN_FIND_DATA.ReservedPtr must be PVOID");

_Static_assert(sizeof(DOKAN_STREAM_DATA) == (sizeof(void *) == 8 ? 40u : 32u),
               "DOKAN_STREAM_DATA size");
_Static_assert(sizeof(DOKAN_STREAM_DATA) == 24u + 2u * sizeof(PVOID),
               "DOKAN_STREAM_DATA scalar + even pointer size");
_Static_assert((sizeof(DOKAN_STREAM_DATA) & 7u) == 0u,
               "DOKAN_STREAM_DATA size must be a multiple of 8");
_Static_assert(DOKAN_STREAM_DATA_V3_0_SIZE == sizeof(DOKAN_STREAM_DATA),
               "DOKAN_STREAM_DATA_V3_0_SIZE");
_Static_assert(offsetof(DOKAN_STREAM_DATA, StructSize) == 0u,
               "DOKAN_STREAM_DATA.StructSize offset");
_Static_assert(offsetof(DOKAN_STREAM_DATA, Flags) == 4u,
               "DOKAN_STREAM_DATA.Flags offset");
_Static_assert(offsetof(DOKAN_STREAM_DATA, StreamSize) == 8u,
               "DOKAN_STREAM_DATA.StreamSize offset");
_Static_assert(offsetof(DOKAN_STREAM_DATA, StreamAllocationSize) == 16u,
               "DOKAN_STREAM_DATA.StreamAllocationSize offset");
_Static_assert(offsetof(DOKAN_STREAM_DATA, StreamName) == 24u,
               "DOKAN_STREAM_DATA.StreamName offset");
_Static_assert(offsetof(DOKAN_STREAM_DATA, ReservedPtr) == 24u + sizeof(void *),
               "DOKAN_STREAM_DATA.ReservedPtr offset");
_Static_assert(offsetof(DOKAN_STREAM_DATA, ReservedPtr) + sizeof(PVOID) ==
                   sizeof(DOKAN_STREAM_DATA),
               "DOKAN_STREAM_DATA zero tail padding");
_Static_assert(_Generic(((DOKAN_STREAM_DATA *)0)->StructSize,
                       ULONG: 1,
                       default: 0) == 1,
               "DOKAN_STREAM_DATA.StructSize must be ULONG");
_Static_assert(_Generic(((DOKAN_STREAM_DATA *)0)->Flags,
                       ULONG: 1,
                       default: 0) == 1,
               "DOKAN_STREAM_DATA.Flags must be ULONG");
_Static_assert(_Generic(((DOKAN_STREAM_DATA *)0)->StreamName,
                       LPCWSTR: 1,
                       default: 0) == 1,
               "DOKAN_STREAM_DATA.StreamName must be LPCWSTR");
_Static_assert(_Generic(((DOKAN_STREAM_DATA *)0)->ReservedPtr,
                       PVOID: 1,
                       default: 0) == 1,
               "DOKAN_STREAM_DATA.ReservedPtr must be PVOID");

_Static_assert(_Generic((PFillFindData)0,
                       NTSTATUS(__stdcall *)(const DOKAN_FIND_DATA *,
                                             const DOKAN_FILE_INFO *): 1,
                       default: 0) == 1,
               "PFillFindData signature");
_Static_assert(_Generic((PFillFindStreamData)0,
                       NTSTATUS(__stdcall *)(const DOKAN_STREAM_DATA *,
                                             const DOKAN_FILE_INFO *): 1,
                       default: 0) == 1,
               "PFillFindStreamData signature");
_Static_assert(_Generic(((DOKAN_OPERATIONS *)0)->FindStreams,
                       NTSTATUS(__stdcall *)(LPCWSTR, PFillFindStreamData,
                                             const DOKAN_FILE_INFO *): 1,
                       default: 0) == 1,
               "DOKAN_OPERATIONS.FindStreams signature");

// Fixed non-extensible NT-mirror security structs and transitive constness.
_Static_assert(sizeof(DOKAN_UNICODE_STRING) == (sizeof(void *) == 8 ? 16u : 8u),
               "DOKAN_UNICODE_STRING size");
_Static_assert(_Generic(((DOKAN_UNICODE_STRING *)0)->Buffer,
                       PCWSTR: 1,
                       default: 0) == 1,
               "DOKAN_UNICODE_STRING.Buffer must be PCWSTR");
_Static_assert(sizeof(DOKAN_ACCESS_STATE) == (sizeof(void *) == 8 ? 64u : 40u),
               "DOKAN_ACCESS_STATE size");
_Static_assert(_Generic(((DOKAN_ACCESS_STATE *)0)->SecurityDescriptor,
                       const VOID *: 1,
                       default: 0) == 1,
               "DOKAN_ACCESS_STATE.SecurityDescriptor must be const VOID *");
_Static_assert(sizeof(DOKAN_IO_SECURITY_CONTEXT) ==
                   (sizeof(void *) == 8 ? 72u : 44u),
               "DOKAN_IO_SECURITY_CONTEXT size");

// DOKAN_CREATE_PARAMS layout (48 B on Win32, 56 B on x64/ARM64, 0 padding).
_Static_assert(DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED == (1u << 0),
               "DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED");
_Static_assert(sizeof(DOKAN_CREATE_PARAMS) == (sizeof(void *) == 8 ? 56u : 48u),
               "DOKAN_CREATE_PARAMS size");
_Static_assert(DOKAN_CREATE_PARAMS_V3_0_SIZE == sizeof(DOKAN_CREATE_PARAMS),
               "DOKAN_CREATE_PARAMS_V3_0_SIZE");
_Static_assert(offsetof(DOKAN_CREATE_PARAMS, StructSize) == 0u,
               "DOKAN_CREATE_PARAMS.StructSize offset");
_Static_assert(offsetof(DOKAN_CREATE_PARAMS, Flags) == 4u,
               "DOKAN_CREATE_PARAMS.Flags offset");
_Static_assert(offsetof(DOKAN_CREATE_PARAMS, DesiredAccess) == 8u,
               "DOKAN_CREATE_PARAMS.DesiredAccess offset");
_Static_assert(offsetof(DOKAN_CREATE_PARAMS, FileAttributes) == 12u,
               "DOKAN_CREATE_PARAMS.FileAttributes offset");
_Static_assert(offsetof(DOKAN_CREATE_PARAMS, ShareAccess) == 16u,
               "DOKAN_CREATE_PARAMS.ShareAccess offset");
_Static_assert(offsetof(DOKAN_CREATE_PARAMS, CreateDisposition) == 20u,
               "DOKAN_CREATE_PARAMS.CreateDisposition offset");
_Static_assert(offsetof(DOKAN_CREATE_PARAMS, CreateOptions) == 24u,
               "DOKAN_CREATE_PARAMS.CreateOptions offset");
_Static_assert(offsetof(DOKAN_CREATE_PARAMS, SdAssignStatus) == 28u,
               "DOKAN_CREATE_PARAMS.SdAssignStatus offset");
_Static_assert(offsetof(DOKAN_CREATE_PARAMS, AllocationSize) == 32u,
               "DOKAN_CREATE_PARAMS.AllocationSize offset");
_Static_assert(offsetof(DOKAN_CREATE_PARAMS, SecurityContext) == 40u,
               "DOKAN_CREATE_PARAMS.SecurityContext offset");
_Static_assert(offsetof(DOKAN_CREATE_PARAMS, ReservedPtr) ==
                   40u + sizeof(void *),
               "DOKAN_CREATE_PARAMS.ReservedPtr offset");
_Static_assert(offsetof(DOKAN_CREATE_PARAMS, ReservedPtr) + sizeof(PVOID) ==
                   sizeof(DOKAN_CREATE_PARAMS),
               "DOKAN_CREATE_PARAMS zero tail padding");
_Static_assert(_Generic(((DOKAN_CREATE_PARAMS *)0)->SdAssignStatus,
                       NTSTATUS: 1,
                       default: 0) == 1,
               "DOKAN_CREATE_PARAMS.SdAssignStatus must be NTSTATUS");
_Static_assert(_Generic(((DOKAN_CREATE_PARAMS *)0)->AllocationSize,
                       LARGE_INTEGER: 1,
                       default: 0) == 1,
               "DOKAN_CREATE_PARAMS.AllocationSize must be LARGE_INTEGER");
_Static_assert(_Generic(((DOKAN_CREATE_PARAMS *)0)->SecurityContext,
                       const DOKAN_IO_SECURITY_CONTEXT *: 1,
                       default: 0) == 1,
               "DOKAN_CREATE_PARAMS.SecurityContext must be const pointer");
_Static_assert(_Generic(((DOKAN_CREATE_PARAMS *)0)->ReservedPtr,
                       PVOID: 1,
                       default: 0) == 1,
               "DOKAN_CREATE_PARAMS.ReservedPtr must be PVOID");

// DOKAN_CREATE_RESULT layout (32 B on Win32/x64/ARM64, 0 padding).
_Static_assert(DOKAN_CREATE_RESULT_HAS_INFORMATION == (1u << 0),
               "DOKAN_CREATE_RESULT_HAS_INFORMATION");
_Static_assert(DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS == (1u << 1),
               "DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS");
_Static_assert(DOKAN_CREATE_RESULT_HAS_SIZES == (1u << 2),
               "DOKAN_CREATE_RESULT_HAS_SIZES");
_Static_assert(sizeof(DOKAN_CREATE_RESULT) == 32u, "DOKAN_CREATE_RESULT size");
_Static_assert(DOKAN_CREATE_RESULT_V3_0_SIZE == sizeof(DOKAN_CREATE_RESULT),
               "DOKAN_CREATE_RESULT_V3_0_SIZE");
_Static_assert(offsetof(DOKAN_CREATE_RESULT, StructSize) == 0u,
               "DOKAN_CREATE_RESULT.StructSize offset");
_Static_assert(offsetof(DOKAN_CREATE_RESULT, Flags) == 4u,
               "DOKAN_CREATE_RESULT.Flags offset");
_Static_assert(offsetof(DOKAN_CREATE_RESULT, Information) == 8u,
               "DOKAN_CREATE_RESULT.Information offset");
_Static_assert(offsetof(DOKAN_CREATE_RESULT, GrantedAccess) == 12u,
               "DOKAN_CREATE_RESULT.GrantedAccess offset");
_Static_assert(offsetof(DOKAN_CREATE_RESULT, EndOfFile) == 16u,
               "DOKAN_CREATE_RESULT.EndOfFile offset");
_Static_assert(offsetof(DOKAN_CREATE_RESULT, AllocationSize) == 24u,
               "DOKAN_CREATE_RESULT.AllocationSize offset");
_Static_assert(offsetof(DOKAN_CREATE_RESULT, AllocationSize) +
                       sizeof(LARGE_INTEGER) ==
                   sizeof(DOKAN_CREATE_RESULT),
               "DOKAN_CREATE_RESULT zero tail padding");
_Static_assert(_Generic(((DOKAN_CREATE_RESULT *)0)->GrantedAccess,
                       ACCESS_MASK: 1,
                       default: 0) == 1,
               "DOKAN_CREATE_RESULT.GrantedAccess must be ACCESS_MASK");

// DOKAN_WRITE_RESULT layout (40 B on Win32/x64/ARM64, 0 padding).
_Static_assert(DOKAN_WRITE_RESULT_HAS_END_OFFSET == (1u << 0),
               "DOKAN_WRITE_RESULT_HAS_END_OFFSET");
_Static_assert(DOKAN_WRITE_RESULT_HAS_SIZES == (1u << 1),
               "DOKAN_WRITE_RESULT_HAS_SIZES");
_Static_assert(DOKAN_WRITE_RESULT_GROWTH_KNOWN == (1u << 2),
               "DOKAN_WRITE_RESULT_GROWTH_KNOWN");
_Static_assert(DOKAN_WRITE_RESULT_EOF_EXTENDED == (1u << 3),
               "DOKAN_WRITE_RESULT_EOF_EXTENDED");
_Static_assert(sizeof(DOKAN_WRITE_RESULT) == 40u, "DOKAN_WRITE_RESULT size");
_Static_assert(DOKAN_WRITE_RESULT_V3_0_SIZE == sizeof(DOKAN_WRITE_RESULT),
               "DOKAN_WRITE_RESULT_V3_0_SIZE");
_Static_assert(offsetof(DOKAN_WRITE_RESULT, StructSize) == 0u,
               "DOKAN_WRITE_RESULT.StructSize offset");
_Static_assert(offsetof(DOKAN_WRITE_RESULT, Flags) == 4u,
               "DOKAN_WRITE_RESULT.Flags offset");
_Static_assert(offsetof(DOKAN_WRITE_RESULT, BytesWritten) == 8u,
               "DOKAN_WRITE_RESULT.BytesWritten offset");
_Static_assert(offsetof(DOKAN_WRITE_RESULT, Reserved0) == 12u,
               "DOKAN_WRITE_RESULT.Reserved0 offset");
_Static_assert(offsetof(DOKAN_WRITE_RESULT, EndOffset) == 16u,
               "DOKAN_WRITE_RESULT.EndOffset offset");
_Static_assert(offsetof(DOKAN_WRITE_RESULT, EndOfFile) == 24u,
               "DOKAN_WRITE_RESULT.EndOfFile offset");
_Static_assert(offsetof(DOKAN_WRITE_RESULT, AllocationSize) == 32u,
               "DOKAN_WRITE_RESULT.AllocationSize offset");
_Static_assert(offsetof(DOKAN_WRITE_RESULT, AllocationSize) +
                       sizeof(LARGE_INTEGER) ==
                   sizeof(DOKAN_WRITE_RESULT),
               "DOKAN_WRITE_RESULT zero tail padding");
_Static_assert(_Generic(((DOKAN_WRITE_RESULT *)0)->BytesWritten,
                       ULONG: 1,
                       default: 0) == 1,
               "DOKAN_WRITE_RESULT.BytesWritten must be ULONG");
_Static_assert(_Generic(((DOKAN_WRITE_RESULT *)0)->EndOffset,
                       LARGE_INTEGER: 1,
                       default: 0) == 1,
               "DOKAN_WRITE_RESULT.EndOffset must be LARGE_INTEGER");

// DOKAN_MUTATION_RESULT layout (32 B on Win32/x64/ARM64, 0 padding).
_Static_assert(DOKAN_MUTATION_RESULT_HAS_SIZES == (1u << 0),
               "DOKAN_MUTATION_RESULT_HAS_SIZES");
_Static_assert(DOKAN_CLEANUP_OUTCOME_UNKNOWN == 0u,
               "DOKAN_CLEANUP_OUTCOME_UNKNOWN");
_Static_assert(DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING == 1u,
               "DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING");
_Static_assert(DOKAN_CLEANUP_OUTCOME_DECLINED == 2u,
               "DOKAN_CLEANUP_OUTCOME_DECLINED");
_Static_assert(DOKAN_CLEANUP_OUTCOME_REMOVED == 3u,
               "DOKAN_CLEANUP_OUTCOME_REMOVED");
_Static_assert(sizeof(DOKAN_MUTATION_RESULT) == 32u,
               "DOKAN_MUTATION_RESULT size");
_Static_assert(DOKAN_MUTATION_RESULT_V3_0_SIZE == sizeof(DOKAN_MUTATION_RESULT),
               "DOKAN_MUTATION_RESULT_V3_0_SIZE");
_Static_assert(offsetof(DOKAN_MUTATION_RESULT, StructSize) == 0u,
               "DOKAN_MUTATION_RESULT.StructSize offset");
_Static_assert(offsetof(DOKAN_MUTATION_RESULT, Flags) == 4u,
               "DOKAN_MUTATION_RESULT.Flags offset");
_Static_assert(offsetof(DOKAN_MUTATION_RESULT, Outcome) == 8u,
               "DOKAN_MUTATION_RESULT.Outcome offset");
_Static_assert(offsetof(DOKAN_MUTATION_RESULT, NotifyFilter) == 12u,
               "DOKAN_MUTATION_RESULT.NotifyFilter offset");
_Static_assert(offsetof(DOKAN_MUTATION_RESULT, EndOfFile) == 16u,
               "DOKAN_MUTATION_RESULT.EndOfFile offset");
_Static_assert(offsetof(DOKAN_MUTATION_RESULT, AllocationSize) == 24u,
               "DOKAN_MUTATION_RESULT.AllocationSize offset");
_Static_assert(offsetof(DOKAN_MUTATION_RESULT, AllocationSize) +
                       sizeof(LARGE_INTEGER) ==
                   sizeof(DOKAN_MUTATION_RESULT),
               "DOKAN_MUTATION_RESULT zero tail padding");
_Static_assert(_Generic(((DOKAN_MUTATION_RESULT *)0)->Outcome,
                       ULONG: 1,
                       default: 0) == 1,
               "DOKAN_MUTATION_RESULT.Outcome must be ULONG");
_Static_assert(_Generic(((DOKAN_MUTATION_RESULT *)0)->NotifyFilter,
                       ULONG: 1,
                       default: 0) == 1,
               "DOKAN_MUTATION_RESULT.NotifyFilter must be ULONG");

_Static_assert(
    _Generic(((DOKAN_OPERATIONS *)0)->ZwCreateFile,
            NTSTATUS(__stdcall *)(LPCWSTR, const DOKAN_CREATE_PARAMS *,
                                  DOKAN_CREATE_RESULT *, DOKAN_FILE_INFO *): 1,
            default: 0) == 1,
    "DOKAN_OPERATIONS.ZwCreateFile signature");
_Static_assert(_Generic(((DOKAN_OPERATIONS *)0)->Cleanup,
                       VOID(__stdcall *)(LPCWSTR, DOKAN_MUTATION_RESULT *,
                                         const DOKAN_FILE_INFO *): 1,
                       default: 0) == 1,
               "DOKAN_OPERATIONS.Cleanup signature");
_Static_assert(_Generic(((DOKAN_OPERATIONS *)0)->CloseFile,
                       VOID(__stdcall *)(LPCWSTR, const DOKAN_FILE_INFO *): 1,
                       default: 0) == 1,
               "DOKAN_OPERATIONS.CloseFile signature");
_Static_assert(_Generic(((DOKAN_OPERATIONS *)0)->WriteFile,
                       NTSTATUS(__stdcall *)(LPCWSTR, LPCVOID, DWORD, LONGLONG,
                                             DOKAN_WRITE_RESULT *,
                                             const DOKAN_FILE_INFO *): 1,
                       default: 0) == 1,
               "DOKAN_OPERATIONS.WriteFile signature");
_Static_assert(_Generic(((DOKAN_OPERATIONS *)0)->SetAllocationSize,
                       NTSTATUS(__stdcall *)(LPCWSTR, LONGLONG,
                                             DOKAN_MUTATION_RESULT *,
                                             const DOKAN_FILE_INFO *): 1,
                       default: 0) == 1,
               "DOKAN_OPERATIONS.SetAllocationSize signature");
_Static_assert(_Generic(((DOKAN_OPERATIONS *)0)->GetFileSecurity,
                       NTSTATUS(__stdcall *)(LPCWSTR, SECURITY_INFORMATION,
                                             PSECURITY_DESCRIPTOR, ULONG,
                                             PULONG,
                                             const DOKAN_FILE_INFO *): 1,
                       default: 0) == 1,
               "DOKAN_OPERATIONS.GetFileSecurity signature");
_Static_assert(_Generic(((DOKAN_OPERATIONS *)0)->SetFileSecurity,
                       NTSTATUS(__stdcall *)(LPCWSTR, SECURITY_INFORMATION,
                                             const VOID *, ULONG,
                                             const DOKAN_FILE_INFO *): 1,
                       default: 0) == 1,
               "DOKAN_OPERATIONS.SetFileSecurity signature");

// DOKAN_VOLUME_INFORMATION layout (56 B on Win32, 64 B on x64/ARM64, 0 tail
// padding) and DOKAN_LOCK_* / LockFile / UnlockFile / GetVolumeInformation.
#if defined(SL_FAIL_IMMEDIATELY) || defined(SL_EXCLUSIVE_LOCK)
#error "dokan/dokan.h must not leak WDK SL_* lock flags"
#endif
_Static_assert(DOKAN_VOLUME_INFO_HAS_CREATION_TIME == (1u << 0),
               "DOKAN_VOLUME_INFO_HAS_CREATION_TIME");
_Static_assert(DOKAN_LOCK_EXCLUSIVE == (1u << 0), "DOKAN_LOCK_EXCLUSIVE");
_Static_assert(DOKAN_LOCK_FAIL_IMMEDIATELY == (1u << 1),
               "DOKAN_LOCK_FAIL_IMMEDIATELY");
_Static_assert(sizeof(DOKAN_VOLUME_INFORMATION) ==
                   (sizeof(void *) == 8 ? 64u : 56u),
               "DOKAN_VOLUME_INFORMATION size");
_Static_assert(DOKAN_VOLUME_INFORMATION_V3_0_SIZE ==
                   sizeof(DOKAN_VOLUME_INFORMATION),
               "DOKAN_VOLUME_INFORMATION_V3_0_SIZE");
_Static_assert(offsetof(DOKAN_VOLUME_INFORMATION, StructSize) == 0u,
               "DOKAN_VOLUME_INFORMATION.StructSize offset");
_Static_assert(offsetof(DOKAN_VOLUME_INFORMATION, Flags) == 4u,
               "DOKAN_VOLUME_INFORMATION.Flags offset");
_Static_assert(offsetof(DOKAN_VOLUME_INFORMATION, VolumeSerialNumber) == 8u,
               "DOKAN_VOLUME_INFORMATION.VolumeSerialNumber offset");
_Static_assert(offsetof(DOKAN_VOLUME_INFORMATION, VolumeCreationTime) == 16u,
               "DOKAN_VOLUME_INFORMATION.VolumeCreationTime offset");
_Static_assert(offsetof(DOKAN_VOLUME_INFORMATION, MaximumComponentLength) ==
                   24u,
               "DOKAN_VOLUME_INFORMATION.MaximumComponentLength offset");
_Static_assert(offsetof(DOKAN_VOLUME_INFORMATION, FileSystemFlags) == 28u,
               "DOKAN_VOLUME_INFORMATION.FileSystemFlags offset");
_Static_assert(offsetof(DOKAN_VOLUME_INFORMATION, VolumeNameSize) == 32u,
               "DOKAN_VOLUME_INFORMATION.VolumeNameSize offset");
_Static_assert(offsetof(DOKAN_VOLUME_INFORMATION, FileSystemNameSize) == 36u,
               "DOKAN_VOLUME_INFORMATION.FileSystemNameSize offset");
_Static_assert(offsetof(DOKAN_VOLUME_INFORMATION, SupportsObjects) == 40u,
               "DOKAN_VOLUME_INFORMATION.SupportsObjects offset");
_Static_assert(offsetof(DOKAN_VOLUME_INFORMATION, Reserved0) == 41u,
               "DOKAN_VOLUME_INFORMATION.Reserved0 offset");
_Static_assert(sizeof(((DOKAN_VOLUME_INFORMATION *)0)->Reserved0) == 7u,
               "DOKAN_VOLUME_INFORMATION.Reserved0 size");
_Static_assert(offsetof(DOKAN_VOLUME_INFORMATION, VolumeNameBuffer) == 48u,
               "DOKAN_VOLUME_INFORMATION.VolumeNameBuffer offset");
_Static_assert(offsetof(DOKAN_VOLUME_INFORMATION, FileSystemNameBuffer) ==
                   48u + sizeof(void *),
               "DOKAN_VOLUME_INFORMATION.FileSystemNameBuffer offset");
_Static_assert(offsetof(DOKAN_VOLUME_INFORMATION, FileSystemNameBuffer) +
                       sizeof(LPWSTR) ==
                   sizeof(DOKAN_VOLUME_INFORMATION),
               "DOKAN_VOLUME_INFORMATION zero tail padding");
_Static_assert(_Generic(((DOKAN_VOLUME_INFORMATION *)0)->VolumeSerialNumber,
                       ULONG64: 1,
                       default: 0) == 1,
               "DOKAN_VOLUME_INFORMATION.VolumeSerialNumber must be ULONG64");
_Static_assert(
    _Generic(((DOKAN_VOLUME_INFORMATION *)0)->VolumeCreationTime,
            LARGE_INTEGER: 1,
            default: 0) == 1,
    "DOKAN_VOLUME_INFORMATION.VolumeCreationTime must be LARGE_INTEGER");
_Static_assert(_Generic(((DOKAN_VOLUME_INFORMATION *)0)->SupportsObjects,
                       BOOLEAN: 1,
                       default: 0) == 1,
               "DOKAN_VOLUME_INFORMATION.SupportsObjects must be BOOLEAN");
_Static_assert(_Generic(((DOKAN_VOLUME_INFORMATION *)0)->VolumeNameBuffer,
                       LPWSTR: 1,
                       default: 0) == 1,
               "DOKAN_VOLUME_INFORMATION.VolumeNameBuffer must be LPWSTR");
_Static_assert(_Generic(((DOKAN_VOLUME_INFORMATION *)0)->FileSystemNameBuffer,
                       LPWSTR: 1,
                       default: 0) == 1,
               "DOKAN_VOLUME_INFORMATION.FileSystemNameBuffer must be LPWSTR");
_Static_assert(_Generic((PDOKAN_VOLUME_INFORMATION)0,
                       DOKAN_VOLUME_INFORMATION *: 1,
                       default: 0) == 1,
               "PDOKAN_VOLUME_INFORMATION must be DOKAN_VOLUME_INFORMATION *");
_Static_assert(_Generic(((DOKAN_OPERATIONS *)0)->LockFile,
                       NTSTATUS(__stdcall *)(LPCWSTR, ULONGLONG, ULONGLONG,
                                             ULONG, ULONG,
                                             const DOKAN_FILE_INFO *): 1,
                       default: 0) == 1,
               "DOKAN_OPERATIONS.LockFile signature");
_Static_assert(_Generic(((DOKAN_OPERATIONS *)0)->UnlockFile,
                       NTSTATUS(__stdcall *)(LPCWSTR, ULONGLONG, ULONGLONG,
                                             ULONG, const DOKAN_FILE_INFO *): 1,
                       default: 0) == 1,
               "DOKAN_OPERATIONS.UnlockFile signature");
_Static_assert(_Generic(((DOKAN_OPERATIONS *)0)->GetVolumeInformation,
                       NTSTATUS(__stdcall *)(DOKAN_VOLUME_INFORMATION *,
                                             const DOKAN_FILE_INFO *): 1,
                       default: 0) == 1,
               "DOKAN_OPERATIONS.GetVolumeInformation signature");

// DOKAN_OPERATIONS layout (104 B on Win32, 200 B on x64/ARM64, 0 tail padding).
_Static_assert(sizeof(DOKAN_OPERATIONS) == (sizeof(void *) == 8 ? 200u : 104u),
               "DOKAN_OPERATIONS size");
_Static_assert(DOKAN_OPERATIONS_V3_0_SIZE == sizeof(DOKAN_OPERATIONS),
               "DOKAN_OPERATIONS_V3_0_SIZE");
_Static_assert(offsetof(DOKAN_OPERATIONS, StructSize) == 0u,
               "DOKAN_OPERATIONS.StructSize offset");
_Static_assert(offsetof(DOKAN_OPERATIONS, Reserved0) == 4u,
               "DOKAN_OPERATIONS.Reserved0 offset");
_Static_assert(offsetof(DOKAN_OPERATIONS, ZwCreateFile) == 8u,
               "DOKAN_OPERATIONS.ZwCreateFile offset");
_Static_assert(offsetof(DOKAN_OPERATIONS, FindStreams) ==
                   8u + 23u * sizeof(void *),
               "DOKAN_OPERATIONS.FindStreams offset");
_Static_assert(offsetof(DOKAN_OPERATIONS, FindStreams) + sizeof(void *) ==
                   sizeof(DOKAN_OPERATIONS),
               "DOKAN_OPERATIONS zero tail padding");

_Static_assert(_Generic(&DokanMain,
                       int(__stdcall *)(const DOKAN_OPTIONS *,
                                        const DOKAN_OPERATIONS *): 1,
                       default: 0) == 1,
               "DokanMain signature");
_Static_assert(_Generic(&DokanCreateFileSystem,
                       int(__stdcall *)(const DOKAN_OPTIONS *,
                                        const DOKAN_OPERATIONS *,
                                        DOKAN_HANDLE *): 1,
                       default: 0) == 1,
               "DokanCreateFileSystem signature");
_Static_assert(_Generic(&DokanGetActiveFeatures,
                       BOOL(__stdcall *)(DOKAN_HANDLE, PULONG64): 1,
                       default: 0) == 1,
               "DokanGetActiveFeatures signature");

// File system type constants and DOKAN_MOUNT_POINT_INFO arena layout (40 B on
// Win32, 56 B on x64/ARM64, 0 implicit padding even under ambient pack(1)).
_Static_assert(DOKAN_DISK_FILE_SYSTEM == 0u, "DOKAN_DISK_FILE_SYSTEM");
_Static_assert(DOKAN_NETWORK_FILE_SYSTEM == 1u, "DOKAN_NETWORK_FILE_SYSTEM");
#if DOKAN_DISK_FILE_SYSTEM != 0u || DOKAN_NETWORK_FILE_SYSTEM != 1u
#error "DOKAN_*_FILE_SYSTEM macros must evaluate cleanly in #if expressions"
#endif
_Static_assert(sizeof(DOKAN_MOUNT_POINT_INFO) ==
                   (sizeof(void *) == 8 ? 56u : 40u),
               "DOKAN_MOUNT_POINT_INFO size");
_Static_assert(DOKAN_MOUNT_POINT_INFO_V3_0_SIZE ==
                   sizeof(DOKAN_MOUNT_POINT_INFO),
               "DOKAN_MOUNT_POINT_INFO_V3_0_SIZE");
_Static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, StructSize) == 0u,
               "DOKAN_MOUNT_POINT_INFO.StructSize offset");
_Static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, NextEntryOffset) == 4u,
               "DOKAN_MOUNT_POINT_INFO.NextEntryOffset offset");
_Static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, Type) == 8u,
               "DOKAN_MOUNT_POINT_INFO.Type offset");
_Static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, SessionId) == 12u,
               "DOKAN_MOUNT_POINT_INFO.SessionId offset");
_Static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, MountOptions) == 16u,
               "DOKAN_MOUNT_POINT_INFO.MountOptions offset");
_Static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, MountPoint) == 24u,
               "DOKAN_MOUNT_POINT_INFO.MountPoint offset");
_Static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, UNCName) ==
                   24u + sizeof(void *),
               "DOKAN_MOUNT_POINT_INFO.UNCName offset");
_Static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, DeviceName) ==
                   24u + 2u * sizeof(void *),
               "DOKAN_MOUNT_POINT_INFO.DeviceName offset");
_Static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, ReservedPtr) ==
                   24u + 3u * sizeof(void *),
               "DOKAN_MOUNT_POINT_INFO.ReservedPtr offset");
_Static_assert(offsetof(DOKAN_MOUNT_POINT_INFO, ReservedPtr) + sizeof(PVOID) ==
                   sizeof(DOKAN_MOUNT_POINT_INFO),
               "DOKAN_MOUNT_POINT_INFO zero tail padding");
_Static_assert(_Generic(((DOKAN_MOUNT_POINT_INFO *)0)->MountPoint,
                       LPCWSTR: 1,
                       default: 0) == 1,
               "DOKAN_MOUNT_POINT_INFO.MountPoint must be LPCWSTR");
_Static_assert(_Generic(((DOKAN_MOUNT_POINT_INFO *)0)->UNCName,
                       LPCWSTR: 1,
                       default: 0) == 1,
               "DOKAN_MOUNT_POINT_INFO.UNCName must be LPCWSTR");
_Static_assert(_Generic(((DOKAN_MOUNT_POINT_INFO *)0)->DeviceName,
                       LPCWSTR: 1,
                       default: 0) == 1,
               "DOKAN_MOUNT_POINT_INFO.DeviceName must be LPCWSTR");
_Static_assert(_Generic(((DOKAN_MOUNT_POINT_INFO *)0)->ReservedPtr,
                       PVOID: 1,
                       default: 0) == 1,
               "DOKAN_MOUNT_POINT_INFO.ReservedPtr must be PVOID");
_Static_assert(_Generic((PDOKAN_MOUNT_POINT_INFO)0,
                       DOKAN_MOUNT_POINT_INFO *: 1,
                       default: 0) == 1,
               "PDOKAN_MOUNT_POINT_INFO must be DOKAN_MOUNT_POINT_INFO *");
_Static_assert(
    _Generic((PCDOKAN_MOUNT_POINT_INFO)0,
            const DOKAN_MOUNT_POINT_INFO *: 1,
            default: 0) == 1,
    "PCDOKAN_MOUNT_POINT_INFO must be const DOKAN_MOUNT_POINT_INFO *");
// Unevaluated declaration; DOKAN_NEXT_MOUNT_POINT_INFO requires non-NULL.
extern const DOKAN_MOUNT_POINT_INFO *dokan_header_check_mp_entry;
_Static_assert(
    _Generic(DOKAN_NEXT_MOUNT_POINT_INFO(dokan_header_check_mp_entry),
            const DOKAN_MOUNT_POINT_INFO *: 1,
            default: 0) == 1,
    "DOKAN_NEXT_MOUNT_POINT_INFO must yield const DOKAN_MOUNT_POINT_INFO *");
_Static_assert(_Generic(&DokanGetMountPointList,
                       const DOKAN_MOUNT_POINT_INFO *(__stdcall *)(BOOL,
                                                                   PULONG): 1,
                       default: 0) == 1,
               "DokanGetMountPointList signature");
_Static_assert(_Generic(&DokanReleaseMountPointList,
                       VOID(__stdcall *)(const DOKAN_MOUNT_POINT_INFO *): 1,
                       default: 0) == 1,
               "DokanReleaseMountPointList signature");

// Published IRP timeout constants (exercised against the driver in
// cancel_test.cpp).
_Static_assert(DOKAN_IRP_TIMEOUT_DEFAULT_MS == 15000u,
               "DOKAN_IRP_TIMEOUT_DEFAULT_MS");
_Static_assert(DOKAN_IRP_TIMEOUT_MIN_MS == 15000u, "DOKAN_IRP_TIMEOUT_MIN_MS");
_Static_assert(DOKAN_IRP_TIMEOUT_MAX_MS == 300000u, "DOKAN_IRP_TIMEOUT_MAX_MS");

// Additive NT create-information and create-option constants match WDK values.
_Static_assert(FILE_SUPERSEDED == 0x00000000, "FILE_SUPERSEDED");
_Static_assert(FILE_OPENED == 0x00000001, "FILE_OPENED");
_Static_assert(FILE_CREATED == 0x00000002, "FILE_CREATED");
_Static_assert(FILE_OVERWRITTEN == 0x00000003, "FILE_OVERWRITTEN");
_Static_assert(FILE_EXISTS == 0x00000004, "FILE_EXISTS");
_Static_assert(FILE_DOES_NOT_EXIST == 0x00000005, "FILE_DOES_NOT_EXIST");
_Static_assert(FILE_COMPLETE_IF_OPLOCKED == 0x00000100,
               "FILE_COMPLETE_IF_OPLOCKED");
_Static_assert(FILE_OPEN_FOR_BACKUP_INTENT == 0x00004000,
               "FILE_OPEN_FOR_BACKUP_INTENT");
_Static_assert(FILE_NO_COMPRESSION == 0x00008000, "FILE_NO_COMPRESSION");
_Static_assert(FILE_OPEN_REQUIRING_OPLOCK == 0x00010000,
               "FILE_OPEN_REQUIRING_OPLOCK");
_Static_assert(FILE_DISALLOW_EXCLUSIVE == 0x00020000,
               "FILE_DISALLOW_EXCLUSIVE");
_Static_assert(FILE_SESSION_AWARE == 0x00040000, "FILE_SESSION_AWARE");
_Static_assert(FILE_RESERVE_OPFILTER == 0x00100000, "FILE_RESERVE_OPFILTER");
_Static_assert(FILE_OPEN_REPARSE_POINT == 0x00200000,
               "FILE_OPEN_REPARSE_POINT");
_Static_assert(FILE_OPEN_NO_RECALL == 0x00400000, "FILE_OPEN_NO_RECALL");
_Static_assert(FILE_OPEN_FOR_FREE_SPACE_QUERY == 0x00800000,
               "FILE_OPEN_FOR_FREE_SPACE_QUERY");
_Static_assert(FILE_SUPPORTS_POSIX_UNLINK_RENAME == 0x00000400,
               "FILE_SUPPORTS_POSIX_UNLINK_RENAME");

// All public structs keep natural /Zp8 alignment even under ambient pack(1).
_Static_assert(_Alignof(DOKAN_UNICODE_STRING) == sizeof(void *),
               "DOKAN_UNICODE_STRING alignment");
_Static_assert(_Alignof(DOKAN_ACCESS_STATE) == sizeof(void *),
               "DOKAN_ACCESS_STATE alignment");
_Static_assert(_Alignof(DOKAN_IO_SECURITY_CONTEXT) == sizeof(void *),
               "DOKAN_IO_SECURITY_CONTEXT alignment");
_Static_assert(_Alignof(DOKAN_CREATE_PARAMS) == 8,
               "DOKAN_CREATE_PARAMS alignment");
_Static_assert(_Alignof(DOKAN_CREATE_RESULT) == 8,
               "DOKAN_CREATE_RESULT alignment");
_Static_assert(_Alignof(DOKAN_WRITE_RESULT) == 8,
               "DOKAN_WRITE_RESULT alignment");
_Static_assert(_Alignof(DOKAN_MUTATION_RESULT) == 8,
               "DOKAN_MUTATION_RESULT alignment");
_Static_assert(_Alignof(DOKAN_VOLUME_INFORMATION) == 8,
               "DOKAN_VOLUME_INFORMATION alignment");
_Static_assert(_Alignof(DOKAN_MOUNT_POINT_INFO) == 8,
               "DOKAN_MOUNT_POINT_INFO alignment");
_Static_assert(_Alignof(DOKAN_BASIC_INFORMATION) == 8,
               "DOKAN_BASIC_INFORMATION alignment");
_Static_assert(_Alignof(DOKAN_OPTIONS) == 8, "DOKAN_OPTIONS alignment");
_Static_assert(_Alignof(DOKAN_FILE_INFO) == 8, "DOKAN_FILE_INFO alignment");
_Static_assert(_Alignof(DOKAN_FILE_INFORMATION) == 8,
               "DOKAN_FILE_INFORMATION alignment");
_Static_assert(_Alignof(DOKAN_FIND_DATA) == 8, "DOKAN_FIND_DATA alignment");
_Static_assert(_Alignof(DOKAN_STREAM_DATA) == 8, "DOKAN_STREAM_DATA alignment");
_Static_assert(_Alignof(DOKAN_OPERATIONS) == sizeof(void *),
               "DOKAN_OPERATIONS alignment");

typedef int dokan_header_check_c11_nonempty_t;
