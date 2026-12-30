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
FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU Lesser General Public License along
with this program. If not, see <http://www.gnu.org/licenses/>.
*/

// Layer 2 compile-time ABI invariants for sys/public.h.
// Compiled in both kernel-mode (sys/sys.vcxproj: x64, ARM64) and user-mode
// (dokan/dokan.vcxproj: Win32, x64, ARM64) targets under C11 (stdc11).

#ifdef _KERNEL_MODE
#include <ntifs.h>
#else
#include <windows.h>
#include <winioctl.h>
#ifndef _WINTERNL_
typedef LONG NTSTATUS;
#endif
#endif

#include <stddef.h>

// Include under 1-byte ambient packing to verify sys/public.h enforces its own
// explicit #pragma pack(push, 8) / #pragma pack(pop) on every wire struct.
#pragma pack(push, 1)
#include "public.h"
#pragma pack(pop)
#include "core/create_rules.h"
#include "core/fileinfo_rules.h"
#include "core/irp_math.h"
#include "core/wire_validate.h"

#define DOKAN_STATIC_ASSERT(expr, msg) _Static_assert((expr), msg)
#define DOKAN_CTL_FUNCTION(code) (((ULONG)(code) >> 2) & 0xFFFu)

// Wire struct sizes, alignments, and field offsets across Win32, x64, and
// ARM64 (zero implicit padding on frozen v3 wire structures).
DOKAN_STATIC_ASSERT(DOKAN_EVENT_INFO_HEADER_SIZE == 128u,
                    "DOKAN_EVENT_INFO_HEADER_SIZE changed");
DOKAN_STATIC_ASSERT((DOKAN_EVENT_INFO_HEADER_SIZE % 64u) == 0u,
                    "DOKAN_EVENT_INFO_HEADER_SIZE must be 64-byte aligned");
DOKAN_STATIC_ASSERT(sizeof(EVENT_INFORMATION) == 136,
                    "EVENT_INFORMATION size changed");
DOKAN_STATIC_ASSERT(_Alignof(EVENT_INFORMATION) == 8,
                    "EVENT_INFORMATION alignment changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Length) == 0,
                    "EVENT_INFORMATION.Length offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Flags) == 4,
                    "EVENT_INFORMATION.Flags offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, SerialNumber) == 8,
                    "EVENT_INFORMATION.SerialNumber offset changed");
DOKAN_STATIC_ASSERT(sizeof(((EVENT_INFORMATION *)0)->SerialNumber) == 8,
                    "EVENT_INFORMATION.SerialNumber must be 64-bit");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Status) == 16,
                    "EVENT_INFORMATION.Status offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, BufferLength) == 20,
                    "EVENT_INFORMATION.BufferLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, PullEventTimeoutMs) == 24,
                    "EVENT_INFORMATION.PullEventTimeoutMs offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Reserved0) == 28,
                    "EVENT_INFORMATION.Reserved0 offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation) == 32,
                    "EVENT_INFORMATION.Operation offset changed");
DOKAN_STATIC_ASSERT(sizeof(((EVENT_INFORMATION *)0)->Operation) == 32,
                    "EVENT_INFORMATION.Operation size changed");
DOKAN_STATIC_ASSERT(sizeof(((EVENT_INFORMATION *)0)->Operation.Reserved) == 32,
                    "EVENT_INFORMATION.Operation.Reserved size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Reserved) == 32,
                    "EVENT_INFORMATION.Operation.Reserved offset changed");

// EVENT_INFORMATION.Operation.Create (32 bytes, 0 implicit padding).
DOKAN_STATIC_ASSERT(sizeof(((EVENT_INFORMATION *)0)->Operation.Create) == 32,
                    "EVENT_INFORMATION.Operation.Create size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Create.Flags) == 32,
                    "EVENT_INFORMATION.Operation.Create.Flags drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Create.Information) ==
                        36,
                    "EVENT_INFORMATION.Operation.Create.Information drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION,
                             Operation.Create.GrantedAccess) == 40,
                    "EVENT_INFORMATION.Operation.Create.GrantedAccess drift");
DOKAN_STATIC_ASSERT(
    sizeof(((EVENT_INFORMATION *)0)->Operation.Create.GrantedAccess) == 4,
    "EVENT_INFORMATION.Operation.Create.GrantedAccess must be 32-bit");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Create.Reserved0) ==
                        44,
                    "EVENT_INFORMATION.Operation.Create.Reserved0 drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Create.EndOfFile) ==
                        48,
                    "EVENT_INFORMATION.Operation.Create.EndOfFile drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION,
                             Operation.Create.AllocationSize) == 56,
                    "EVENT_INFORMATION.Operation.Create.AllocationSize drift");

// EVENT_INFORMATION.Operation.Read (8 bytes, 0 implicit padding).
DOKAN_STATIC_ASSERT(sizeof(((EVENT_INFORMATION *)0)->Operation.Read) == 8,
                    "EVENT_INFORMATION.Operation.Read size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Read.Flags) == 32,
                    "EVENT_INFORMATION.Operation.Read.Flags drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Read.DirectLength) ==
                        36,
                    "EVENT_INFORMATION.Operation.Read.DirectLength drift");

// EVENT_INFORMATION.Operation.Write (32 bytes, 0 implicit padding).
DOKAN_STATIC_ASSERT(sizeof(((EVENT_INFORMATION *)0)->Operation.Write) == 32,
                    "EVENT_INFORMATION.Operation.Write size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Write.BytesWritten) ==
                        32,
                    "EVENT_INFORMATION.Operation.Write.BytesWritten drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Write.Flags) == 36,
                    "EVENT_INFORMATION.Operation.Write.Flags drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Write.EndOffset) ==
                        40,
                    "EVENT_INFORMATION.Operation.Write.EndOffset drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Write.EndOfFile) ==
                        48,
                    "EVENT_INFORMATION.Operation.Write.EndOfFile drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION,
                             Operation.Write.AllocationSize) == 56,
                    "EVENT_INFORMATION.Operation.Write.AllocationSize drift");

// EVENT_INFORMATION.Operation.SetFile (32 bytes, 0 implicit padding).
DOKAN_STATIC_ASSERT(sizeof(((EVENT_INFORMATION *)0)->Operation.SetFile) == 32,
                    "EVENT_INFORMATION.Operation.SetFile size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.SetFile.Flags) == 32,
                    "EVENT_INFORMATION.Operation.SetFile.Flags drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.SetFile.Outcome) ==
                        36,
                    "EVENT_INFORMATION.Operation.SetFile.Outcome drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION,
                             Operation.SetFile.NotifyFilter) == 40,
                    "EVENT_INFORMATION.Operation.SetFile.NotifyFilter drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.SetFile.Reserved0) ==
                        44,
                    "EVENT_INFORMATION.Operation.SetFile.Reserved0 drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.SetFile.EndOfFile) ==
                        48,
                    "EVENT_INFORMATION.Operation.SetFile.EndOfFile drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION,
                             Operation.SetFile.AllocationSize) == 56,
                    "EVENT_INFORMATION.Operation.SetFile.AllocationSize drift");

// EVENT_INFORMATION.Operation.Cleanup (8 bytes, 0 implicit padding).
DOKAN_STATIC_ASSERT(sizeof(((EVENT_INFORMATION *)0)->Operation.Cleanup) == 8,
                    "EVENT_INFORMATION.Operation.Cleanup size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Cleanup.Flags) == 32,
                    "EVENT_INFORMATION.Operation.Cleanup.Flags drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Cleanup.Outcome) ==
                        36,
                    "EVENT_INFORMATION.Operation.Cleanup.Outcome drift");

// EVENT_INFORMATION.Operation.Security (8 bytes, 0 implicit padding).
DOKAN_STATIC_ASSERT(sizeof(((EVENT_INFORMATION *)0)->Operation.Security) == 8,
                    "EVENT_INFORMATION.Operation.Security size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION,
                             Operation.Security.LengthNeeded) == 32,
                    "EVENT_INFORMATION.Operation.Security.LengthNeeded drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Security.Reserved0) ==
                        36,
                    "EVENT_INFORMATION.Operation.Security.Reserved0 drift");

// EVENT_INFORMATION.Operation.Directory (8 bytes, 0 implicit padding).
DOKAN_STATIC_ASSERT(sizeof(((EVENT_INFORMATION *)0)->Operation.Directory) == 8,
                    "EVENT_INFORMATION.Operation.Directory size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.Directory.Index) ==
                        32,
                    "EVENT_INFORMATION.Operation.Directory.Index drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION,
                             Operation.Directory.Reserved0) == 36,
                    "EVENT_INFORMATION.Operation.Directory.Reserved0 drift");

// EVENT_INFORMATION.Operation.ResetTimeout (8 bytes, 0 implicit padding).
DOKAN_STATIC_ASSERT(sizeof(((EVENT_INFORMATION *)0)->Operation.ResetTimeout) ==
                        8,
                    "EVENT_INFORMATION.Operation.ResetTimeout size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION,
                             Operation.ResetTimeout.Timeout) == 32,
                    "EVENT_INFORMATION.Operation.ResetTimeout.Timeout drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION,
                             Operation.ResetTimeout.Reserved0) == 36,
                    "EVENT_INFORMATION.Operation.ResetTimeout.Reserved0 drift");

// EVENT_INFORMATION.Operation.AccessToken (8 bytes, 0 implicit padding).
DOKAN_STATIC_ASSERT(sizeof(((EVENT_INFORMATION *)0)->Operation.AccessToken) ==
                        8,
                    "EVENT_INFORMATION.Operation.AccessToken size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Operation.AccessToken.Handle) ==
                        32,
                    "EVENT_INFORMATION.Operation.AccessToken.Handle drift");
