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

// Published IRP timeout constants (exercised against the driver in
// cancel_test.cpp).
_Static_assert(DOKAN_IRP_TIMEOUT_DEFAULT_MS == 15000u,
               "DOKAN_IRP_TIMEOUT_DEFAULT_MS");
_Static_assert(DOKAN_IRP_TIMEOUT_MIN_MS == 15000u, "DOKAN_IRP_TIMEOUT_MIN_MS");
_Static_assert(DOKAN_IRP_TIMEOUT_MAX_MS == 300000u, "DOKAN_IRP_TIMEOUT_MAX_MS");

// Additive NT create-option constants match WDK values.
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

// All public structs keep natural /Zp8 alignment even under ambient pack(1).
_Static_assert(_Alignof(DOKAN_UNICODE_STRING) == sizeof(void *),
               "DOKAN_UNICODE_STRING alignment");
_Static_assert(_Alignof(DOKAN_ACCESS_STATE) == sizeof(void *),
               "DOKAN_ACCESS_STATE alignment");
_Static_assert(_Alignof(DOKAN_IO_SECURITY_CONTEXT) == sizeof(void *),
               "DOKAN_IO_SECURITY_CONTEXT alignment");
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
