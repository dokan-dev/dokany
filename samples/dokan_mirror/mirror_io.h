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
 * mirror_io.h - Handle context, SRWLOCK lifetime, and NT I/O helpers
 *
 * Layer: NTFS backend plumbing.
 *
 * Encapsulates per-open backing handle state (MIRROR_HANDLE_CONTEXT), mount-
 * lifetime backend state (MirrorInitIo / MirrorShutdownIo cached /p root
 * handle), SRWLOCK lifetime synchronization between concurrent I/O callbacks
 * and MirrorCleanup, async-safe directory query and OVERLAPPED NT/Win32 I/O
 * helpers, caller-impersonated transient handle opens (delegating
 * impersonation, identity checks, and execute-only SEC_IMAGE SE_BACKUP_NAME
 * reads to mirror_security.*), NoBuffering bounce buffer allocation, and
 * read-only directory emptiness probing.
 */

#ifndef MIRROR_IO_H_
#define MIRROR_IO_H_

#include "mirror_security.h"

#define MIRROR_DIR_ENUM_BUFFER_SIZE 65536U
#define MIRROR_STREAM_INITIAL_BUFFER_SIZE 4096U
#define MIRROR_STREAM_MAX_BUFFER_SIZE (16U * 1024U * 1024U)

// Per-open context stored in DokanFileInfo->Context.
// Handle is closed synchronously in MirrorCleanup (preserving NTFS share-mode
// semantics) under exclusive HandleLock, while the struct itself stays alive
// until MirrorCloseFile so post-cleanup PagingIo never observes a freed
// pointer or races a reused handle value.
typedef struct _MIRROR_HANDLE_CONTEXT {
  // Shared by I/O callbacks; exclusive in MirrorCleanup and synchronous
  // non-paging append writes (pairing WriteFile with FilePositionInformation).
  SRWLOCK HandleLock;
  HANDLE Handle;  // Backing NTFS handle (INVALID_HANDLE_VALUE post-Cleanup).
  // Effective-only requestor token snapshot captured in MirrorCreateFile when
  // /p is enabled (INVALID_HANDLE_VALUE otherwise). Immutable after creation
  // and closed in MirrorCloseFile so post-cleanup callbacks can still
  // impersonate safely.
  HANDLE OpenerToken;
  // Backing NTFS object identity captured on the opened handle in
  // MirrorCreateFile via FileIdInformation. Immutable after creation and used
  // to verify transient PagingIo writes, EOF clamps, and execute-only SEC_IMAGE
  // SE_BACKUP_NAME reads against path or rename swaps.
  BOOL HasFileIdentity;
  MIRROR_NT_FILE_ID_INFORMATION FileIdentity;
  BOOL IsDirectory;
  BOOL Synchronous;  // TRUE if opened with FILE_SYNCHRONOUS_IO_*.
  BOOL NoBuffering;  // TRUE if opened with FILE_NO_INTERMEDIATE_BUFFERING.
  BOOL ExecuteOnly;  // TRUE if FILE_EXECUTE without FILE_READ_DATA.
  // Non-zero while per-handle FILE_DELETE_ON_CLOSE remains armed (cleared via
  // InterlockedExchange when FILE_DISPOSITION_ON_CLOSE succeeds without
  // FILE_DISPOSITION_DELETE).
  volatile LONG OpenedDeleteOnClose;
} MIRROR_HANDLE_CONTEXT, *PMIRROR_HANDLE_CONTEXT;

static __inline HANDLE MirrorGetOpenerToken(
    _In_opt_ const MIRROR_HANDLE_CONTEXT *Ctx) {
  return (Ctx != NULL) ? Ctx->OpenerToken : INVALID_HANDLE_VALUE;
}

PMIRROR_HANDLE_CONTEXT MirrorGetContext(
    _In_ const DOKAN_FILE_INFO *DokanFileInfo);