DOKAN_STATIC_ASSERT(
    sizeof(((EVENT_INFORMATION *)0)->Operation.AccessToken.Handle) == 8,
    "EVENT_INFORMATION.Operation.AccessToken.Handle must be 64-bit");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Context) == 64,
                    "EVENT_INFORMATION.Context offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, MetadataOffset) == 72,
                    "EVENT_INFORMATION.MetadataOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, MetadataBytes) == 76,
                    "EVENT_INFORMATION.MetadataBytes offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Reserved) == 80,
                    "EVENT_INFORMATION.Reserved offset changed");
DOKAN_STATIC_ASSERT(sizeof(((EVENT_INFORMATION *)0)->Reserved) == 48,
                    "EVENT_INFORMATION.Reserved size changed");
DOKAN_STATIC_ASSERT(sizeof(((EVENT_INFORMATION *)0)->Reserved) ==
                        DOKAN_CORE_EVENT_INFO_RESERVED_COUNT * sizeof(uint64_t),
                    "DOKAN_CORE_EVENT_INFO_RESERVED_COUNT drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Buffer) == 128,
                    "EVENT_INFORMATION.Buffer offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_INFORMATION, Buffer) ==
                        DOKAN_EVENT_INFO_HEADER_SIZE,
                    "EVENT_INFORMATION.Buffer must match header size");
DOKAN_STATIC_ASSERT(DOKAN_EVENT_INFO_NONBLOCKING == 1u,
                    "DOKAN_EVENT_INFO_NONBLOCKING value drift");
DOKAN_STATIC_ASSERT(DOKAN_EVENT_INFO_VALID_FLAGS ==
                        DOKAN_EVENT_INFO_NONBLOCKING,
                    "DOKAN_EVENT_INFO_VALID_FLAGS value drift");

DOKAN_STATIC_ASSERT(DOKAN_EVENT_CONTEXT_V3_0_SIZE == 128u,
                    "DOKAN_EVENT_CONTEXT_V3_0_SIZE changed");
DOKAN_STATIC_ASSERT(sizeof(EVENT_CONTEXT) == DOKAN_EVENT_CONTEXT_V3_0_SIZE,
                    "EVENT_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(EVENT_CONTEXT) == 8,
                    "EVENT_CONTEXT alignment changed");
DOKAN_STATIC_ASSERT((sizeof(EVENT_CONTEXT) % 64u) == 0u,
                    "EVENT_CONTEXT size must be 64-byte aligned");
DOKAN_STATIC_ASSERT((EVENT_CONTEXT_MAX_SIZE % 8u) == 0u,
                    "EVENT_CONTEXT_MAX_SIZE must be 8-byte aligned");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, Length) == 0,
                    "EVENT_CONTEXT.Length offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, MountId) == 4,
                    "EVENT_CONTEXT.MountId offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, SerialNumber) == 8,
                    "EVENT_CONTEXT.SerialNumber offset changed");
DOKAN_STATIC_ASSERT(sizeof(((EVENT_CONTEXT *)0)->SerialNumber) == 8,
                    "EVENT_CONTEXT.SerialNumber must be 64-bit");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, ProcessId) == 16,
                    "EVENT_CONTEXT.ProcessId offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, MajorFunction) == 20,
                    "EVENT_CONTEXT.MajorFunction offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, MinorFunction) == 21,
                    "EVENT_CONTEXT.MinorFunction offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, HeaderSize) == 22,
                    "EVENT_CONTEXT.HeaderSize offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, Flags) == 24,
                    "EVENT_CONTEXT.Flags offset changed");
DOKAN_STATIC_ASSERT(sizeof(((EVENT_CONTEXT *)0)->Flags) == 1,
                    "EVENT_CONTEXT.Flags must be 8-bit");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, Reserved0) == 25,
                    "EVENT_CONTEXT.Reserved0 offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, EventFlags) == 26,
                    "EVENT_CONTEXT.EventFlags offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, FileFlags) == 28,
                    "EVENT_CONTEXT.FileFlags offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, Context) == 32,
                    "EVENT_CONTEXT.Context offset changed");
DOKAN_STATIC_ASSERT((offsetof(EVENT_CONTEXT, Context) % 8u) == 0u,
                    "EVENT_CONTEXT.Context must be 8-byte aligned");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, Operation) == 40,
                    "EVENT_CONTEXT.Operation offset changed");
DOKAN_STATIC_ASSERT((offsetof(EVENT_CONTEXT, Operation) % 8u) == 0u,
                    "EVENT_CONTEXT.Operation must be 8-byte aligned");
DOKAN_STATIC_ASSERT(sizeof(((EVENT_CONTEXT *)0)->Operation) == 88,
                    "EVENT_CONTEXT.Operation size changed");
DOKAN_STATIC_ASSERT((offsetof(EVENT_CONTEXT, Operation.Read.ByteOffset) % 8u) ==
                        0u,
                    "EVENT_CONTEXT.Operation.Read.ByteOffset must be 8-byte "
                    "aligned");
DOKAN_STATIC_ASSERT(
    (offsetof(EVENT_CONTEXT, Operation.Write.ByteOffset) % 8u) == 0u,
    "EVENT_CONTEXT.Operation.Write.ByteOffset must be 8-byte aligned");
DOKAN_STATIC_ASSERT(
    (offsetof(EVENT_CONTEXT, Operation.Lock.ByteOffset) % 8u) == 0u,
    "EVENT_CONTEXT.Operation.Lock.ByteOffset must be 8-byte aligned");
DOKAN_STATIC_ASSERT(
    (offsetof(EVENT_CONTEXT, Operation.Lock.Length) % 8u) == 0u,
    "EVENT_CONTEXT.Operation.Lock.Length must be 8-byte aligned");
DOKAN_STATIC_ASSERT((offsetof(EVENT_CONTEXT, Operation.Create.FcbId) % 8u) ==
                        0u,
                    "EVENT_CONTEXT.Operation.Create.FcbId must be 8-byte "
                    "aligned");
DOKAN_STATIC_ASSERT(
    (offsetof(EVENT_CONTEXT, Operation.Create.AllocationSize) % 8u) == 0u,
    "EVENT_CONTEXT.Operation.Create.AllocationSize must be 8-byte aligned");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, Operation.Log) == 40,
                    "EVENT_CONTEXT.Operation.Log offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, Operation.Staged) == 40,
                    "EVENT_CONTEXT.Operation.Staged offset changed");

// Closed 5-bit EVENT_CONTEXT.FileFlags wire mask and create flag constants.
DOKAN_STATIC_ASSERT(DOKAN_DELETE_ON_CLOSE == 16u,
                    "DOKAN_DELETE_ON_CLOSE value drift");
DOKAN_STATIC_ASSERT(DOKAN_PAGING_IO == 32u, "DOKAN_PAGING_IO value drift");
DOKAN_STATIC_ASSERT(DOKAN_SYNCHRONOUS_IO == 64u,
                    "DOKAN_SYNCHRONOUS_IO value drift");
DOKAN_STATIC_ASSERT(DOKAN_WRITE_TO_END_OF_FILE == 128u,
                    "DOKAN_WRITE_TO_END_OF_FILE value drift");
DOKAN_STATIC_ASSERT(DOKAN_NOCACHE == 256u, "DOKAN_NOCACHE value drift");
DOKAN_STATIC_ASSERT(DOKAN_EVENT_FILE_FLAGS_MASK == 0x1F0u,
                    "DOKAN_EVENT_FILE_FLAGS_MASK value drift");
DOKAN_STATIC_ASSERT((DOKAN_DELETE_ON_CLOSE + DOKAN_PAGING_IO +
                     DOKAN_SYNCHRONOUS_IO + DOKAN_WRITE_TO_END_OF_FILE +
                     DOKAN_NOCACHE) == DOKAN_EVENT_FILE_FLAGS_MASK,
                    "DOKAN_EVENT_FILE_FLAGS_MASK bits overlap");
DOKAN_STATIC_ASSERT(DOKAN_CREATE_REPLY_DIRECTORY == 1u,
                    "DOKAN_CREATE_REPLY_DIRECTORY value drift");
DOKAN_STATIC_ASSERT(DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS == 2u,
                    "DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS value drift");
DOKAN_STATIC_ASSERT(DOKAN_CREATE_REPLY_HAS_SIZES == 4u,
                    "DOKAN_CREATE_REPLY_HAS_SIZES value drift");
DOKAN_STATIC_ASSERT(DOKAN_CREATE_REPLY_VALID_FLAGS == 7u,
                    "DOKAN_CREATE_REPLY_VALID_FLAGS value drift");
DOKAN_STATIC_ASSERT((DOKAN_CREATE_REPLY_DIRECTORY +
                     DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS +
                     DOKAN_CREATE_REPLY_HAS_SIZES) ==
                        DOKAN_CREATE_REPLY_VALID_FLAGS,
                    "DOKAN_CREATE_REPLY_VALID_FLAGS bits overlap");

DOKAN_STATIC_ASSERT(DOKAN_WRITE_REPLY_HAS_END_OFFSET == 1u,
                    "DOKAN_WRITE_REPLY_HAS_END_OFFSET value drift");
DOKAN_STATIC_ASSERT(DOKAN_WRITE_REPLY_HAS_SIZES == 2u,
                    "DOKAN_WRITE_REPLY_HAS_SIZES value drift");
DOKAN_STATIC_ASSERT(DOKAN_WRITE_REPLY_GROWTH_KNOWN == 4u,
                    "DOKAN_WRITE_REPLY_GROWTH_KNOWN value drift");
DOKAN_STATIC_ASSERT(DOKAN_WRITE_REPLY_EOF_EXTENDED == 8u,
                    "DOKAN_WRITE_REPLY_EOF_EXTENDED value drift");
