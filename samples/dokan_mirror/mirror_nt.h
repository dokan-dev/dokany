/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2025 Google, Inc.
  Copyright (C) 2015 - 2019 Adrien J. <liryna.stark@gmail.com> and Maxime C.
<maxime@islog.com> Copyright (C) 2007 - 2011 Hiroki Asakawa <info@dokan-dev.net>

  http://dokan-dev.github.io

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
THE SOFTWARE.
*/

/*
 * mirror_nt.h - Standalone [MS-FSCC] / WDK native NT definitions (NTFS backend)
 *
 * Layer: NTFS backend plumbing.
 *
 * The Dokan mirror sample links only against the public Dokan SDK header
 * (<dokan/dokan.h>), the Windows SDK (<winternl.h>), and ntdll.lib so it can be
 * built standalone outside the Dokan repository without internal Dokan headers.
 * Because <winternl.h> omits several [MS-FSCC] file information wire structs
 * and ntdll.lib prototypes, this header declares the minimal subset needed by
 * the NTFS backend with compile-time C_ASSERT layout checks, along with the
 * inline MirrorNtQueryInformationFile / MirrorNtSetInformationFile wrappers.
 *
 * Developers implementing a non-NTFS backend (database, cloud store, archive)
 * do not need this header, mirror_path.*, mirror_security.*, or mirror_io.*;
 * include only <dokan/dokan.h> in your own entry point and callback module.
 */

#ifndef MIRROR_NT_H_
#define MIRROR_NT_H_

// Include <dokan/dokan.h> before <winternl.h> so WIN32_NO_STATUS and
// <ntstatus.h> are configured prior to Windows SDK native definitions.
#include <dokan/dokan.h>
#include <winternl.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>

// Kernel-only oplock, object-attribute, and NT create constants from WDK
// <wdm.h> / <ntifs.h>.
#ifndef OBJ_IGNORE_IMPERSONATED_DEVICEMAP
#define OBJ_IGNORE_IMPERSONATED_DEVICEMAP 0x00000800L
#endif
#ifndef FILE_COMPLETE_IF_OPLOCKED
#define FILE_COMPLETE_IF_OPLOCKED 0x00000100
#endif
#ifndef FILE_OPEN_REQUIRING_OPLOCK
#define FILE_OPEN_REQUIRING_OPLOCK 0x00010000
#endif
#ifndef FILE_RESERVE_OPFILTER
#define FILE_RESERVE_OPFILTER 0x00100000
#endif
#ifndef FILE_VALID_OPTION_FLAGS
#define FILE_VALID_OPTION_FLAGS 0x00ffffff
#endif
#ifndef FILE_CREATED
#define FILE_CREATED 0x00000002
#endif

// [MS-FSCC] Section 2.4 FileInformationClass values.
#define MIRROR_FILE_BASIC_INFORMATION 4
#define MIRROR_FILE_STANDARD_INFORMATION 5
#define MIRROR_FILE_INTERNAL_INFORMATION 6
#define MIRROR_FILE_ACCESS_INFORMATION 8
#define MIRROR_FILE_RENAME_INFORMATION 10
#define MIRROR_FILE_NAMES_INFORMATION 12
#define MIRROR_FILE_DISPOSITION_INFORMATION 13
#define MIRROR_FILE_POSITION_INFORMATION 14
#define MIRROR_FILE_ALL_INFORMATION 18
#define MIRROR_FILE_ALLOCATION_INFORMATION 19
#define MIRROR_FILE_END_OF_FILE_INFORMATION 20
#define MIRROR_FILE_STREAM_INFORMATION 22
#define MIRROR_FILE_ATTRIBUTE_TAG_INFORMATION 35
#define MIRROR_FILE_ID_BOTH_DIR_INFORMATION 37
#define MIRROR_FILE_VALID_DATA_LENGTH_INFORMATION 39
#define MIRROR_FILE_ID_INFORMATION 59
#define MIRROR_FILE_ID_EXTD_BOTH_DIR_INFORMATION 63
#define MIRROR_FILE_DISPOSITION_INFORMATION_EX 64
#define MIRROR_FILE_RENAME_INFORMATION_EX 65
#define MIRROR_FILE_STAT_INFORMATION 68