// Initializes NTFS backend I/O state before DokanInit / DokanMain. Under /p,
// opens and caches a backing handle to the mirrored root directory ("\\") under
// the mirror process token (pinning the startup backing root directory object
// for the mount lifetime) so FileRenameInformation can pass RootDirectory with
// a root-relative path instead of relying on an impersonated thread's
// DosDevices map. Returns a failure NTSTATUS if the /p root open fails.
NTSTATUS MirrorInitIo(void);

// Releases NTFS backend I/O state (closing the cached backing root directory
// handle, if open) after DokanMain / DokanShutdown returns.
VOID MirrorShutdownIo(void);

// Returns the cached backing root directory handle (INVALID_HANDLE_VALUE when
// /p is not enabled). Immutable during DokanMain.
HANDLE MirrorGetRootDirectoryHandle(void);

// Encodes NTFS AllocationSize for Dokan: returns DOKAN_ALLOCATION_SIZE_ZERO
// when an NTFS resident/sparse file has AllocationSize == 0 with EndOfFile > 0
// so dokan3.dll does not treat 0 as "auto-align EndOfFile".
LARGE_INTEGER MirrorEncodeAllocationSize(_In_ LARGE_INTEGER AllocationSize,
                                         _In_ LARGE_INTEGER EndOfFile);

// Returns TRUE when a status code indicates an information class is not
// supported by the host OS or remote filesystem.
BOOL MirrorIsUnsupportedInfoClassStatus(_In_ NTSTATUS Status);

// Returns the power-of-two alignment threshold (at least 4096, or
// DokanOptions->SectorSize rounded up to a power of two when larger) used for
// NoBuffering bounce buffers and EOF-clamped paging-write alignment checks.
size_t MirrorGetNoBufferingBounceAlignment(
    _In_ const DOKAN_FILE_INFO *DokanFileInfo);

// Allocates an aligned bounce buffer when NoBuffering is TRUE and UserBuffer
// is not aligned to MirrorGetNoBufferingBounceAlignment. Sets *OutBounceBuf to
// NULL when no bounce buffer is needed.
NTSTATUS MirrorAllocNoBufferingBounce(_In_ const DOKAN_FILE_INFO *DokanFileInfo,
                                      _In_ BOOL NoBuffering,
                                      _In_opt_ LPCVOID UserBuffer,
                                      _In_ DWORD Length, _In_ BOOL CopyFromUser,
                                      _Out_ PVOID *OutBounceBuf);

// Async-safe NtQueryDirectoryFile wrapper.
NTSTATUS MirrorQueryDirectoryFile(_In_ HANDLE Handle, _In_ BOOL Synchronous,
                                  _Out_ PIO_STATUS_BLOCK IoStatusBlock,
                                  _Out_writes_bytes_(Length) PVOID Buffer,
                                  _In_ ULONG Length,
                                  _In_ ULONG FileInformationClass,
                                  _In_ BOOLEAN ReturnSingleEntry,
                                  _In_opt_ PUNICODE_STRING FileName,
                                  _In_ BOOLEAN RestartScan);

// Sets or clears delete disposition on a backing NTFS handle using
// FileDispositionInformationEx (class 64), falling back to legacy
// FileDispositionInformation (class 13) on unsupported builds.
NTSTATUS MirrorSetDispositionOnHandle(_In_ HANDLE Handle,
                                      _In_ ULONG DispositionFlags);

// Opens an existing backing attribute handle (FILE_READ_ATTRIBUTES,
// FILE_OPEN_REPARSE_POINT, FILE_OPEN_FOR_BACKUP_INTENT) inside an active
// MIRROR_IMPERSONATION scope. Fails closed with STATUS_ACCESS_DENIED under /p
// if Impersonation is NULL or inactive, and caps QoS to SecurityIdentification
// whenever impersonation is not active.
NTSTATUS MirrorOpenAttrHandleInScope(
    _In_ LPCWSTR FileName, _In_opt_ const MIRROR_IMPERSONATION *Impersonation,
    _Out_ PHANDLE OutHandle);