DOKAN_STATIC_ASSERT(DOKAN_WRITE_REPLY_VALID_FLAGS == 0xFu,
                    "DOKAN_WRITE_REPLY_VALID_FLAGS value drift");
DOKAN_STATIC_ASSERT((DOKAN_WRITE_REPLY_HAS_END_OFFSET +
                     DOKAN_WRITE_REPLY_HAS_SIZES +
                     DOKAN_WRITE_REPLY_GROWTH_KNOWN +
                     DOKAN_WRITE_REPLY_EOF_EXTENDED) ==
                        DOKAN_WRITE_REPLY_VALID_FLAGS,
                    "DOKAN_WRITE_REPLY_VALID_FLAGS bits overlap");
DOKAN_STATIC_ASSERT(DOKAN_CORE_WRITE_REPLY_HAS_END_OFFSET ==
                        DOKAN_WRITE_REPLY_HAS_END_OFFSET,
                    "DOKAN_CORE_WRITE_REPLY_HAS_END_OFFSET drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_WRITE_REPLY_HAS_SIZES ==
                        DOKAN_WRITE_REPLY_HAS_SIZES,
                    "DOKAN_CORE_WRITE_REPLY_HAS_SIZES drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_WRITE_REPLY_GROWTH_KNOWN ==
                        DOKAN_WRITE_REPLY_GROWTH_KNOWN,
                    "DOKAN_CORE_WRITE_REPLY_GROWTH_KNOWN drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_WRITE_REPLY_EOF_EXTENDED ==
                        DOKAN_WRITE_REPLY_EOF_EXTENDED,
                    "DOKAN_CORE_WRITE_REPLY_EOF_EXTENDED drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_WRITE_REPLY_VALID_FLAGS ==
                        DOKAN_WRITE_REPLY_VALID_FLAGS,
                    "DOKAN_CORE_WRITE_REPLY_VALID_FLAGS drift");

DOKAN_STATIC_ASSERT(DOKAN_SETFILE_REPLY_HAS_SIZES == 1u,
                    "DOKAN_SETFILE_REPLY_HAS_SIZES value drift");

DOKAN_STATIC_ASSERT(DOKAN_CLEANUP_OUTCOME_UNKNOWN == 0u,
                    "DOKAN_CLEANUP_OUTCOME_UNKNOWN value drift");
DOKAN_STATIC_ASSERT(DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING == 1u,
                    "DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING value drift");
DOKAN_STATIC_ASSERT(DOKAN_CLEANUP_OUTCOME_DECLINED == 2u,
                    "DOKAN_CLEANUP_OUTCOME_DECLINED value drift");
DOKAN_STATIC_ASSERT(DOKAN_CLEANUP_OUTCOME_REMOVED == 3u,
                    "DOKAN_CLEANUP_OUTCOME_REMOVED value drift");

DOKAN_STATIC_ASSERT(DOKAN_CLEANUP_FLAG_HANDLE_DELETE_ON_CLOSE == 1u,
                    "DOKAN_CLEANUP_FLAG_HANDLE_DELETE_ON_CLOSE value drift");
DOKAN_STATIC_ASSERT(DOKAN_CLEANUP_FLAG_OPEN_CANCELLED == 2u,
                    "DOKAN_CLEANUP_FLAG_OPEN_CANCELLED value drift");

DOKAN_STATIC_ASSERT(sizeof(SECURITY_DESCRIPTOR_RELATIVE) == 20u,
                    "SECURITY_DESCRIPTOR_RELATIVE size changed");
DOKAN_STATIC_ASSERT(FIELD_OFFSET(SID, SubAuthority) +
                            SID_MAX_SUB_AUTHORITIES * sizeof(ULONG) ==
                        68u,
                    "Maximum SID size changed");
DOKAN_STATIC_ASSERT(sizeof(((ACL *)0)->AclSize) == 2u &&
                        (0xFFFFu & ~3u) == 65532u,
                    "Maximum 4-byte-aligned ACL size changed");
DOKAN_STATIC_ASSERT(DOKAN_MAX_SELF_RELATIVE_SD_BYTES == 131220u,
                    "DOKAN_MAX_SELF_RELATIVE_SD_BYTES value drift");

DOKAN_STATIC_ASSERT(DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED == 1u,
                    "DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED value drift");

// Per-operation EVENT_CONTEXT payload structs and intermediate wire types.
DOKAN_STATIC_ASSERT(sizeof(DOKAN_UNICODE_STRING_INTERMEDIATE) == 6,
                    "DOKAN_UNICODE_STRING_INTERMEDIATE size changed");
DOKAN_STATIC_ASSERT(_Alignof(DOKAN_UNICODE_STRING_INTERMEDIATE) == 2,
                    "DOKAN_UNICODE_STRING_INTERMEDIATE alignment changed");
DOKAN_STATIC_ASSERT(offsetof(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer) == 4,
                    "DOKAN_UNICODE_STRING_INTERMEDIATE.Buffer offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_CONTEXT, Operation.Create) == 40,
                    "EVENT_CONTEXT.Operation.Create offset changed");
DOKAN_STATIC_ASSERT(
    offsetof(EVENT_CONTEXT, Operation.Create.SecurityContext.AccessState) == 40,
    "EVENT_CONTEXT.Operation.Create.SecurityContext.AccessState offset "
    "changed");
DOKAN_STATIC_ASSERT(sizeof(DOKAN_NOTIFY_PATH_INTERMEDIATE) == 12,
                    "DOKAN_NOTIFY_PATH_INTERMEDIATE size changed");
DOKAN_STATIC_ASSERT(_Alignof(DOKAN_NOTIFY_PATH_INTERMEDIATE) == 4,
                    "DOKAN_NOTIFY_PATH_INTERMEDIATE alignment changed");
DOKAN_STATIC_ASSERT(sizeof(DOKAN_ACCESS_STATE_INTERMEDIATE) == 32,
                    "DOKAN_ACCESS_STATE_INTERMEDIATE size changed");
DOKAN_STATIC_ASSERT(_Alignof(DOKAN_ACCESS_STATE_INTERMEDIATE) == 4,
                    "DOKAN_ACCESS_STATE_INTERMEDIATE alignment changed");
DOKAN_STATIC_ASSERT(
    offsetof(DOKAN_ACCESS_STATE_INTERMEDIATE, SecurityDescriptorOffset) == 20,
    "DOKAN_ACCESS_STATE_INTERMEDIATE.SecurityDescriptorOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(DOKAN_ACCESS_STATE_INTERMEDIATE,
                             UnicodeStringObjectNameOffset) == 24,
                    "DOKAN_ACCESS_STATE_INTERMEDIATE."
                    "UnicodeStringObjectNameOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(DOKAN_ACCESS_STATE_INTERMEDIATE,
                             UnicodeStringObjectTypeOffset) == 28,
                    "DOKAN_ACCESS_STATE_INTERMEDIATE."
                    "UnicodeStringObjectTypeOffset offset changed");
DOKAN_STATIC_ASSERT(sizeof(DOKAN_IO_SECURITY_CONTEXT_INTERMEDIATE) == 36,
                    "DOKAN_IO_SECURITY_CONTEXT_INTERMEDIATE size changed");
DOKAN_STATIC_ASSERT(_Alignof(DOKAN_IO_SECURITY_CONTEXT_INTERMEDIATE) == 4,
                    "DOKAN_IO_SECURITY_CONTEXT_INTERMEDIATE alignment changed");

DOKAN_STATIC_ASSERT(sizeof(CREATE_CONTEXT) == 88,
                    "CREATE_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(CREATE_CONTEXT) == 8,
                    "CREATE_CONTEXT alignment changed");
DOKAN_STATIC_ASSERT(offsetof(CREATE_CONTEXT, SecurityContext) == 0,
                    "CREATE_CONTEXT.SecurityContext offset changed");
DOKAN_STATIC_ASSERT(offsetof(CREATE_CONTEXT, FileAttributes) == 36,
                    "CREATE_CONTEXT.FileAttributes offset changed");
DOKAN_STATIC_ASSERT(offsetof(CREATE_CONTEXT, CreateOptions) == 40,
                    "CREATE_CONTEXT.CreateOptions offset changed");
DOKAN_STATIC_ASSERT(offsetof(CREATE_CONTEXT, ShareAccess) == 44,
                    "CREATE_CONTEXT.ShareAccess offset changed");
DOKAN_STATIC_ASSERT(offsetof(CREATE_CONTEXT, FileNameLength) == 48,
                    "CREATE_CONTEXT.FileNameLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(CREATE_CONTEXT, FileNameOffset) == 52,
                    "CREATE_CONTEXT.FileNameOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(CREATE_CONTEXT, FcbId) == 56,
                    "CREATE_CONTEXT.FcbId offset changed");
DOKAN_STATIC_ASSERT(offsetof(CREATE_CONTEXT, AllocationSize) == 64,
                    "CREATE_CONTEXT.AllocationSize offset changed");
DOKAN_STATIC_ASSERT(offsetof(CREATE_CONTEXT, SecurityDescriptorLength) == 72,
                    "CREATE_CONTEXT.SecurityDescriptorLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(CREATE_CONTEXT, CreateFlags) == 76,
                    "CREATE_CONTEXT.CreateFlags offset changed");
DOKAN_STATIC_ASSERT(offsetof(CREATE_CONTEXT, SdAssignStatus) == 80,
                    "CREATE_CONTEXT.SdAssignStatus offset changed");
DOKAN_STATIC_ASSERT(offsetof(CREATE_CONTEXT, Reserved0) == 84,
                    "CREATE_CONTEXT.Reserved0 offset changed");

DOKAN_STATIC_ASSERT(sizeof(CLEANUP_CONTEXT) == 8,
                    "CLEANUP_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(CLEANUP_CONTEXT) == 4,
                    "CLEANUP_CONTEXT alignment changed");