typedef struct _MIRROR_NT_FILE_BASIC_INFORMATION {
  LARGE_INTEGER CreationTime;
  LARGE_INTEGER LastAccessTime;
  LARGE_INTEGER LastWriteTime;
  LARGE_INTEGER ChangeTime;
  ULONG FileAttributes;
} MIRROR_NT_FILE_BASIC_INFORMATION, *PMIRROR_NT_FILE_BASIC_INFORMATION;

typedef struct _MIRROR_NT_FILE_STANDARD_INFORMATION {
  LARGE_INTEGER AllocationSize;
  LARGE_INTEGER EndOfFile;
  ULONG NumberOfLinks;
  BOOLEAN DeletePending;
  BOOLEAN Directory;
} MIRROR_NT_FILE_STANDARD_INFORMATION, *PMIRROR_NT_FILE_STANDARD_INFORMATION;

typedef struct _MIRROR_NT_FILE_INTERNAL_INFORMATION {
  LARGE_INTEGER IndexNumber;
} MIRROR_NT_FILE_INTERNAL_INFORMATION;

typedef struct _MIRROR_NT_FILE_EA_INFORMATION {
  ULONG EaSize;
} MIRROR_NT_FILE_EA_INFORMATION;

typedef struct _MIRROR_NT_FILE_ACCESS_INFORMATION {
  ACCESS_MASK AccessFlags;
} MIRROR_NT_FILE_ACCESS_INFORMATION;

typedef struct _MIRROR_NT_FILE_POSITION_INFORMATION {
  LARGE_INTEGER CurrentByteOffset;
} MIRROR_NT_FILE_POSITION_INFORMATION;

typedef struct _MIRROR_NT_FILE_MODE_INFORMATION {
  ULONG Mode;
} MIRROR_NT_FILE_MODE_INFORMATION;

typedef struct _MIRROR_NT_FILE_ALIGNMENT_INFORMATION {
  ULONG AlignmentRequirement;
} MIRROR_NT_FILE_ALIGNMENT_INFORMATION;

typedef struct _MIRROR_NT_FILE_NAME_INFORMATION {
  ULONG FileNameLength;
  WCHAR FileName[1];
} MIRROR_NT_FILE_NAME_INFORMATION;

typedef struct _MIRROR_NT_FILE_ALL_INFORMATION {
  MIRROR_NT_FILE_BASIC_INFORMATION BasicInformation;
  MIRROR_NT_FILE_STANDARD_INFORMATION StandardInformation;
  MIRROR_NT_FILE_INTERNAL_INFORMATION InternalInformation;
  MIRROR_NT_FILE_EA_INFORMATION EaInformation;
  MIRROR_NT_FILE_ACCESS_INFORMATION AccessInformation;
  MIRROR_NT_FILE_POSITION_INFORMATION PositionInformation;
  MIRROR_NT_FILE_MODE_INFORMATION ModeInformation;
  MIRROR_NT_FILE_ALIGNMENT_INFORMATION AlignmentInformation;
  MIRROR_NT_FILE_NAME_INFORMATION NameInformation;
} MIRROR_NT_FILE_ALL_INFORMATION, *PMIRROR_NT_FILE_ALL_INFORMATION;

typedef struct _MIRROR_NT_FILE_ATTRIBUTE_TAG_INFORMATION {
  ULONG FileAttributes;
  ULONG ReparseTag;
} MIRROR_NT_FILE_ATTRIBUTE_TAG_INFORMATION;

typedef struct _MIRROR_NT_FILE_ID_INFORMATION {
  ULONGLONG VolumeSerialNumber;
  FILE_ID_128 FileId;
} MIRROR_NT_FILE_ID_INFORMATION, *PMIRROR_NT_FILE_ID_INFORMATION;

typedef struct _MIRROR_NT_FILE_STAT_INFORMATION {
  LARGE_INTEGER FileId;
  LARGE_INTEGER CreationTime;
  LARGE_INTEGER LastAccessTime;
  LARGE_INTEGER LastWriteTime;
  LARGE_INTEGER ChangeTime;
  LARGE_INTEGER AllocationSize;
  LARGE_INTEGER EndOfFile;
  ULONG FileAttributes;
  ULONG ReparseTag;
  ULONG NumberOfLinks;
  ACCESS_MASK EffectiveAccess;
} MIRROR_NT_FILE_STAT_INFORMATION, *PMIRROR_NT_FILE_STAT_INFORMATION;