// Centralized transient verbatim NT handle openers. Under /p
// (g_ImpersonateCallerUser), enforces fail-closed caller impersonation using
// OpenerToken; in default mode, caps opens with SecurityIdentification QoS.
NTSTATUS MirrorOpenTransientNtHandle(_In_ LPCWSTR FileName,
                                     _In_opt_ HANDLE OpenerToken,
                                     _In_ ACCESS_MASK DesiredAccess,
                                     _In_ ULONG ShareAccess,
                                     _In_ ULONG CreateOptions,
                                     _Out_ PHANDLE OutHandle);

NTSTATUS MirrorOpenTransientAttrHandle(_In_ LPCWSTR FileName,
                                       _In_opt_ HANDLE OpenerToken,
                                       _Out_ PHANDLE OutHandle);

// Opens a transient verbatim read handle for PagingIo fallbacks under the
// opener's token (fail-closed under /p). Escalates to a scoped SE_BACKUP_NAME
// open verified against Ctx->FileIdentity strictly when the plain open fails
// with STATUS_ACCESS_DENIED on an execute-only handle with recorded identity.
NTSTATUS MirrorOpenTransientPagingReadHandle(
    _In_ LPCWSTR FileName, _In_opt_ const MIRROR_HANDLE_CONTEXT *Ctx,
    _Out_ PHANDLE OutHandle);

// Queries FileStandardInformation for an active context under shared
// HandleLock, falling back outside the lock to a caller-impersonated attribute
// handle (verified against Ctx->FileIdentity when IsPaging is TRUE).
NTSTATUS MirrorQueryStandardInfoForContext(
    _In_opt_ PMIRROR_HANDLE_CONTEXT Ctx, _In_ LPCWSTR FileName,
    _In_ BOOL IsPaging, _Out_ PMIRROR_NT_FILE_STANDARD_INFORMATION OutStdInfo);

// Queries FileStandardInformation via a caller-impersonated transient attribute
// handle strictly verified against Ctx->FileIdentity. Fails closed with
// STATUS_INVALID_HANDLE when Ctx->HasFileIdentity is FALSE.
NTSTATUS MirrorQueryVerifiedTransientStandardInfo(
    _In_ LPCWSTR FileName, _In_ const MIRROR_HANDLE_CONTEXT *Ctx,
    _Out_ PMIRROR_NT_FILE_STANDARD_INFORMATION OutStdInfo);

// Executes NtSetInformationFile on Ctx->Handle under shared HandleLock.
NTSTATUS MirrorSetInfoForContext(_In_opt_ PMIRROR_HANDLE_CONTEXT Ctx,
                                 _In_reads_bytes_(Length) PVOID Buffer,
                                 _In_ ULONG Length,
                                 _In_ ULONG FileInformationClass);

// Async-safe positional ReadFile / WriteFile and native NtLockFile /
// NtUnlockFile helpers.
NTSTATUS MirrorReadHandle(_In_ HANDLE Handle, _In_ BOOL Synchronous,
                          _Out_writes_bytes_(Length) PVOID Buffer,
                          _In_ DWORD Length, _Out_ LPDWORD BytesRead,
                          _In_ LONGLONG Offset);

NTSTATUS MirrorWriteHandle(_In_ HANDLE Handle, _In_ BOOL Synchronous,
                           _In_reads_bytes_(Length) LPCVOID Buffer,
                           _In_ DWORD Length, _Out_ LPDWORD BytesWritten,
                           _In_ LONGLONG Offset, _In_ BOOL WriteToEndOfFile);

// Post-write metadata queried directly on the backing handle used for the
// write (before releasing HandleLock or closing a transient handle).
typedef struct _MIRROR_WRITE_OUTCOME {
  DWORD BytesWritten;
  BOOL WasSynchronous;
  BOOL HasPreEof;
  LONGLONG PreEof;
  BOOL HasEndOffset;
  LONGLONG EndOffset;
  BOOL HasPostSizes;
  LARGE_INTEGER PostEndOfFile;
  LARGE_INTEGER PostAllocationSize;
  NTSTATUS PostQueryStatus;
} MIRROR_WRITE_OUTCOME, *PMIRROR_WRITE_OUTCOME;