DOKAN_STATIC_ASSERT(offsetof(CLEANUP_CONTEXT, Flags) == 0,
                    "CLEANUP_CONTEXT.Flags offset changed");
DOKAN_STATIC_ASSERT(offsetof(CLEANUP_CONTEXT, Reserved0) == 4,
                    "CLEANUP_CONTEXT.Reserved0 offset changed");

DOKAN_STATIC_ASSERT(sizeof(CLOSE_CONTEXT) == 8, "CLOSE_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(CLOSE_CONTEXT) == 4,
                    "CLOSE_CONTEXT alignment changed");
DOKAN_STATIC_ASSERT(offsetof(CLOSE_CONTEXT, Flags) == 0,
                    "CLOSE_CONTEXT.Flags offset changed");
DOKAN_STATIC_ASSERT(offsetof(CLOSE_CONTEXT, Reserved0) == 4,
                    "CLOSE_CONTEXT.Reserved0 offset changed");

DOKAN_STATIC_ASSERT(sizeof(DIRECTORY_CONTEXT) == 24,
                    "DIRECTORY_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(DIRECTORY_CONTEXT) == 4,
                    "DIRECTORY_CONTEXT alignment changed");
DOKAN_STATIC_ASSERT(offsetof(DIRECTORY_CONTEXT, FileInformationClass) == 0,
                    "DIRECTORY_CONTEXT.FileInformationClass offset changed");
DOKAN_STATIC_ASSERT(offsetof(DIRECTORY_CONTEXT, FileIndex) == 4,
                    "DIRECTORY_CONTEXT.FileIndex offset changed");
DOKAN_STATIC_ASSERT(offsetof(DIRECTORY_CONTEXT, BufferLength) == 8,
                    "DIRECTORY_CONTEXT.BufferLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(DIRECTORY_CONTEXT, SearchPatternLength) == 12,
                    "DIRECTORY_CONTEXT.SearchPatternLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(DIRECTORY_CONTEXT, SearchPatternOffset) == 16,
                    "DIRECTORY_CONTEXT.SearchPatternOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(DIRECTORY_CONTEXT, Flags) == 20,
                    "DIRECTORY_CONTEXT.Flags offset changed");

DOKAN_STATIC_ASSERT(sizeof(READ_CONTEXT) == 16, "READ_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(READ_CONTEXT) == 8,
                    "READ_CONTEXT alignment changed");
DOKAN_STATIC_ASSERT(offsetof(READ_CONTEXT, ByteOffset) == 0,
                    "READ_CONTEXT.ByteOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(READ_CONTEXT, BufferLength) == 8,
                    "READ_CONTEXT.BufferLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(READ_CONTEXT, Key) == 12,
                    "READ_CONTEXT.Key offset changed");

DOKAN_STATIC_ASSERT(sizeof(WRITE_CONTEXT) == 24, "WRITE_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(WRITE_CONTEXT) == 8,
                    "WRITE_CONTEXT alignment changed");
DOKAN_STATIC_ASSERT(offsetof(WRITE_CONTEXT, ByteOffset) == 0,
                    "WRITE_CONTEXT.ByteOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(WRITE_CONTEXT, BufferLength) == 8,
                    "WRITE_CONTEXT.BufferLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(WRITE_CONTEXT, BufferOffset) == 12,
                    "WRITE_CONTEXT.BufferOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(WRITE_CONTEXT, RequestLength) == 16,
                    "WRITE_CONTEXT.RequestLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(WRITE_CONTEXT, Key) == 20,
                    "WRITE_CONTEXT.Key offset changed");

DOKAN_STATIC_ASSERT(sizeof(FILEINFO_CONTEXT) == 8,
                    "FILEINFO_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(FILEINFO_CONTEXT) == 4,
                    "FILEINFO_CONTEXT alignment changed");

DOKAN_STATIC_ASSERT(sizeof(SETFILE_CONTEXT) == 16,
                    "SETFILE_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(SETFILE_CONTEXT) == 4,
                    "SETFILE_CONTEXT alignment changed");
DOKAN_STATIC_ASSERT(offsetof(SETFILE_CONTEXT, FileInformationClass) == 0,
                    "SETFILE_CONTEXT.FileInformationClass offset changed");
DOKAN_STATIC_ASSERT(offsetof(SETFILE_CONTEXT, BufferLength) == 4,
                    "SETFILE_CONTEXT.BufferLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(SETFILE_CONTEXT, BufferOffset) == 8,
                    "SETFILE_CONTEXT.BufferOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(SETFILE_CONTEXT, Flags) == 12,
                    "SETFILE_CONTEXT.Flags offset changed");

DOKAN_STATIC_ASSERT(sizeof(VOLUME_CONTEXT) == 8, "VOLUME_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(VOLUME_CONTEXT) == 4,
                    "VOLUME_CONTEXT alignment changed");

DOKAN_STATIC_ASSERT(sizeof(LOCK_CONTEXT) == 24, "LOCK_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(LOCK_CONTEXT) == 8,
                    "LOCK_CONTEXT alignment changed");
DOKAN_STATIC_ASSERT(offsetof(LOCK_CONTEXT, ByteOffset) == 0,
                    "LOCK_CONTEXT.ByteOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(LOCK_CONTEXT, Length) == 8,
                    "LOCK_CONTEXT.Length offset changed");
DOKAN_STATIC_ASSERT(offsetof(LOCK_CONTEXT, Key) == 16,
                    "LOCK_CONTEXT.Key offset changed");
DOKAN_STATIC_ASSERT(offsetof(LOCK_CONTEXT, Reserved0) == 20,
                    "LOCK_CONTEXT.Reserved0 offset changed");
DOKAN_STATIC_ASSERT(
    (_Generic(((LOCK_CONTEXT *)0)->ByteOffset, ULONGLONG: 1, default: 0)),
    "LOCK_CONTEXT.ByteOffset must be ULONGLONG");
DOKAN_STATIC_ASSERT(
    (_Generic(((LOCK_CONTEXT *)0)->Length, ULONGLONG: 1, default: 0)),
    "LOCK_CONTEXT.Length must be ULONGLONG");

DOKAN_STATIC_ASSERT(sizeof(FLUSH_CONTEXT) == 8, "FLUSH_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(FLUSH_CONTEXT) == 4,
                    "FLUSH_CONTEXT alignment changed");
DOKAN_STATIC_ASSERT(offsetof(FLUSH_CONTEXT, Flags) == 0,
                    "FLUSH_CONTEXT.Flags offset changed");
DOKAN_STATIC_ASSERT(offsetof(FLUSH_CONTEXT, Reserved0) == 4,
                    "FLUSH_CONTEXT.Reserved0 offset changed");

DOKAN_STATIC_ASSERT(sizeof(SECURITY_CONTEXT) == 8,
                    "SECURITY_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(SECURITY_CONTEXT) == 4,
                    "SECURITY_CONTEXT alignment changed");

DOKAN_STATIC_ASSERT(sizeof(SET_SECURITY_CONTEXT) == 16,
                    "SET_SECURITY_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(SET_SECURITY_CONTEXT) == 4,
                    "SET_SECURITY_CONTEXT alignment changed");
DOKAN_STATIC_ASSERT(offsetof(SET_SECURITY_CONTEXT, SecurityInformation) == 0,
                    "SET_SECURITY_CONTEXT.SecurityInformation offset changed");
DOKAN_STATIC_ASSERT(offsetof(SET_SECURITY_CONTEXT, BufferLength) == 4,
                    "SET_SECURITY_CONTEXT.BufferLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(SET_SECURITY_CONTEXT, BufferOffset) == 8,
                    "SET_SECURITY_CONTEXT.BufferOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(SET_SECURITY_CONTEXT, Flags) == 12,
                    "SET_SECURITY_CONTEXT.Flags offset changed");

DOKAN_STATIC_ASSERT(sizeof(LOG_CONTEXT) == 8, "LOG_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(LOG_CONTEXT) == 4,
                    "LOG_CONTEXT alignment changed");
DOKAN_STATIC_ASSERT(offsetof(LOG_CONTEXT, MessageOffset) == 0,
                    "LOG_CONTEXT.MessageOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(LOG_CONTEXT, MessageLength) == 4,
                    "LOG_CONTEXT.MessageLength offset changed");

DOKAN_STATIC_ASSERT(sizeof(STAGED_CONTEXT) == 8, "STAGED_CONTEXT size changed");
DOKAN_STATIC_ASSERT(_Alignof(STAGED_CONTEXT) == 4,
                    "STAGED_CONTEXT alignment changed");
DOKAN_STATIC_ASSERT(offsetof(STAGED_CONTEXT, RequestLength) == 0,
                    "STAGED_CONTEXT.RequestLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(STAGED_CONTEXT, Reserved0) == 4,
                    "STAGED_CONTEXT.Reserved0 offset changed");

DOKAN_STATIC_ASSERT(DOKAN_EVENT_START_V3_0_SIZE == 96u,
                    "DOKAN_EVENT_START_V3_0_SIZE changed");
DOKAN_STATIC_ASSERT(sizeof(EVENT_START) == DOKAN_EVENT_START_V3_0_SIZE,
                    "EVENT_START size changed");
DOKAN_STATIC_ASSERT(_Alignof(EVENT_START) == 8,
                    "EVENT_START alignment changed");