typedef struct _MIRROR_NT_FILE_ALLOCATION_INFORMATION {
  LARGE_INTEGER AllocationSize;
} MIRROR_NT_FILE_ALLOCATION_INFORMATION;

typedef struct _MIRROR_NT_FILE_END_OF_FILE_INFORMATION {
  LARGE_INTEGER EndOfFile;
} MIRROR_NT_FILE_END_OF_FILE_INFORMATION;

typedef struct _MIRROR_NT_FILE_VALID_DATA_LENGTH_INFORMATION {
  LARGE_INTEGER ValidDataLength;
} MIRROR_NT_FILE_VALID_DATA_LENGTH_INFORMATION;

typedef struct _MIRROR_NT_FILE_DISPOSITION_INFORMATION {
  BOOLEAN DeleteFile;
} MIRROR_NT_FILE_DISPOSITION_INFORMATION;

typedef struct _MIRROR_NT_FILE_DISPOSITION_INFORMATION_EX {
  ULONG Flags;
} MIRROR_NT_FILE_DISPOSITION_INFORMATION_EX;

#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4201)
#endif
typedef struct _MIRROR_NT_FILE_RENAME_INFORMATION {
  union {
    BOOLEAN ReplaceIfExists;  // FileRenameInformation (class 10)
    ULONG Flags;              // FileRenameInformationEx (class 65)
  } DUMMYUNIONNAME;
  HANDLE RootDirectory;
  ULONG FileNameLength;
  WCHAR FileName[1];
} MIRROR_NT_FILE_RENAME_INFORMATION, *PMIRROR_NT_FILE_RENAME_INFORMATION;
#ifdef _MSC_VER
#pragma warning(pop)
#endif

typedef struct _MIRROR_NT_FILE_NAMES_INFORMATION {
  ULONG NextEntryOffset;
  ULONG FileIndex;
  ULONG FileNameLength;
  WCHAR FileName[1];
} MIRROR_NT_FILE_NAMES_INFORMATION, *PMIRROR_NT_FILE_NAMES_INFORMATION;

typedef struct _MIRROR_NT_FILE_STREAM_INFORMATION {
  ULONG NextEntryOffset;
  ULONG StreamNameLength;
  LARGE_INTEGER StreamSize;
  LARGE_INTEGER StreamAllocationSize;
  WCHAR StreamName[1];
} MIRROR_NT_FILE_STREAM_INFORMATION, *PMIRROR_NT_FILE_STREAM_INFORMATION;

typedef struct _MIRROR_NT_FILE_ID_BOTH_DIR_INFORMATION {
  ULONG NextEntryOffset;
  ULONG FileIndex;
  LARGE_INTEGER CreationTime;
  LARGE_INTEGER LastAccessTime;
  LARGE_INTEGER LastWriteTime;
  LARGE_INTEGER ChangeTime;
  LARGE_INTEGER EndOfFile;
  LARGE_INTEGER AllocationSize;
  ULONG FileAttributes;
  ULONG FileNameLength;
  ULONG EaSize;
  CCHAR ShortNameLength;
  WCHAR ShortName[12];
  LARGE_INTEGER FileId;
  WCHAR FileName[1];
} MIRROR_NT_FILE_ID_BOTH_DIR_INFORMATION,
    *PMIRROR_NT_FILE_ID_BOTH_DIR_INFORMATION;

typedef struct _MIRROR_NT_FILE_ID_EXTD_BOTH_DIR_INFORMATION {
  ULONG NextEntryOffset;
  ULONG FileIndex;
  LARGE_INTEGER CreationTime;
  LARGE_INTEGER LastAccessTime;
  LARGE_INTEGER LastWriteTime;
  LARGE_INTEGER ChangeTime;
  LARGE_INTEGER EndOfFile;
  LARGE_INTEGER AllocationSize;
  ULONG FileAttributes;
  ULONG FileNameLength;
  ULONG EaSize;
  ULONG ReparsePointTag;
  FILE_ID_128 FileId;
  CCHAR ShortNameLength;
  WCHAR ShortName[12];
  WCHAR FileName[1];
} MIRROR_NT_FILE_ID_EXTD_BOTH_DIR_INFORMATION,
    *PMIRROR_NT_FILE_ID_EXTD_BOTH_DIR_INFORMATION;