// Records validated post-write FileStandardInformation into Outcome. On an
// append whose EndOffset was not already obtained from FilePositionInformation
// (for example, a SYNCHRONIZE-denied async handle where WasSynchronous is
// FALSE), falls back to StdInfo->EndOfFile; if a concurrent truncation shrank
// EOF below BytesWritten on an async handle, clamps EndOffset to BytesWritten
// so an already-committed append is not reported as failed (async handles do
// not advance CurrentByteOffset).
VOID MirrorRecordPostWriteStandardInfo(
    _In_ const MIRROR_NT_FILE_STANDARD_INFORMATION *StdInfo,
    _In_ BOOL WriteToEndOfFile, _Inout_ PMIRROR_WRITE_OUTCOME Outcome);

// Runs MirrorWriteHandle and, for non-paging writes, captures pre-write EOF
// (non-append only), synchronous append FilePositionInformation (caller must
// hold exclusive access to Handle so CurrentByteOffset cannot move between the
// write and the query), and post-write FileStandardInformation directly on
// Handle (used as the best-effort append EndOffset fallback when Synchronous is
// FALSE; if both post-write queries fail, MirrorWriteFile returns that error
// even though the backing write already completed).
NTSTATUS MirrorWriteAndQueryHandle(_In_ HANDLE Handle, _In_ BOOL Synchronous,
                                   _In_ BOOL IsPaging,
                                   _In_reads_bytes_(Length) LPCVOID Buffer,
                                   _In_ DWORD Length, _In_ LONGLONG Offset,
                                   _In_ BOOL WriteToEndOfFile,
                                   _Out_ PMIRROR_WRITE_OUTCOME OutOutcome);

// Opens a transient buffered write handle under the opener's token (verified
// against Ctx->FileIdentity when IsPaging is TRUE), performs
// MirrorWriteAndQueryHandle, and closes it. *OpenedHandle distinguishes open
// failure from write failure.
NTSTATUS MirrorRunTransientWrite(
    _In_ LPCWSTR FileName, _In_opt_ const MIRROR_HANDLE_CONTEXT *Ctx,
    _In_ BOOL IsPaging, _In_reads_bytes_(Length) LPCVOID Buffer,
    _In_ DWORD Length, _In_ LONGLONG Offset, _In_ BOOL WriteToEndOfFile,
    _Out_ PMIRROR_WRITE_OUTCOME OutOutcome, _Out_ PBOOL OpenedHandle);

// Executes NtLockFile on Ctx->Handle under shared HandleLock, preserving the
// full unsigned 64-bit range, NT lock Key, and DOKAN_LOCK_EXCLUSIVE. Rejects
// unknown LockFlags bits with STATUS_INVALID_PARAMETER, and always passes
// FailImmediately = TRUE (even when DOKAN_LOCK_FAIL_IMMEDIATELY is clear)
// until cancellable async dispatch exists (#1386).
NTSTATUS MirrorLockHandle(_In_opt_ PMIRROR_HANDLE_CONTEXT Ctx,
                          _In_ ULONGLONG ByteOffset, _In_ ULONGLONG Length,
                          _In_ ULONG Key, _In_ ULONG LockFlags);

// Executes NtUnlockFile on Ctx->Handle under shared HandleLock, preserving the
// full unsigned 64-bit range and NT lock Key.
NTSTATUS MirrorUnlockHandle(_In_opt_ PMIRROR_HANDLE_CONTEXT Ctx,
                            _In_ ULONGLONG ByteOffset, _In_ ULONGLONG Length,
                            _In_ ULONG Key);

// Probes whether a directory has any entry other than "." and ".." using a
// dedicated transient FILE_LIST_DIRECTORY handle (impersonating OpenerToken
// under /p) and FileNamesInformation.
NTSTATUS MirrorProbeDirectoryEmpty(_In_ LPCWSTR FileName,
                                   _In_opt_ HANDLE OpenerToken,
                                   _Out_ PBOOL OutIsEmpty);

#endif  // MIRROR_IO_H_