DOKAN_STATIC_ASSERT((sizeof(EVENT_START) % 8u) == 0u,
                    "EVENT_START size must be 8-byte aligned");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, StructSize) == 0,
                    "EVENT_START.StructSize offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, UserVersion) == 4,
                    "EVENT_START.UserVersion offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, MinorVersion) == 8,
                    "EVENT_START.MinorVersion offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, DeviceType) == 12,
                    "EVENT_START.DeviceType offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, Flags) == 16,
                    "EVENT_START.Flags offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, RequestedFeatures) == 24,
                    "EVENT_START.RequestedFeatures offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, IrpTimeout) == 32,
                    "EVENT_START.IrpTimeout offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, FcbGarbageCollectionIntervalMs) == 36,
                    "EVENT_START.FcbGarbageCollectionIntervalMs offset drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, BaseVolumeGuid) == 40,
                    "EVENT_START.BaseVolumeGuid offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, MountPointOffset) == 56,
                    "EVENT_START.MountPointOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, MountPointLength) == 60,
                    "EVENT_START.MountPointLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, UNCNameOffset) == 64,
                    "EVENT_START.UNCNameOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, UNCNameLength) == 68,
                    "EVENT_START.UNCNameLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, VolumeSecurityDescriptorOffset) == 72,
                    "EVENT_START.VolumeSecurityDescriptorOffset offset drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, VolumeSecurityDescriptorLength) == 76,
                    "EVENT_START.VolumeSecurityDescriptorLength offset drift");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, SectorSize) == 80,
                    "EVENT_START.SectorSize offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, AllocationUnitSize) == 84,
                    "EVENT_START.AllocationUnitSize offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_START, RequiredFeatures) == 88,
                    "EVENT_START.RequiredFeatures offset changed");
DOKAN_STATIC_ASSERT(sizeof(((EVENT_START *)0)->RequiredFeatures) == 8,
                    "EVENT_START.RequiredFeatures must be 64-bit");

DOKAN_STATIC_ASSERT(DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE == 184u,
                    "DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE changed");
DOKAN_STATIC_ASSERT(sizeof(EVENT_DRIVER_INFO) ==
                        DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE,
                    "EVENT_DRIVER_INFO size changed");
DOKAN_STATIC_ASSERT(_Alignof(EVENT_DRIVER_INFO) == 8,
                    "EVENT_DRIVER_INFO alignment changed");
DOKAN_STATIC_ASSERT((sizeof(EVENT_DRIVER_INFO) % 8u) == 0u,
                    "EVENT_DRIVER_INFO size must be 8-byte aligned");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, StructSize) == 0,
                    "EVENT_DRIVER_INFO.StructSize offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, DriverVersion) == 4,
                    "EVENT_DRIVER_INFO.DriverVersion offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, MinorVersion) == 8,
                    "EVENT_DRIVER_INFO.MinorVersion offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, Status) == 12,
                    "EVENT_DRIVER_INFO.Status offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, Flags) == 16,
                    "EVENT_DRIVER_INFO.Flags offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, DeviceNumber) == 20,
                    "EVENT_DRIVER_INFO.DeviceNumber offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, MountId) == 24,
                    "EVENT_DRIVER_INFO.MountId offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, ActualDriveLetter) == 28,
                    "EVENT_DRIVER_INFO.ActualDriveLetter offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, Reserved0) == 30,
                    "EVENT_DRIVER_INFO.Reserved0 offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, SupportedFeatures) == 32,
                    "EVENT_DRIVER_INFO.SupportedFeatures offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, DeviceName) == 40,
                    "EVENT_DRIVER_INFO.DeviceName offset changed");
DOKAN_STATIC_ASSERT(sizeof(((EVENT_DRIVER_INFO *)0)->DeviceName) == 128,
                    "EVENT_DRIVER_INFO.DeviceName size changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, ActiveFeatures) == 168,
                    "EVENT_DRIVER_INFO.ActiveFeatures offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, DetailStatus) == 176,
                    "EVENT_DRIVER_INFO.DetailStatus offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_DRIVER_INFO, Reserved1) == 180,
                    "EVENT_DRIVER_INFO.Reserved1 offset changed");
DOKAN_STATIC_ASSERT(DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED == 64u,
                    "DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED value drift");
DOKAN_STATIC_ASSERT((DOKAN_DRIVER_INFO_MOUNT_FORCED +
                     DOKAN_DRIVER_INFO_AUTO_ASSIGN_REQUESTED +
                     DOKAN_DRIVER_INFO_OLD_DRIVE_UNMOUNTED +
                     DOKAN_DRIVER_INFO_OLD_DRIVE_LEFT_MOUNTED +
                     DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED +
                     DOKAN_DRIVER_INFO_SET_REPARSE_POINT_FAILED +
                     DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED) ==
                        (DOKAN_DRIVER_INFO_MOUNT_FORCED |
                         DOKAN_DRIVER_INFO_AUTO_ASSIGN_REQUESTED |
                         DOKAN_DRIVER_INFO_OLD_DRIVE_UNMOUNTED |
                         DOKAN_DRIVER_INFO_OLD_DRIVE_LEFT_MOUNTED |
                         DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED |
                         DOKAN_DRIVER_INFO_SET_REPARSE_POINT_FAILED |
                         DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED),
                    "DOKAN_DRIVER_INFO_* flag bits overlap");

DOKAN_STATIC_ASSERT(DOKAN_VOLUME_METRICS_V3_0_SIZE == 72u,
                    "DOKAN_VOLUME_METRICS_V3_0_SIZE changed");
DOKAN_STATIC_ASSERT(sizeof(VOLUME_METRICS) == DOKAN_VOLUME_METRICS_V3_0_SIZE,
                    "VOLUME_METRICS size changed");
DOKAN_STATIC_ASSERT(_Alignof(VOLUME_METRICS) == 8,
                    "VOLUME_METRICS alignment changed");
DOKAN_STATIC_ASSERT(offsetof(VOLUME_METRICS, StructSize) == 0,
                    "VOLUME_METRICS.StructSize offset drift");
DOKAN_STATIC_ASSERT(offsetof(VOLUME_METRICS, Reserved) == 4,
                    "VOLUME_METRICS.Reserved offset drift");
DOKAN_STATIC_ASSERT(offsetof(VOLUME_METRICS,
                             NormalFcbGarbageCollectionCycles) == 8,
                    "VOLUME_METRICS.NormalFcbGarbageCollectionCycles drift");
DOKAN_STATIC_ASSERT(offsetof(VOLUME_METRICS, LargeIRPRegistrationCanceled) ==
                        56,
                    "VOLUME_METRICS.LargeIRPRegistrationCanceled offset drift");
DOKAN_STATIC_ASSERT(offsetof(VOLUME_METRICS, FsctlVolumeLabelCount) == 64,
                    "VOLUME_METRICS.FsctlVolumeLabelCount offset drift");

DOKAN_STATIC_ASSERT(DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE == 48u,
                    "DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE changed");
DOKAN_STATIC_ASSERT(sizeof(EVENT_MOUNT_POINT_INFO) ==
                        DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE,
                    "EVENT_MOUNT_POINT_INFO size changed");
DOKAN_STATIC_ASSERT(_Alignof(EVENT_MOUNT_POINT_INFO) == 8,
                    "EVENT_MOUNT_POINT_INFO alignment changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_MOUNT_POINT_INFO, StructSize) == 0,
                    "EVENT_MOUNT_POINT_INFO.StructSize offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_MOUNT_POINT_INFO, NextEntryOffset) == 4,
                    "EVENT_MOUNT_POINT_INFO.NextEntryOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_MOUNT_POINT_INFO, Type) == 8,
                    "EVENT_MOUNT_POINT_INFO.Type offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_MOUNT_POINT_INFO, SessionId) == 12,
                    "EVENT_MOUNT_POINT_INFO.SessionId offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_MOUNT_POINT_INFO, MountOptions) == 16,
                    "EVENT_MOUNT_POINT_INFO.MountOptions offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_MOUNT_POINT_INFO, MountPointOffset) == 24,
                    "EVENT_MOUNT_POINT_INFO.MountPointOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_MOUNT_POINT_INFO, MountPointLength) == 28,
                    "EVENT_MOUNT_POINT_INFO.MountPointLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_MOUNT_POINT_INFO, UNCNameOffset) == 32,
                    "EVENT_MOUNT_POINT_INFO.UNCNameOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_MOUNT_POINT_INFO, UNCNameLength) == 36,
                    "EVENT_MOUNT_POINT_INFO.UNCNameLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_MOUNT_POINT_INFO, DeviceNameOffset) == 40,
                    "EVENT_MOUNT_POINT_INFO.DeviceNameOffset offset changed");
DOKAN_STATIC_ASSERT(offsetof(EVENT_MOUNT_POINT_INFO, DeviceNameLength) == 44,
                    "EVENT_MOUNT_POINT_INFO.DeviceNameLength offset changed");

DOKAN_STATIC_ASSERT(offsetof(DOKAN_RENAME_INFORMATION, ReplaceIfExists) == 0,
                    "DOKAN_RENAME_INFORMATION.ReplaceIfExists offset changed");
DOKAN_STATIC_ASSERT(offsetof(DOKAN_RENAME_INFORMATION, Flags) == 0,
                    "DOKAN_RENAME_INFORMATION.Flags offset changed");
DOKAN_STATIC_ASSERT(offsetof(DOKAN_RENAME_INFORMATION, FileNameLength) == 4,
                    "DOKAN_RENAME_INFORMATION.FileNameLength offset changed");
DOKAN_STATIC_ASSERT(offsetof(DOKAN_RENAME_INFORMATION, FileName) == 8,
                    "DOKAN_RENAME_INFORMATION.FileName offset changed");