// Verify exact ABI alignment against [MS-FSCC] / WDK layouts on 32-bit and
// 64-bit Windows targets.
C_ASSERT(sizeof(MIRROR_NT_FILE_BASIC_INFORMATION) == 40);
C_ASSERT(sizeof(MIRROR_NT_FILE_STANDARD_INFORMATION) == 24);
C_ASSERT(sizeof(MIRROR_NT_FILE_INTERNAL_INFORMATION) == 8);
C_ASSERT(sizeof(MIRROR_NT_FILE_ACCESS_INFORMATION) == 4);
C_ASSERT(FIELD_OFFSET(MIRROR_NT_FILE_ALL_INFORMATION, NameInformation) == 96);
C_ASSERT(sizeof(MIRROR_NT_FILE_ALL_INFORMATION) == 104);
C_ASSERT(sizeof(MIRROR_NT_FILE_ATTRIBUTE_TAG_INFORMATION) == 8);
C_ASSERT(FIELD_OFFSET(MIRROR_NT_FILE_ID_INFORMATION, FileId) == 8);
C_ASSERT(sizeof(MIRROR_NT_FILE_ID_INFORMATION) == 24);
C_ASSERT(sizeof(MIRROR_NT_FILE_STAT_INFORMATION) == 72);
C_ASSERT(sizeof(MIRROR_NT_FILE_ALLOCATION_INFORMATION) == 8);
C_ASSERT(sizeof(MIRROR_NT_FILE_END_OF_FILE_INFORMATION) == 8);
C_ASSERT(sizeof(MIRROR_NT_FILE_VALID_DATA_LENGTH_INFORMATION) == 8);
C_ASSERT(sizeof(MIRROR_NT_FILE_DISPOSITION_INFORMATION) == 1);
C_ASSERT(sizeof(MIRROR_NT_FILE_DISPOSITION_INFORMATION_EX) == 4);
C_ASSERT(FIELD_OFFSET(MIRROR_NT_FILE_RENAME_INFORMATION, ReplaceIfExists) == 0);
C_ASSERT(FIELD_OFFSET(MIRROR_NT_FILE_RENAME_INFORMATION, Flags) == 0);
C_ASSERT(FIELD_OFFSET(MIRROR_NT_FILE_RENAME_INFORMATION, RootDirectory) ==
         (sizeof(void *) == 8 ? 8 : 4));
C_ASSERT(FIELD_OFFSET(MIRROR_NT_FILE_RENAME_INFORMATION, FileName) ==
         (sizeof(void *) == 8 ? 20 : 12));
C_ASSERT(sizeof(MIRROR_NT_FILE_RENAME_INFORMATION) ==
         (sizeof(void *) == 8 ? 24 : 16));
C_ASSERT(FIELD_OFFSET(MIRROR_NT_FILE_NAMES_INFORMATION, FileName) == 12);
C_ASSERT(sizeof(MIRROR_NT_FILE_NAMES_INFORMATION) == 16);
C_ASSERT(FIELD_OFFSET(MIRROR_NT_FILE_STREAM_INFORMATION, StreamName) == 24);
C_ASSERT(sizeof(MIRROR_NT_FILE_STREAM_INFORMATION) == 32);
C_ASSERT(FIELD_OFFSET(MIRROR_NT_FILE_ID_BOTH_DIR_INFORMATION, ShortName) == 70);
C_ASSERT(FIELD_OFFSET(MIRROR_NT_FILE_ID_BOTH_DIR_INFORMATION, FileId) == 96);
C_ASSERT(FIELD_OFFSET(MIRROR_NT_FILE_ID_BOTH_DIR_INFORMATION, FileName) == 104);
C_ASSERT(sizeof(MIRROR_NT_FILE_ID_BOTH_DIR_INFORMATION) == 112);
C_ASSERT(FIELD_OFFSET(MIRROR_NT_FILE_ID_EXTD_BOTH_DIR_INFORMATION, FileId) ==
         72);
C_ASSERT(FIELD_OFFSET(MIRROR_NT_FILE_ID_EXTD_BOTH_DIR_INFORMATION, ShortName) ==
         90);
C_ASSERT(FIELD_OFFSET(MIRROR_NT_FILE_ID_EXTD_BOTH_DIR_INFORMATION, FileName) ==
         114);