// FSCTL function-code pinning.
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_GET_VERSION) == 0x800u,
                    "FSCTL_GET_VERSION code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_SET_DEBUG_MODE) == 0x801u,
                    "FSCTL_SET_DEBUG_MODE code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_EVENT_RELEASE) == 0x804u,
                    "FSCTL_EVENT_RELEASE code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_EVENT_START) == 0x805u,
                    "FSCTL_EVENT_START code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_EVENT_WRITE) == 0x806u,
                    "FSCTL_EVENT_WRITE code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_RESET_TIMEOUT) == 0x80Bu,
                    "FSCTL_RESET_TIMEOUT code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_GET_ACCESS_TOKEN) == 0x80Cu,
                    "FSCTL_GET_ACCESS_TOKEN code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_EVENT_MOUNTPOINT_LIST) == 0x80Du,
                    "FSCTL_EVENT_MOUNTPOINT_LIST code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_MOUNTPOINT_CLEANUP) == 0x80Eu,
                    "FSCTL_MOUNTPOINT_CLEANUP code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_ACTIVATE_KEEPALIVE) == 0x80Fu,
                    "FSCTL_ACTIVATE_KEEPALIVE code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_VOLUME_LABEL) == 0x810u,
                    "FSCTL_VOLUME_LABEL code drift");
DOKAN_STATIC_ASSERT(FSCTL_VOLUME_LABEL == 0x00092040u,
                    "FSCTL_VOLUME_LABEL wire value drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_GET_VOLUME_METRICS) == 0x811u,
                    "FSCTL_GET_VOLUME_METRICS code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_EVENT_PROCESS_N_PULL) == 0x812u,
                    "FSCTL_EVENT_PROCESS_N_PULL code drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_NOTIFY_PATH) == 0x813u,
                    "FSCTL_NOTIFY_PATH code drift");
DOKAN_STATIC_ASSERT(FSCTL_NOTIFY_PATH == 0x0009204Cu,
                    "FSCTL_NOTIFY_PATH wire value drift");
DOKAN_STATIC_ASSERT(DOKAN_CTL_FUNCTION(FSCTL_UNLOAD) == 0x814u,
                    "FSCTL_UNLOAD code drift");
DOKAN_STATIC_ASSERT(FSCTL_UNLOAD == 0x00092050u,
                    "FSCTL_UNLOAD wire value drift");

// Strictly ascending custom FSCTL function codes ensure uniqueness and stay
// within [DOKAN_FSCTL_UPSTREAM_MIN, DOKAN_FSCTL_UPSTREAM_MAX] and strictly
// below DOKAN_FSCTL_PRIVATE_MIN.
DOKAN_STATIC_ASSERT(DOKAN_FSCTL_UPSTREAM_MIN <= DOKAN_FSCTL_UPSTREAM_MAX &&
                        DOKAN_FSCTL_UPSTREAM_MAX < DOKAN_FSCTL_PRIVATE_MIN &&
                        DOKAN_FSCTL_PRIVATE_MIN <= DOKAN_FSCTL_PRIVATE_MAX,
                    "Dokan FSCTL range macros overlap or are inverted");
DOKAN_STATIC_ASSERT(
    DOKAN_CTL_FUNCTION(FSCTL_GET_VERSION) >= DOKAN_FSCTL_UPSTREAM_MIN &&
        DOKAN_CTL_FUNCTION(FSCTL_GET_VERSION) <
            DOKAN_CTL_FUNCTION(FSCTL_SET_DEBUG_MODE) &&
        DOKAN_CTL_FUNCTION(FSCTL_SET_DEBUG_MODE) <
            DOKAN_CTL_FUNCTION(FSCTL_EVENT_RELEASE) &&
        DOKAN_CTL_FUNCTION(FSCTL_EVENT_RELEASE) <
            DOKAN_CTL_FUNCTION(FSCTL_EVENT_START) &&
        DOKAN_CTL_FUNCTION(FSCTL_EVENT_START) <
            DOKAN_CTL_FUNCTION(FSCTL_EVENT_WRITE) &&
        DOKAN_CTL_FUNCTION(FSCTL_EVENT_WRITE) <
            DOKAN_CTL_FUNCTION(FSCTL_RESET_TIMEOUT) &&
        DOKAN_CTL_FUNCTION(FSCTL_RESET_TIMEOUT) <
            DOKAN_CTL_FUNCTION(FSCTL_GET_ACCESS_TOKEN) &&
        DOKAN_CTL_FUNCTION(FSCTL_GET_ACCESS_TOKEN) <
            DOKAN_CTL_FUNCTION(FSCTL_EVENT_MOUNTPOINT_LIST) &&
        DOKAN_CTL_FUNCTION(FSCTL_EVENT_MOUNTPOINT_LIST) <
            DOKAN_CTL_FUNCTION(FSCTL_MOUNTPOINT_CLEANUP) &&
        DOKAN_CTL_FUNCTION(FSCTL_MOUNTPOINT_CLEANUP) <
            DOKAN_CTL_FUNCTION(FSCTL_ACTIVATE_KEEPALIVE) &&
        DOKAN_CTL_FUNCTION(FSCTL_ACTIVATE_KEEPALIVE) <
            DOKAN_CTL_FUNCTION(FSCTL_VOLUME_LABEL) &&
        DOKAN_CTL_FUNCTION(FSCTL_VOLUME_LABEL) <
            DOKAN_CTL_FUNCTION(FSCTL_GET_VOLUME_METRICS) &&
        DOKAN_CTL_FUNCTION(FSCTL_GET_VOLUME_METRICS) <
            DOKAN_CTL_FUNCTION(FSCTL_EVENT_PROCESS_N_PULL) &&
        DOKAN_CTL_FUNCTION(FSCTL_EVENT_PROCESS_N_PULL) <
            DOKAN_CTL_FUNCTION(FSCTL_NOTIFY_PATH) &&
        DOKAN_CTL_FUNCTION(FSCTL_NOTIFY_PATH) <
            DOKAN_CTL_FUNCTION(FSCTL_UNLOAD) &&
        DOKAN_CTL_FUNCTION(FSCTL_UNLOAD) <= DOKAN_FSCTL_UPSTREAM_MAX &&
        DOKAN_CTL_FUNCTION(FSCTL_UNLOAD) < DOKAN_FSCTL_PRIVATE_MIN,
    "Dokan custom FSCTL function codes must be unique and within range");

// All DOKAN_EVENT_* mount option bits must be mutually disjoint in ULONG64
// (sum == OR) and disjoint from DOKAN_EVENT_PRIVATE_MASK.
#define DOKAN_ALL_STANDARD_EVENT_FLAGS_OR                              \
  (DOKAN_EVENT_ALTERNATIVE_STREAM_ON | DOKAN_EVENT_WRITE_PROTECT |     \
   DOKAN_EVENT_REMOVABLE | DOKAN_EVENT_MOUNT_MANAGER |                 \
   DOKAN_EVENT_CURRENT_SESSION | DOKAN_EVENT_FILELOCK_USER_MODE |      \
   DOKAN_EVENT_CASE_SENSITIVE | DOKAN_EVENT_ENABLE_NETWORK_UNMOUNT |   \
   DOKAN_EVENT_DISPATCH_DRIVER_LOGS | DOKAN_EVENT_ALLOW_IPC_BATCHING | \
   DOKAN_EVENT_DRIVE_LETTER_IN_USE | DOKAN_EVENT_DEBUG_LOCK |          \
   DOKAN_EVENT_DEBUG_OPLOCKS | DOKAN_EVENT_POSIX_UNLINK_RENAME)
DOKAN_STATIC_ASSERT(
    (DOKAN_EVENT_ALTERNATIVE_STREAM_ON + DOKAN_EVENT_WRITE_PROTECT +
     DOKAN_EVENT_REMOVABLE + DOKAN_EVENT_MOUNT_MANAGER +
     DOKAN_EVENT_CURRENT_SESSION + DOKAN_EVENT_FILELOCK_USER_MODE +
     DOKAN_EVENT_CASE_SENSITIVE + DOKAN_EVENT_ENABLE_NETWORK_UNMOUNT +
     DOKAN_EVENT_DISPATCH_DRIVER_LOGS + DOKAN_EVENT_ALLOW_IPC_BATCHING +
     DOKAN_EVENT_DRIVE_LETTER_IN_USE + DOKAN_EVENT_DEBUG_LOCK +
     DOKAN_EVENT_DEBUG_OPLOCKS + DOKAN_EVENT_POSIX_UNLINK_RENAME) ==
        DOKAN_ALL_STANDARD_EVENT_FLAGS_OR,
    "DOKAN_EVENT_* mount flag bits overlap");
DOKAN_STATIC_ASSERT(
    (DOKAN_ALL_STANDARD_EVENT_FLAGS_OR & DOKAN_EVENT_PRIVATE_MASK) == 0ULL,
    "DOKAN_EVENT_* standard bits overlap DOKAN_EVENT_PRIVATE_MASK");
DOKAN_STATIC_ASSERT(DOKAN_EVENT_VALID_STANDARD_MASK ==
                        DOKAN_ALL_STANDARD_EVENT_FLAGS_OR,
                    "DOKAN_EVENT_VALID_STANDARD_MASK drift");
DOKAN_STATIC_ASSERT(
    (DOKAN_EVENT_VALID_STANDARD_MASK & DOKAN_EVENT_PRIVATE_MASK) == 0ULL,
    "DOKAN_EVENT_VALID_STANDARD_MASK overlaps DOKAN_EVENT_PRIVATE_MASK");
DOKAN_STATIC_ASSERT(sizeof(DOKAN_EVENT_VALID_STANDARD_MASK) == sizeof(ULONG64),
                    "DOKAN_EVENT_VALID_STANDARD_MASK must be 64-bit unsigned");
DOKAN_STATIC_ASSERT(DOKAN_CORE_PRIVATE_MASK == DOKAN_EVENT_PRIVATE_MASK &&
                        DOKAN_CORE_PRIVATE_MASK == DOKAN_FEATURE_PRIVATE_MASK,
                    "DOKAN_CORE_PRIVATE_MASK drift");
DOKAN_STATIC_ASSERT(DOKAN_EVENT_POSIX_UNLINK_RENAME == (1ULL << 13),
                    "DOKAN_EVENT_POSIX_UNLINK_RENAME value drift");