C_ASSERT(sizeof(MIRROR_NT_FILE_ID_EXTD_BOTH_DIR_INFORMATION) == 120);

// Native ntdll.lib prototypes not exposed by <winternl.h>.
NTSTATUS NTAPI NtQueryInformationFile(
    _In_ HANDLE FileHandle, _Out_ PIO_STATUS_BLOCK IoStatusBlock,
    _Out_writes_bytes_(Length) PVOID FileInformation, _In_ ULONG Length,
    _In_ FILE_INFORMATION_CLASS FileInformationClass);

NTSTATUS NTAPI NtSetInformationFile(
    _In_ HANDLE FileHandle, _Out_ PIO_STATUS_BLOCK IoStatusBlock,
    _In_reads_bytes_(Length) PVOID FileInformation, _In_ ULONG Length,
    _In_ FILE_INFORMATION_CLASS FileInformationClass);

NTSTATUS NTAPI NtQueryDirectoryFile(
    _In_ HANDLE FileHandle, _In_opt_ HANDLE Event,
    _In_opt_ PIO_APC_ROUTINE ApcRoutine, _In_opt_ PVOID ApcContext,
    _Out_ PIO_STATUS_BLOCK IoStatusBlock,
    _Out_writes_bytes_(Length) PVOID FileInformation, _In_ ULONG Length,
    _In_ FILE_INFORMATION_CLASS FileInformationClass,
    _In_ BOOLEAN ReturnSingleEntry, _In_opt_ PUNICODE_STRING FileName,
    _In_ BOOLEAN RestartScan);

NTSTATUS NTAPI NtQuerySecurityObject(
    _In_ HANDLE Handle, _In_ SECURITY_INFORMATION SecurityInformation,
    _Out_writes_bytes_opt_(Length) PSECURITY_DESCRIPTOR SecurityDescriptor,
    _In_ ULONG Length, _Out_ PULONG LengthNeeded);

NTSTATUS NTAPI NtSetSecurityObject(
    _In_ HANDLE Handle, _In_ SECURITY_INFORMATION SecurityInformation,
    _In_ PSECURITY_DESCRIPTOR SecurityDescriptor);

NTSTATUS NTAPI NtLockFile(_In_ HANDLE FileHandle, _In_opt_ HANDLE Event,
                          _In_opt_ PIO_APC_ROUTINE ApcRoutine,
                          _In_opt_ PVOID ApcContext,
                          _Out_ PIO_STATUS_BLOCK IoStatusBlock,
                          _In_ PLARGE_INTEGER ByteOffset,
                          _In_ PLARGE_INTEGER Length, _In_ ULONG Key,
                          _In_ BOOLEAN FailImmediately,
                          _In_ BOOLEAN ExclusiveLock);

NTSTATUS NTAPI NtUnlockFile(_In_ HANDLE FileHandle,
                            _Out_ PIO_STATUS_BLOCK IoStatusBlock,
                            _In_ PLARGE_INTEGER ByteOffset,
                            _In_ PLARGE_INTEGER Length, _In_ ULONG Key);

// NtQueryInformationFile, NtSetInformationFile, and NtUnlockFile do not take a
// caller Event handle and wait internally in the I/O manager when a driver
// pends the IRP.
static __inline NTSTATUS MirrorNtQueryInformationFile(
    _In_ HANDLE Handle, _Out_ PIO_STATUS_BLOCK IoStatusBlock,
    _Out_writes_bytes_(Length) PVOID Buffer, _In_ ULONG Length,
    _In_ ULONG FileInformationClass) {
  ZeroMemory(IoStatusBlock, sizeof(*IoStatusBlock));
  return NtQueryInformationFile(Handle, IoStatusBlock, Buffer, Length,
                                (FILE_INFORMATION_CLASS)FileInformationClass);
}

static __inline NTSTATUS MirrorNtSetInformationFile(
    _In_ HANDLE Handle, _Out_ PIO_STATUS_BLOCK IoStatusBlock,
    _In_reads_bytes_(Length) PVOID Buffer, _In_ ULONG Length,
    _In_ ULONG FileInformationClass) {
  ZeroMemory(IoStatusBlock, sizeof(*IoStatusBlock));
  return NtSetInformationFile(Handle, IoStatusBlock, Buffer, Length,
                              (FILE_INFORMATION_CLASS)FileInformationClass);
}

#endif  // MIRROR_NT_H_