DOKAN_STATIC_ASSERT(sizeof(DOKAN_EVENT_ALTERNATIVE_STREAM_ON) ==
                            sizeof(ULONG64) &&
                        sizeof(DOKAN_EVENT_DEBUG_OPLOCKS) == sizeof(ULONG64) &&
                        sizeof(DOKAN_EVENT_POSIX_UNLINK_RENAME) ==
                            sizeof(ULONG64),
                    "DOKAN_EVENT_* constants must be 64-bit unsigned");
DOKAN_STATIC_ASSERT(DOKAN_FEATURE_NETWORK_FS == (1ULL << 0),
                    "DOKAN_FEATURE_NETWORK_FS value drift");
DOKAN_STATIC_ASSERT(DOKAN_FEATURE_OPTIONAL_FSCTLS == (1ULL << 1),
                    "DOKAN_FEATURE_OPTIONAL_FSCTLS value drift");
DOKAN_STATIC_ASSERT(sizeof(DOKAN_FEATURE_NETWORK_FS) == sizeof(ULONG64) &&
                        sizeof(DOKAN_FEATURE_OPTIONAL_FSCTLS) ==
                            sizeof(ULONG64),
                    "DOKAN_FEATURE_* constants must be 64-bit unsigned");
DOKAN_STATIC_ASSERT(
    ((DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS) &
     DOKAN_FEATURE_PRIVATE_MASK) == 0ULL,
    "DOKAN_FEATURE_* standard bits overlap DOKAN_FEATURE_PRIVATE_MASK");
DOKAN_STATIC_ASSERT(
    (DOKAN_FEATURE_NETWORK_FS + DOKAN_FEATURE_OPTIONAL_FSCTLS) ==
        (DOKAN_FEATURE_NETWORK_FS | DOKAN_FEATURE_OPTIONAL_FSCTLS),
    "DOKAN_FEATURE_* bits overlap");

// Normalized wire filesystem types, debug-mode mask, and default disk size.
DOKAN_STATIC_ASSERT(DOKAN_DISK_FILE_SYSTEM == 0u,
                    "DOKAN_DISK_FILE_SYSTEM value drift");
DOKAN_STATIC_ASSERT(DOKAN_NETWORK_FILE_SYSTEM == 1u,
                    "DOKAN_NETWORK_FILE_SYSTEM value drift");
DOKAN_STATIC_ASSERT(DOKAN_DEBUG_NONE == 0u, "DOKAN_DEBUG_NONE value drift");
DOKAN_STATIC_ASSERT(DOKAN_DEBUG_DEFAULT == 1u,
                    "DOKAN_DEBUG_DEFAULT value drift");
DOKAN_STATIC_ASSERT(DOKAN_DEBUG_LOCK == 2u, "DOKAN_DEBUG_LOCK value drift");
DOKAN_STATIC_ASSERT(DOKAN_DEBUG_OPLOCKS == 4u,
                    "DOKAN_DEBUG_OPLOCKS value drift");
DOKAN_STATIC_ASSERT(DOKAN_DEBUG_VALID_MASK == 0x7u,
                    "DOKAN_DEBUG_VALID_MASK value drift");
DOKAN_STATIC_ASSERT((DOKAN_DEBUG_DEFAULT + DOKAN_DEBUG_LOCK +
                     DOKAN_DEBUG_OPLOCKS) == DOKAN_DEBUG_VALID_MASK,
                    "DOKAN_DEBUG_* bits overlap");
DOKAN_STATIC_ASSERT(DOKAN_DEFAULT_DISK_SIZE == 1073741824ULL &&
                        sizeof(DOKAN_DEFAULT_DISK_SIZE) == sizeof(ULONG64),
                    "DOKAN_DEFAULT_DISK_SIZE value or width drift");
DOKAN_STATIC_ASSERT(DOKAN_MIN_SECTOR_SIZE == 512u &&
                        DOKAN_MAX_SECTOR_SIZE == 32768u &&
                        DOKAN_MAX_SECTOR_SIZE <= 0xFFFFu,
                    "DOKAN_{MIN,MAX}_SECTOR_SIZE value or USHORT bound drift");
DOKAN_STATIC_ASSERT(DOKAN_MIN_ALLOCATION_UNIT_SIZE == 512u &&
                        DOKAN_MAX_ALLOCATION_UNIT_SIZE == (32u * 1024u * 1024u),
                    "DOKAN_{MIN,MAX}_ALLOCATION_UNIT_SIZE value drift");
DOKAN_STATIC_ASSERT(DOKAN_DEFAULT_SECTOR_SIZE == DOKAN_MIN_SECTOR_SIZE &&
                        DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE ==
                            DOKAN_MIN_ALLOCATION_UNIT_SIZE,
                    "DOKAN_DEFAULT_* geometry drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_MIN_SECTOR_SIZE == DOKAN_MIN_SECTOR_SIZE &&
                        DOKAN_CORE_MAX_SECTOR_SIZE == DOKAN_MAX_SECTOR_SIZE &&
                        DOKAN_CORE_MIN_ALLOCATION_UNIT_SIZE ==
                            DOKAN_MIN_ALLOCATION_UNIT_SIZE &&
                        DOKAN_CORE_MAX_ALLOCATION_UNIT_SIZE ==
                            DOKAN_MAX_ALLOCATION_UNIT_SIZE,
                    "DOKAN_CORE_* mount geometry bounds drift");

// Layer 1 sys/core/create_rules.h constants pinned to Windows/WDK values.
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_ATTRIBUTE_TEMPORARY ==
                        FILE_ATTRIBUTE_TEMPORARY,
                    "DOKAN_CORE_FILE_ATTRIBUTE_TEMPORARY drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_READ_ATTRIBUTES == FILE_READ_ATTRIBUTES,
                    "DOKAN_CORE_FILE_READ_ATTRIBUTES drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_WRITE_ATTRIBUTES == FILE_WRITE_ATTRIBUTES,
                    "DOKAN_CORE_FILE_WRITE_ATTRIBUTES drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_SYNCHRONIZE == SYNCHRONIZE,
                    "DOKAN_CORE_SYNCHRONIZE drift");
DOKAN_STATIC_ASSERT((DOKAN_CORE_FILE_READ_ATTRIBUTES +
                     DOKAN_CORE_FILE_WRITE_ATTRIBUTES +
                     DOKAN_CORE_SYNCHRONIZE) ==
                        DOKAN_CORE_ATTRIBUTE_ONLY_ACCESS_MASK,
                    "DOKAN_CORE_ATTRIBUTE_ONLY_ACCESS_MASK bits overlap");
DOKAN_STATIC_ASSERT(DOKAN_CORE_ATTRIBUTE_ONLY_ACCESS_MASK == 0x00100180u,
                    "DOKAN_CORE_ATTRIBUTE_ONLY_ACCESS_MASK drift");
#ifdef _KERNEL_MODE
DOKAN_STATIC_ASSERT(sizeof(((EVENT_CONTEXT *)0)->Flags) ==
                        sizeof(((IO_STACK_LOCATION *)0)->Flags),
                    "EVENT_CONTEXT.Flags must match IO_STACK_LOCATION::Flags");
DOKAN_STATIC_ASSERT(sizeof(((DEVICE_OBJECT *)0)->SectorSize) == sizeof(USHORT),
                    "DEVICE_OBJECT::SectorSize width drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_SUPERSEDE == FILE_SUPERSEDE,
                    "DOKAN_CORE_FILE_SUPERSEDE drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_OPEN == FILE_OPEN,
                    "DOKAN_CORE_FILE_OPEN drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_CREATE == FILE_CREATE,
                    "DOKAN_CORE_FILE_CREATE drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_OPEN_IF == FILE_OPEN_IF,
                    "DOKAN_CORE_FILE_OPEN_IF drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_OVERWRITE == FILE_OVERWRITE,
                    "DOKAN_CORE_FILE_OVERWRITE drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_OVERWRITE_IF == FILE_OVERWRITE_IF,
                    "DOKAN_CORE_FILE_OVERWRITE_IF drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_DIRECTORY_FILE == FILE_DIRECTORY_FILE,
                    "DOKAN_CORE_FILE_DIRECTORY_FILE drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_DELETE_ON_CLOSE == FILE_DELETE_ON_CLOSE,
                    "DOKAN_CORE_FILE_DELETE_ON_CLOSE drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_STATUS_SUCCESS == (uint32_t)STATUS_SUCCESS,
                    "DOKAN_CORE_STATUS_SUCCESS drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_STATUS_INVALID_PARAMETER ==
                        (uint32_t)STATUS_INVALID_PARAMETER,
                    "DOKAN_CORE_STATUS_INVALID_PARAMETER drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_STATUS_ACCESS_DENIED ==
                        (uint32_t)STATUS_ACCESS_DENIED,
                    "DOKAN_CORE_STATUS_ACCESS_DENIED drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_STATUS_OBJECT_NAME_NOT_FOUND ==
                        (uint32_t)STATUS_OBJECT_NAME_NOT_FOUND,
                    "DOKAN_CORE_STATUS_OBJECT_NAME_NOT_FOUND drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_STATUS_MEDIA_WRITE_PROTECTED ==
                        (uint32_t)STATUS_MEDIA_WRITE_PROTECTED,
                    "DOKAN_CORE_STATUS_MEDIA_WRITE_PROTECTED drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_STATUS_NOT_A_DIRECTORY ==
                        (uint32_t)STATUS_NOT_A_DIRECTORY,
                    "DOKAN_CORE_STATUS_NOT_A_DIRECTORY drift");
// Inactive while sys/sys.vcxproj pins NTDDI_VERSION=0x0A000000; activates if
// raised to NTDDI_WIN10_FE (build 20348) or later to check the sys/create.c
// fallback value.
#ifdef OPLOCK_FLAG_BREAKING_FOR_SHARING_VIOLATION
DOKAN_STATIC_ASSERT(OPLOCK_FLAG_BREAKING_FOR_SHARING_VIOLATION == 0x00000080u,
                    "OPLOCK_FLAG_BREAKING_FOR_SHARING_VIOLATION drift");
#endif
#endif

// Layer 1 sys/core/fileinfo_rules.h constants pinned to Windows/WDK values.
// Literal and disjoint-bit assertions stay active even when sys/sys.vcxproj
// compiles with NTDDI_VERSION=0x0A000000 (below RS1/RS3/RS5/19H1), while the
// header-symbol assertions below cross-check every macro exposed by the active
// WDK (<ntddk.h>/<ntifs.h>) and SDK (<winbase.h>) headers.
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE ==
                        0x00000010u,
                    "DOKAN_CORE_FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE "
                    "value drift");
DOKAN_STATIC_ASSERT((DOKAN_CORE_FILE_DISPOSITION_DELETE +
                     DOKAN_CORE_FILE_DISPOSITION_POSIX_SEMANTICS +
                     DOKAN_CORE_FILE_DISPOSITION_FORCE_IMAGE_SECTION_CHECK +
                     DOKAN_CORE_FILE_DISPOSITION_ON_CLOSE +
                     DOKAN_CORE_FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE) ==
                        DOKAN_CORE_VALID_FILE_DISPOSITION_EX_FLAGS,
                    "DOKAN_CORE_FILE_DISPOSITION_* flag bits overlap");
DOKAN_STATIC_ASSERT(DOKAN_CORE_VALID_FILE_DISPOSITION_EX_FLAGS == 0x0000001Fu,
                    "DOKAN_CORE_VALID_FILE_DISPOSITION_EX_FLAGS drift");

DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_REPLACE_IF_EXISTS == 0x00000001u,
                    "DOKAN_CORE_FILE_RENAME_REPLACE_IF_EXISTS value drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_POSIX_SEMANTICS == 0x00000002u,
                    "DOKAN_CORE_FILE_RENAME_POSIX_SEMANTICS value drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE ==
                        0x00000004u,
                    "DOKAN_CORE_FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE "
                    "value drift");
DOKAN_STATIC_ASSERT(
    DOKAN_CORE_FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE == 0x00000008u,
    "DOKAN_CORE_FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE value drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_NO_INCREASE_AVAILABLE_SPACE ==
                        0x00000010u,
                    "DOKAN_CORE_FILE_RENAME_NO_INCREASE_AVAILABLE_SPACE value "
                    "drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_NO_DECREASE_AVAILABLE_SPACE ==
                        0x00000020u,
                    "DOKAN_CORE_FILE_RENAME_NO_DECREASE_AVAILABLE_SPACE value "
                    "drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_IGNORE_READONLY_ATTRIBUTE ==
                        0x00000040u,
                    "DOKAN_CORE_FILE_RENAME_IGNORE_READONLY_ATTRIBUTE value "
                    "drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_TARGET_SR ==
                        0x00000080u,
                    "DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_TARGET_SR value "
                    "drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_SOURCE_SR ==
                        0x00000100u,
                    "DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_SOURCE_SR value "
                    "drift");
DOKAN_STATIC_ASSERT(
    (DOKAN_CORE_FILE_RENAME_REPLACE_IF_EXISTS +
     DOKAN_CORE_FILE_RENAME_POSIX_SEMANTICS +
     DOKAN_CORE_FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE +
     DOKAN_CORE_FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE +
     DOKAN_CORE_FILE_RENAME_NO_INCREASE_AVAILABLE_SPACE +
     DOKAN_CORE_FILE_RENAME_NO_DECREASE_AVAILABLE_SPACE +
     DOKAN_CORE_FILE_RENAME_IGNORE_READONLY_ATTRIBUTE +
     DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_TARGET_SR +
     DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_SOURCE_SR) ==
        DOKAN_CORE_VALID_FILE_RENAME_EX_FLAGS,
    "DOKAN_CORE_FILE_RENAME_* flag bits overlap");
DOKAN_STATIC_ASSERT(DOKAN_CORE_VALID_FILE_RENAME_EX_FLAGS == 0x000001FFu,
                    "DOKAN_CORE_VALID_FILE_RENAME_EX_FLAGS drift");

#ifdef _KERNEL_MODE
DOKAN_STATIC_ASSERT(DOKAN_CORE_STATUS_NOT_SUPPORTED ==
                        (uint32_t)STATUS_NOT_SUPPORTED,
                    "DOKAN_CORE_STATUS_NOT_SUPPORTED drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_DISPOSITION_DO_NOT_DELETE ==
                        FILE_DISPOSITION_DO_NOT_DELETE,
                    "DOKAN_CORE_FILE_DISPOSITION_DO_NOT_DELETE drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_DISPOSITION_DELETE ==
                        FILE_DISPOSITION_DELETE,
                    "DOKAN_CORE_FILE_DISPOSITION_DELETE drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_DISPOSITION_POSIX_SEMANTICS ==
                        FILE_DISPOSITION_POSIX_SEMANTICS,
                    "DOKAN_CORE_FILE_DISPOSITION_POSIX_SEMANTICS drift");
DOKAN_STATIC_ASSERT(
    DOKAN_CORE_FILE_DISPOSITION_FORCE_IMAGE_SECTION_CHECK ==
        FILE_DISPOSITION_FORCE_IMAGE_SECTION_CHECK,
    "DOKAN_CORE_FILE_DISPOSITION_FORCE_IMAGE_SECTION_CHECK drift");
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_DISPOSITION_ON_CLOSE ==
                        FILE_DISPOSITION_ON_CLOSE,
                    "DOKAN_CORE_FILE_DISPOSITION_ON_CLOSE drift");
#ifdef FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE
DOKAN_STATIC_ASSERT(
    DOKAN_CORE_FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE ==
        FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE,
    "DOKAN_CORE_FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE drift");
#endif
#ifdef FILE_RENAME_REPLACE_IF_EXISTS
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_REPLACE_IF_EXISTS ==
                        FILE_RENAME_REPLACE_IF_EXISTS,
                    "DOKAN_CORE_FILE_RENAME_REPLACE_IF_EXISTS drift");
#endif
#ifdef FILE_RENAME_POSIX_SEMANTICS
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_POSIX_SEMANTICS ==
                        FILE_RENAME_POSIX_SEMANTICS,
                    "DOKAN_CORE_FILE_RENAME_POSIX_SEMANTICS drift");
#endif
#ifdef FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE
DOKAN_STATIC_ASSERT(
    DOKAN_CORE_FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE ==
        FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE,
    "DOKAN_CORE_FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE drift");
#endif
#ifdef FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE
DOKAN_STATIC_ASSERT(
    DOKAN_CORE_FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE ==
        FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE,
    "DOKAN_CORE_FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE drift");
#endif
#ifdef FILE_RENAME_NO_INCREASE_AVAILABLE_SPACE
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_NO_INCREASE_AVAILABLE_SPACE ==
                        FILE_RENAME_NO_INCREASE_AVAILABLE_SPACE,
                    "DOKAN_CORE_FILE_RENAME_NO_INCREASE_AVAILABLE_SPACE drift");
#endif
#ifdef FILE_RENAME_NO_DECREASE_AVAILABLE_SPACE
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_NO_DECREASE_AVAILABLE_SPACE ==
                        FILE_RENAME_NO_DECREASE_AVAILABLE_SPACE,
                    "DOKAN_CORE_FILE_RENAME_NO_DECREASE_AVAILABLE_SPACE drift");
#endif
#ifdef FILE_RENAME_IGNORE_READONLY_ATTRIBUTE
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_IGNORE_READONLY_ATTRIBUTE ==
                        FILE_RENAME_IGNORE_READONLY_ATTRIBUTE,
                    "DOKAN_CORE_FILE_RENAME_IGNORE_READONLY_ATTRIBUTE drift");
#endif
#ifdef FILE_RENAME_FORCE_RESIZE_TARGET_SR
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_TARGET_SR ==
                        FILE_RENAME_FORCE_RESIZE_TARGET_SR,
                    "DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_TARGET_SR drift");
#endif
#ifdef FILE_RENAME_FORCE_RESIZE_SOURCE_SR
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_SOURCE_SR ==
                        FILE_RENAME_FORCE_RESIZE_SOURCE_SR,
                    "DOKAN_CORE_FILE_RENAME_FORCE_RESIZE_SOURCE_SR drift");
#endif
#else
#ifdef FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE
DOKAN_STATIC_ASSERT(
    DOKAN_CORE_FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE ==
        FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE,
    "DOKAN_CORE_FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE SDK drift");
#endif
#ifdef FILE_RENAME_FLAG_REPLACE_IF_EXISTS
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_REPLACE_IF_EXISTS ==
                        FILE_RENAME_FLAG_REPLACE_IF_EXISTS,
                    "DOKAN_CORE_FILE_RENAME_REPLACE_IF_EXISTS SDK drift");
#endif
#ifdef FILE_RENAME_FLAG_POSIX_SEMANTICS
DOKAN_STATIC_ASSERT(DOKAN_CORE_FILE_RENAME_POSIX_SEMANTICS ==
                        FILE_RENAME_FLAG_POSIX_SEMANTICS,
                    "DOKAN_CORE_FILE_RENAME_POSIX_SEMANTICS SDK drift");
#endif
#ifdef FILE_RENAME_FLAG_SUPPRESS_PIN_STATE_INHERITANCE
DOKAN_STATIC_ASSERT(
    DOKAN_CORE_FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE ==
        FILE_RENAME_FLAG_SUPPRESS_PIN_STATE_INHERITANCE,
    "DOKAN_CORE_FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE SDK drift");
#endif
#endif
