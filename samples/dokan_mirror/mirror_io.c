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
 * mirror_io.c - Handle context, SRWLOCK lifetime, and NT I/O helpers
 *
 * Layer: NTFS backend plumbing.
 *
 * Implements mount-lifetime backend state (MirrorInitIo / MirrorShutdownIo
 * cached /p root handle), async-safe directory querying
 * (MirrorQueryDirectoryFile), caller-impersonated transient handle opens (with
 * FileIdInformation verification for PagingIo writes, EOF clamps, and
 * execute-only SEC_IMAGE SE_BACKUP_NAME reads), async-safe OVERLAPPED
 * completion across ReadFile / WriteFile, native NtLockFile / NtUnlockFile
 * byte-range locking (preserving unsigned 64-bit ranges, Key, and
 * DOKAN_LOCK_EXCLUSIVE, always non-blocking until #1386),
 * NoBuffering bounce buffer allocation, and read-only transient directory
 * emptiness probing.
 */

#include "mirror_io.h"
#include "mirror.h"
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <winbase.h>

#define MIRROR_SHARE_ALL \
  (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)
#define MIRROR_ATTR_OPEN_ACCESS (FILE_READ_ATTRIBUTES | SYNCHRONIZE)
#define MIRROR_ATTR_OPEN_OPTIONS                           \
  (FILE_OPEN_FOR_BACKUP_INTENT | FILE_OPEN_REPARSE_POINT | \
   FILE_SYNCHRONOUS_IO_NONALERT)

static HANDLE gRootDirHandle = INVALID_HANDLE_VALUE;

NTSTATUS MirrorInitIo(void) {
  if (!g_ImpersonateCallerUser) {
    return STATUS_SUCCESS;
  }
  return MirrorOpenExistingHandle(
      L"\\", MIRROR_ATTR_OPEN_ACCESS, MIRROR_SHARE_ALL,
      FILE_DIRECTORY_FILE | FILE_OPEN_FOR_BACKUP_INTENT |
          FILE_SYNCHRONOUS_IO_NONALERT,
      /*UseIdentificationQos=*/TRUE, &gRootDirHandle);
}

VOID MirrorShutdownIo(void) {
  if (MirrorIsValidHandle(gRootDirHandle)) {
    NtClose(gRootDirHandle);
    gRootDirHandle = INVALID_HANDLE_VALUE;
  }
}

HANDLE MirrorGetRootDirectoryHandle(void) { return gRootDirHandle; }

PMIRROR_HANDLE_CONTEXT MirrorGetContext(
    _In_ const DOKAN_FILE_INFO *DokanFileInfo) {
  if (DokanFileInfo == NULL || DokanFileInfo->Context == 0) {
    return NULL;
  }
  return (PMIRROR_HANDLE_CONTEXT)(ULONG_PTR)DokanFileInfo->Context;
}

LARGE_INTEGER MirrorEncodeAllocationSize(_In_ LARGE_INTEGER AllocationSize,
                                         _In_ LARGE_INTEGER EndOfFile) {
  if (AllocationSize.QuadPart == 0 && EndOfFile.QuadPart > 0) {
    LARGE_INTEGER zeroSentinel;
    zeroSentinel.QuadPart = DOKAN_ALLOCATION_SIZE_ZERO;
    return zeroSentinel;
  }
  return AllocationSize;
}

BOOL MirrorIsUnsupportedInfoClassStatus(_In_ NTSTATUS Status) {
  switch (Status) {
    case STATUS_INVALID_INFO_CLASS:
    case STATUS_NOT_SUPPORTED:
    case STATUS_INVALID_PARAMETER:
    case STATUS_INVALID_DEVICE_REQUEST:
    case STATUS_NOT_IMPLEMENTED:
      return TRUE;
    default:
      return FALSE;
  }
}

size_t MirrorGetNoBufferingBounceAlignment(
    _In_ const DOKAN_FILE_INFO *DokanFileInfo) {
  size_t align = 4096;
  if (DokanFileInfo != NULL && DokanFileInfo->DokanOptions != NULL &&
      DokanFileInfo->DokanOptions->SectorSize > align) {
    align = (size_t)DokanFileInfo->DokanOptions->SectorSize;
  }
  if ((align & (align - 1)) != 0) {
    size_t pow2 = 4096;
    while (pow2 < align && pow2 <= (SIZE_MAX / 2)) {
      pow2 <<= 1;
    }
    align = pow2;
  }
  return align;
}

NTSTATUS MirrorAllocNoBufferingBounce(_In_ const DOKAN_FILE_INFO *DokanFileInfo,
                                      _In_ BOOL NoBuffering,
                                      _In_opt_ LPCVOID UserBuffer,
                                      _In_ DWORD Length, _In_ BOOL CopyFromUser,
                                      _Out_ PVOID *OutBounceBuf) {
  *OutBounceBuf = NULL;
  if (!NoBuffering || Length == 0 || UserBuffer == NULL) {
    return STATUS_SUCCESS;
  }

  size_t align = MirrorGetNoBufferingBounceAlignment(DokanFileInfo);
  if (((uintptr_t)UserBuffer & (align - 1)) == 0) {
    return STATUS_SUCCESS;
  }

  PVOID bounce = _aligned_malloc(Length, align);
  if (bounce == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  if (CopyFromUser) {
    memcpy(bounce, UserBuffer, Length);
  }
  *OutBounceBuf = bounce;
  return STATUS_SUCCESS;
}

NTSTATUS MirrorQueryDirectoryFile(_In_ HANDLE Handle, _In_ BOOL Synchronous,
                                  _Out_ PIO_STATUS_BLOCK IoStatusBlock,
                                  _Out_writes_bytes_(Length) PVOID Buffer,
                                  _In_ ULONG Length,
                                  _In_ ULONG FileInformationClass,
                                  _In_ BOOLEAN ReturnSingleEntry,
                                  _In_opt_ PUNICODE_STRING FileName,
                                  _In_ BOOLEAN RestartScan) {
  ZeroMemory(IoStatusBlock, sizeof(*IoStatusBlock));
  HANDLE event = NULL;
  if (!Synchronous) {
    event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (event == NULL) {
      return DokanNtStatusFromWin32(GetLastError());
    }
  }

  NTSTATUS status =
      NtQueryDirectoryFile(Handle, event, NULL, NULL, IoStatusBlock, Buffer,
                           Length, (FILE_INFORMATION_CLASS)FileInformationClass,
                           ReturnSingleEntry, FileName, RestartScan);
  if (status == STATUS_PENDING) {
    NTSTATUS waitStatus =
        NtWaitForSingleObject(event != NULL ? event : Handle, FALSE, NULL);
    if (!NT_SUCCESS(waitStatus)) {
      status = waitStatus;
    } else {
      status = IoStatusBlock->Status;
    }
  }

  if (event != NULL) {
    CloseHandle(event);
  }
  return status;
}

NTSTATUS MirrorSetDispositionOnHandle(_In_ HANDLE Handle,
                                      _In_ ULONG DispositionFlags) {
  IO_STATUS_BLOCK iosb;
  MIRROR_NT_FILE_DISPOSITION_INFORMATION_EX exInfo;
  exInfo.Flags = DispositionFlags;
  NTSTATUS status =
      MirrorNtSetInformationFile(Handle, &iosb, &exInfo, sizeof(exInfo),
                                 MIRROR_FILE_DISPOSITION_INFORMATION_EX);
  // Legacy FileDispositionInformation cannot change per-handle
  // FILE_DELETE_ON_CLOSE state, so do not fall back when
  // FILE_DISPOSITION_ON_CLOSE is requested (for example on Windows Server 2016
  // backing NTFS, where FILE_DISPOSITION_ON_CLOSE is unsupported).
  if (MirrorIsUnsupportedInfoClassStatus(status) &&
      (DispositionFlags & FILE_DISPOSITION_ON_CLOSE) == 0) {
    MIRROR_NT_FILE_DISPOSITION_INFORMATION legacyInfo;
    legacyInfo.DeleteFile =
        (BOOLEAN)((DispositionFlags & FILE_DISPOSITION_DELETE) != 0);
    status = MirrorNtSetInformationFile(Handle, &iosb, &legacyInfo,
                                        sizeof(legacyInfo),
                                        MIRROR_FILE_DISPOSITION_INFORMATION);
  }
  return status;
}

NTSTATUS MirrorOpenTransientNtHandle(_In_ LPCWSTR FileName,
                                     _In_opt_ HANDLE OpenerToken,
                                     _In_ ACCESS_MASK DesiredAccess,
                                     _In_ ULONG ShareAccess,
                                     _In_ ULONG CreateOptions,
                                     _Out_ PHANDLE OutHandle) {
  *OutHandle = INVALID_HANDLE_VALUE;

  MIRROR_IMPERSONATION imp;
  NTSTATUS impStatus = MirrorBeginImpersonation(OpenerToken, &imp);
  if (!NT_SUCCESS(impStatus)) {
    return impStatus;
  }

  NTSTATUS status = MirrorOpenExistingHandle(
      FileName, DesiredAccess, ShareAccess, CreateOptions,
      /*UseIdentificationQos=*/!g_ImpersonateCallerUser, OutHandle);
  MirrorEndImpersonation(&imp);
  return status;
}

NTSTATUS MirrorOpenAttrHandleInScope(
    _In_ LPCWSTR FileName, _In_opt_ const MIRROR_IMPERSONATION *Impersonation,
    _Out_ PHANDLE OutHandle) {
  *OutHandle = INVALID_HANDLE_VALUE;
  BOOL active = Impersonation != NULL && Impersonation->Active;
  if (g_ImpersonateCallerUser && !active) {
    return STATUS_ACCESS_DENIED;
  }
  return MirrorOpenExistingHandle(FileName, MIRROR_ATTR_OPEN_ACCESS,
                                  MIRROR_SHARE_ALL, MIRROR_ATTR_OPEN_OPTIONS,
                                  /*UseIdentificationQos=*/!active, OutHandle);
}

NTSTATUS MirrorOpenTransientAttrHandle(_In_ LPCWSTR FileName,
                                       _In_opt_ HANDLE OpenerToken,
                                       _Out_ PHANDLE OutHandle) {
  return MirrorOpenTransientNtHandle(FileName, OpenerToken,
                                     MIRROR_ATTR_OPEN_ACCESS, MIRROR_SHARE_ALL,
                                     MIRROR_ATTR_OPEN_OPTIONS, OutHandle);
}

NTSTATUS MirrorOpenTransientPagingReadHandle(
    _In_ LPCWSTR FileName, _In_opt_ const MIRROR_HANDLE_CONTEXT *Ctx,
    _Out_ PHANDLE OutHandle) {
  *OutHandle = INVALID_HANDLE_VALUE;

  MIRROR_IMPERSONATION imp;
  NTSTATUS impStatus =
      MirrorBeginImpersonation(MirrorGetOpenerToken(Ctx), &imp);
  if (!NT_SUCCESS(impStatus)) {
    return impStatus;
  }

  HANDLE handle = INVALID_HANDLE_VALUE;
  NTSTATUS status = MirrorOpenExistingHandle(
      FileName, FILE_READ_DATA | SYNCHRONIZE, MIRROR_SHARE_ALL,
      FILE_SYNCHRONOUS_IO_NONALERT,
      /*UseIdentificationQos=*/!g_ImpersonateCallerUser, &handle);
  MirrorEndImpersonation(&imp);
  if (NT_SUCCESS(status)) {
    *OutHandle = handle;
    return STATUS_SUCCESS;
  }

  if (status == STATUS_ACCESS_DENIED && Ctx != NULL && Ctx->ExecuteOnly &&
      Ctx->HasFileIdentity) {
    NTSTATUS backupStatus = MirrorOpenScopedBackupReadHandle(
        FileName, &Ctx->FileIdentity, OutHandle);
    if (NT_SUCCESS(backupStatus)) {
      return STATUS_SUCCESS;
    }
  }
  return status;
}

static NTSTATUS MirrorOpenVerifiedCallerHandle(
    _In_ LPCWSTR FileName, _In_opt_ const MIRROR_HANDLE_CONTEXT *Ctx,
    _In_ ACCESS_MASK DesiredAccess, _In_ ULONG ShareAccess,
    _In_ ULONG CreateOptions, _Out_ PHANDLE OutHandle) {
  *OutHandle = INVALID_HANDLE_VALUE;

  HANDLE handle = INVALID_HANDLE_VALUE;
  NTSTATUS status = MirrorOpenTransientNtHandle(
      FileName, MirrorGetOpenerToken(Ctx), DesiredAccess, ShareAccess,
      CreateOptions, &handle);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  if (Ctx != NULL && Ctx->HasFileIdentity &&
      !MirrorVerifyFileIdentity(handle, &Ctx->FileIdentity)) {
    MirrorDbgPrint(
        L"\tTransient handle identity mismatch; rejecting write/query\n");
    NtClose(handle);
    return STATUS_FILE_DELETED;
  }
  *OutHandle = handle;
  return STATUS_SUCCESS;
}

NTSTATUS MirrorQueryStandardInfoForContext(
    _In_opt_ PMIRROR_HANDLE_CONTEXT Ctx, _In_ LPCWSTR FileName,
    _In_ BOOL IsPaging, _Out_ PMIRROR_NT_FILE_STANDARD_INFORMATION OutStdInfo) {
  ZeroMemory(OutStdInfo, sizeof(*OutStdInfo));
  IO_STATUS_BLOCK iosb;
  NTSTATUS status = STATUS_INVALID_HANDLE;
  BOOL triedLive = FALSE;

  if (Ctx != NULL) {
    AcquireSRWLockShared(&Ctx->HandleLock);
    if (MirrorIsValidHandle(Ctx->Handle)) {
      status = MirrorNtQueryInformationFile(Ctx->Handle, &iosb, OutStdInfo,
                                            sizeof(*OutStdInfo),
                                            MIRROR_FILE_STANDARD_INFORMATION);
      triedLive = TRUE;
    }
    ReleaseSRWLockShared(&Ctx->HandleLock);
    if (triedLive && status != STATUS_ACCESS_DENIED) {
      return status;
    }
  }

  HANDLE transient = INVALID_HANDLE_VALUE;
  if (IsPaging) {
    status = MirrorOpenVerifiedCallerHandle(
        FileName, Ctx, MIRROR_ATTR_OPEN_ACCESS, MIRROR_SHARE_ALL,
        FILE_OPEN_FOR_BACKUP_INTENT | FILE_SYNCHRONOUS_IO_NONALERT, &transient);
  } else {
    status = MirrorOpenTransientAttrHandle(FileName, MirrorGetOpenerToken(Ctx),
                                           &transient);
  }
  if (!NT_SUCCESS(status)) {
    return status;
  }

  status = MirrorNtQueryInformationFile(transient, &iosb, OutStdInfo,
                                        sizeof(*OutStdInfo),
                                        MIRROR_FILE_STANDARD_INFORMATION);
  NtClose(transient);
  return status;
}

NTSTATUS MirrorQueryVerifiedTransientStandardInfo(
    _In_ LPCWSTR FileName, _In_ const MIRROR_HANDLE_CONTEXT *Ctx,
    _Out_ PMIRROR_NT_FILE_STANDARD_INFORMATION OutStdInfo) {
  ZeroMemory(OutStdInfo, sizeof(*OutStdInfo));
  if (!Ctx->HasFileIdentity) {
    return STATUS_INVALID_HANDLE;
  }
  HANDLE transient = INVALID_HANDLE_VALUE;
  NTSTATUS status = MirrorOpenVerifiedCallerHandle(
      FileName, Ctx, MIRROR_ATTR_OPEN_ACCESS, MIRROR_SHARE_ALL,
      FILE_OPEN_FOR_BACKUP_INTENT | FILE_SYNCHRONOUS_IO_NONALERT, &transient);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  IO_STATUS_BLOCK iosb;
  status = MirrorNtQueryInformationFile(transient, &iosb, OutStdInfo,
                                        sizeof(*OutStdInfo),
                                        MIRROR_FILE_STANDARD_INFORMATION);
  NtClose(transient);
  return status;
}

NTSTATUS MirrorSetInfoForContext(_In_opt_ PMIRROR_HANDLE_CONTEXT Ctx,
                                 _In_reads_bytes_(Length) PVOID Buffer,
                                 _In_ ULONG Length,
                                 _In_ ULONG FileInformationClass) {
  if (Ctx == NULL) {
    return STATUS_INVALID_HANDLE;
  }

  NTSTATUS status = STATUS_INVALID_HANDLE;
  AcquireSRWLockShared(&Ctx->HandleLock);
  if (MirrorIsValidHandle(Ctx->Handle)) {
    IO_STATUS_BLOCK iosb;
    status = MirrorNtSetInformationFile(Ctx->Handle, &iosb, Buffer, Length,
                                        FileInformationClass);
  }
  ReleaseSRWLockShared(&Ctx->HandleLock);
  return status;
}

static NTSTATUS MirrorInitOverlapped(_In_ BOOL Synchronous,
                                     _In_ DWORD OffsetLow,
                                     _In_ DWORD OffsetHigh,
                                     _Out_ LPOVERLAPPED Overlapped) {
  ZeroMemory(Overlapped, sizeof(*Overlapped));
  Overlapped->Offset = OffsetLow;
  Overlapped->OffsetHigh = OffsetHigh;
  if (!Synchronous) {
    Overlapped->hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (Overlapped->hEvent == NULL) {
      return DokanNtStatusFromWin32(GetLastError());
    }
  }
  return STATUS_SUCCESS;
}

// Completes a synchronous or overlapped Win32 file I/O call (ReadFile or
// WriteFile) and unconditionally closes any local waitable event created by
// MirrorInitOverlapped.
static NTSTATUS MirrorFinishOverlappedIo(
    _In_ HANDLE Handle, _In_ BOOL Synchronous, _Inout_ LPOVERLAPPED Overlapped,
    _In_ BOOL IoSucceeded, _In_ DWORD ImmediateError, _In_ BOOL MapEof,
    _Inout_opt_ LPDWORD BytesTransferred) {
  DWORD finalErr = ERROR_SUCCESS;

  if (Synchronous) {
    if (!IoSucceeded) {
      finalErr = ImmediateError;
    }
  } else if ((IoSucceeded && BytesTransferred != NULL) ||
             (!IoSucceeded && ImmediateError == ERROR_IO_PENDING)) {
    DWORD transferred = 0;
    if (!GetOverlappedResult(Handle, Overlapped, &transferred, TRUE)) {
      finalErr = GetLastError();
    } else if (BytesTransferred != NULL) {
      *BytesTransferred = transferred;
    }
  } else if (!IoSucceeded) {
    finalErr = ImmediateError;
  }

  if (Overlapped->hEvent != NULL) {
    CloseHandle(Overlapped->hEvent);
    Overlapped->hEvent = NULL;
  }

  if (finalErr == ERROR_SUCCESS) {
    return STATUS_SUCCESS;
  }
  if (MapEof && finalErr == ERROR_HANDLE_EOF) {
    if (BytesTransferred != NULL) {
      *BytesTransferred = 0;
    }
    return STATUS_END_OF_FILE;
  }
  return DokanNtStatusFromWin32(finalErr);
}

NTSTATUS MirrorReadHandle(_In_ HANDLE Handle, _In_ BOOL Synchronous,
                          _Out_writes_bytes_(Length) PVOID Buffer,
                          _In_ DWORD Length, _Out_ LPDWORD BytesRead,
                          _In_ LONGLONG Offset) {
  *BytesRead = 0;
  ULARGE_INTEGER uOffset;
  uOffset.QuadPart = (ULONGLONG)Offset;
  OVERLAPPED ov;
  NTSTATUS initStatus =
      MirrorInitOverlapped(Synchronous, uOffset.LowPart, uOffset.HighPart, &ov);
  if (!NT_SUCCESS(initStatus)) {
    return initStatus;
  }

  BOOL ok =
      ReadFile(Handle, Buffer, Length, Synchronous ? BytesRead : NULL, &ov);
  DWORD error = ok ? ERROR_SUCCESS : GetLastError();
  return MirrorFinishOverlappedIo(Handle, Synchronous, &ov, ok, error, TRUE,
                                  BytesRead);
}

NTSTATUS MirrorWriteHandle(_In_ HANDLE Handle, _In_ BOOL Synchronous,
                           _In_reads_bytes_(Length) LPCVOID Buffer,
                           _In_ DWORD Length, _Out_ LPDWORD BytesWritten,
                           _In_ LONGLONG Offset, _In_ BOOL WriteToEndOfFile) {
  *BytesWritten = 0;
  DWORD offLow = 0xFFFFFFFFUL;
  DWORD offHigh = 0xFFFFFFFFUL;
  if (!WriteToEndOfFile) {
    ULARGE_INTEGER uOffset;
    uOffset.QuadPart = (ULONGLONG)Offset;
    offLow = uOffset.LowPart;
    offHigh = uOffset.HighPart;
  }
  OVERLAPPED ov;
  NTSTATUS initStatus = MirrorInitOverlapped(Synchronous, offLow, offHigh, &ov);
  if (!NT_SUCCESS(initStatus)) {
    return initStatus;
  }

  BOOL ok =
      WriteFile(Handle, Buffer, Length, Synchronous ? BytesWritten : NULL, &ov);
  DWORD error = ok ? ERROR_SUCCESS : GetLastError();
  return MirrorFinishOverlappedIo(Handle, Synchronous, &ov, ok, error, FALSE,
                                  BytesWritten);
}

VOID MirrorRecordPostWriteStandardInfo(
    _In_ const MIRROR_NT_FILE_STANDARD_INFORMATION *StdInfo,
    _In_ BOOL WriteToEndOfFile, _Inout_ PMIRROR_WRITE_OUTCOME Outcome) {
  if (StdInfo->EndOfFile.QuadPart < 0 || StdInfo->AllocationSize.QuadPart < 0) {
    return;
  }
  Outcome->HasPostSizes = TRUE;
  Outcome->PostEndOfFile = StdInfo->EndOfFile;
  Outcome->PostAllocationSize = StdInfo->AllocationSize;
  if (!WriteToEndOfFile || Outcome->HasEndOffset) {
    return;
  }
  const LONGLONG minEndOffset = (LONGLONG)Outcome->BytesWritten;
  if (StdInfo->EndOfFile.QuadPart >= minEndOffset) {
    Outcome->HasEndOffset = TRUE;
    Outcome->EndOffset = StdInfo->EndOfFile.QuadPart;
  } else if (!Outcome->WasSynchronous) {
    // A concurrent truncation shrank EOF below the already-committed async
    // append. Its true end offset was at least BytesWritten, and async handles
    // do not advance CurrentByteOffset, so clamp instead of reporting failure
    // after committing bytes to backing NTFS.
    Outcome->HasEndOffset = TRUE;
    Outcome->EndOffset = minEndOffset;
  }
}

NTSTATUS MirrorWriteAndQueryHandle(_In_ HANDLE Handle, _In_ BOOL Synchronous,
                                   _In_ BOOL IsPaging,
                                   _In_reads_bytes_(Length) LPCVOID Buffer,
                                   _In_ DWORD Length, _In_ LONGLONG Offset,
                                   _In_ BOOL WriteToEndOfFile,
                                   _Out_ PMIRROR_WRITE_OUTCOME OutOutcome) {
  ZeroMemory(OutOutcome, sizeof(*OutOutcome));
  OutOutcome->WasSynchronous = Synchronous;
  IO_STATUS_BLOCK iosb;
  if (!IsPaging && !WriteToEndOfFile && Length > 0) {
    MIRROR_NT_FILE_STANDARD_INFORMATION preStd;
    ZeroMemory(&preStd, sizeof(preStd));
    if (NT_SUCCESS(
            MirrorNtQueryInformationFile(Handle, &iosb, &preStd, sizeof(preStd),
                                         MIRROR_FILE_STANDARD_INFORMATION)) &&
        preStd.EndOfFile.QuadPart >= 0) {
      OutOutcome->HasPreEof = TRUE;
      OutOutcome->PreEof = preStd.EndOfFile.QuadPart;
    }
  }

  NTSTATUS status =
      MirrorWriteHandle(Handle, Synchronous, Buffer, Length,
                        &OutOutcome->BytesWritten, Offset, WriteToEndOfFile);
  if (!NT_SUCCESS(status) || IsPaging || OutOutcome->BytesWritten == 0) {
    return status;
  }

  // On a synchronous backing handle, NTFS updates CurrentByteOffset to the
  // exact resolved append end offset, and FilePositionInformation requires no
  // FILE_READ_ATTRIBUTES right (supporting FILE_APPEND_DATA-only handles).
  if (WriteToEndOfFile && Synchronous) {
    MIRROR_NT_FILE_POSITION_INFORMATION posInfo;
    ZeroMemory(&posInfo, sizeof(posInfo));
    if (NT_SUCCESS(MirrorNtQueryInformationFile(
            Handle, &iosb, &posInfo, sizeof(posInfo),
            MIRROR_FILE_POSITION_INFORMATION)) &&
        posInfo.CurrentByteOffset.QuadPart >=
            (LONGLONG)OutOutcome->BytesWritten) {
      OutOutcome->HasEndOffset = TRUE;
      OutOutcome->EndOffset = posInfo.CurrentByteOffset.QuadPart;
    }
  }

  MIRROR_NT_FILE_STANDARD_INFORMATION postStd;
  ZeroMemory(&postStd, sizeof(postStd));
  OutOutcome->PostQueryStatus =
      MirrorNtQueryInformationFile(Handle, &iosb, &postStd, sizeof(postStd),
                                   MIRROR_FILE_STANDARD_INFORMATION);
  if (NT_SUCCESS(OutOutcome->PostQueryStatus)) {
    MirrorRecordPostWriteStandardInfo(&postStd, WriteToEndOfFile, OutOutcome);
  }
  return status;
}

NTSTATUS MirrorRunTransientWrite(
    _In_ LPCWSTR FileName, _In_opt_ const MIRROR_HANDLE_CONTEXT *Ctx,
    _In_ BOOL IsPaging, _In_reads_bytes_(Length) LPCVOID Buffer,
    _In_ DWORD Length, _In_ LONGLONG Offset, _In_ BOOL WriteToEndOfFile,
    _Out_ PMIRROR_WRITE_OUTCOME OutOutcome, _Out_ PBOOL OpenedHandle) {
  ZeroMemory(OutOutcome, sizeof(*OutOutcome));
  *OpenedHandle = FALSE;

  HANDLE transientHandle = INVALID_HANDLE_VALUE;
  NTSTATUS openStatus;
  if (IsPaging) {
    openStatus = MirrorOpenVerifiedCallerHandle(
        FileName, Ctx, FILE_WRITE_DATA | SYNCHRONIZE, MIRROR_SHARE_ALL,
        FILE_SYNCHRONOUS_IO_NONALERT, &transientHandle);
  } else {
    const ACCESS_MASK access =
        (WriteToEndOfFile ? FILE_APPEND_DATA : FILE_WRITE_DATA) | SYNCHRONIZE;
    openStatus = MirrorOpenTransientNtHandle(
        FileName, MirrorGetOpenerToken(Ctx), access, MIRROR_SHARE_ALL,
        FILE_SYNCHRONOUS_IO_NONALERT, &transientHandle);
    if (WriteToEndOfFile && openStatus == STATUS_ACCESS_DENIED) {
      openStatus = MirrorOpenTransientNtHandle(
          FileName, MirrorGetOpenerToken(Ctx), FILE_WRITE_DATA | SYNCHRONIZE,
          MIRROR_SHARE_ALL, FILE_SYNCHRONOUS_IO_NONALERT, &transientHandle);
    }
  }
  if (!NT_SUCCESS(openStatus)) {
    return openStatus;
  }

  *OpenedHandle = TRUE;
  NTSTATUS writeStatus = MirrorWriteAndQueryHandle(
      transientHandle, /*Synchronous=*/TRUE, IsPaging, Buffer, Length, Offset,
      WriteToEndOfFile, OutOutcome);
  NtClose(transientHandle);
  return writeStatus;
}

static LARGE_INTEGER MirrorLargeIntegerFromU64(_In_ ULONGLONG Value) {
  LARGE_INTEGER out;
  // Copy raw bits so values >= 2^63 avoid implementation-defined signed casts.
  memcpy(&out.QuadPart, &Value, sizeof(Value));
  return out;
}

static NTSTATUS MirrorNtLockFile(_In_ HANDLE Handle, _In_ BOOL Synchronous,
                                 _In_ ULONGLONG ByteOffset,
                                 _In_ ULONGLONG Length, _In_ ULONG Key,
                                 _In_ BOOLEAN ExclusiveLock) {
  HANDLE event = NULL;
  if (!Synchronous) {
    event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (event == NULL) {
      return DokanNtStatusFromWin32(GetLastError());
    }
  }

  IO_STATUS_BLOCK iosb;
  ZeroMemory(&iosb, sizeof(iosb));
  LARGE_INTEGER offset = MirrorLargeIntegerFromU64(ByteOffset);
  LARGE_INTEGER length = MirrorLargeIntegerFromU64(Length);
  // Always pass FailImmediately = TRUE while Dokan 3.0.0 callbacks are
  // synchronous without cancel notifications (#1386): an unbounded wait under
  // shared HandleLock can outlive IRP cancellation/timeout (leaving a phantom
  // lock), deadlock MirrorCleanup (exclusive HandleLock) or a promoted
  // synchronous backing FILE_OBJECT, and exhaust the mount's pull threads.
  NTSTATUS status =
      NtLockFile(Handle, event, NULL, NULL, &iosb, &offset, &length, Key,
                 /*FailImmediately=*/TRUE, ExclusiveLock);
  if (status == STATUS_PENDING) {
    // Still wait if a filter or remote backing filesystem pends a
    // FailImmediately=TRUE request so stack-allocated iosb stays valid.
    NTSTATUS waitStatus =
        NtWaitForSingleObject(event != NULL ? event : Handle, FALSE, NULL);
    status = NT_SUCCESS(waitStatus) ? iosb.Status : waitStatus;
  }

  if (event != NULL) {
    CloseHandle(event);
  }
  return status;
}

NTSTATUS MirrorLockHandle(_In_opt_ PMIRROR_HANDLE_CONTEXT Ctx,
                          _In_ ULONGLONG ByteOffset, _In_ ULONGLONG Length,
                          _In_ ULONG Key, _In_ ULONG LockFlags) {
  if (Ctx == NULL) {
    return STATUS_INVALID_HANDLE;
  }
  if ((LockFlags & ~(DOKAN_LOCK_EXCLUSIVE | DOKAN_LOCK_FAIL_IMMEDIATELY)) !=
      0u) {
    return STATUS_INVALID_PARAMETER;
  }

  const BOOLEAN exclusive = (BOOLEAN)((LockFlags & DOKAN_LOCK_EXCLUSIVE) != 0u);

  NTSTATUS status = STATUS_INVALID_HANDLE;
  AcquireSRWLockShared(&Ctx->HandleLock);
  if (MirrorIsValidHandle(Ctx->Handle)) {
    status = MirrorNtLockFile(Ctx->Handle, Ctx->Synchronous, ByteOffset, Length,
                              Key, exclusive);
  }
  ReleaseSRWLockShared(&Ctx->HandleLock);
  return status;
}

NTSTATUS MirrorUnlockHandle(_In_opt_ PMIRROR_HANDLE_CONTEXT Ctx,
                            _In_ ULONGLONG ByteOffset, _In_ ULONGLONG Length,
                            _In_ ULONG Key) {
  if (Ctx == NULL) {
    return STATUS_INVALID_HANDLE;
  }

  IO_STATUS_BLOCK iosb;
  ZeroMemory(&iosb, sizeof(iosb));
  LARGE_INTEGER offset = MirrorLargeIntegerFromU64(ByteOffset);
  LARGE_INTEGER length = MirrorLargeIntegerFromU64(Length);

  NTSTATUS status = STATUS_INVALID_HANDLE;
  AcquireSRWLockShared(&Ctx->HandleLock);
  if (MirrorIsValidHandle(Ctx->Handle)) {
    status = NtUnlockFile(Ctx->Handle, &iosb, &offset, &length, Key);
  }
  ReleaseSRWLockShared(&Ctx->HandleLock);
  return status;
}

NTSTATUS MirrorProbeDirectoryEmpty(_In_ LPCWSTR FileName,
                                   _In_opt_ HANDLE OpenerToken,
                                   _Out_ PBOOL OutIsEmpty) {
  *OutIsEmpty = FALSE;

  HANDLE transient = INVALID_HANDLE_VALUE;
  NTSTATUS status = MirrorOpenTransientNtHandle(
      FileName, OpenerToken, FILE_LIST_DIRECTORY | SYNCHRONIZE,
      MIRROR_SHARE_ALL,
      FILE_DIRECTORY_FILE | FILE_OPEN_FOR_BACKUP_INTENT |
          FILE_SYNCHRONOUS_IO_NONALERT,
      &transient);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  const ULONG bufSize = 4096;
  PUCHAR probeBuf = (PUCHAR)malloc(bufSize);
  if (probeBuf == NULL) {
    NtClose(transient);
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  BOOLEAN restartScan = TRUE;
  const size_t headerSize =
      offsetof(MIRROR_NT_FILE_NAMES_INFORMATION, FileName);

  for (;;) {
    IO_STATUS_BLOCK iosb;
    status = MirrorQueryDirectoryFile(transient, TRUE, &iosb, probeBuf, bufSize,
                                      MIRROR_FILE_NAMES_INFORMATION, FALSE,
                                      NULL, restartScan);
    if (status == STATUS_NO_MORE_FILES || status == STATUS_NO_SUCH_FILE) {
      *OutIsEmpty = TRUE;
      status = STATUS_SUCCESS;
      break;
    }
    if (!NT_SUCCESS(status)) {
      goto cleanup;
    }

    restartScan = FALSE;
    if (iosb.Information == 0) {
      *OutIsEmpty = TRUE;
      break;
    }
    if (iosb.Information > bufSize) {
      status = STATUS_INTERNAL_ERROR;
      goto cleanup;
    }

    size_t totalBytes = (size_t)iosb.Information;
    size_t offset = 0;
    for (;;) {
      if (offset > totalBytes || headerSize > totalBytes - offset) {
        status = STATUS_INTERNAL_ERROR;
        goto cleanup;
      }

      const MIRROR_NT_FILE_NAMES_INFORMATION *entry =
          (const MIRROR_NT_FILE_NAMES_INFORMATION *)(probeBuf + offset);
      ULONG nameLen = entry->FileNameLength;
      if ((size_t)nameLen > totalBytes - offset - headerSize) {
        status = STATUS_INTERNAL_ERROR;
        goto cleanup;
      }

      const UCHAR *nameBytes = probeBuf + offset + headerSize;
      BOOL isDot = nameLen == sizeof(WCHAR) &&
                   memcmp(nameBytes, L".", sizeof(WCHAR)) == 0;
      BOOL isDotDot = nameLen == 2 * sizeof(WCHAR) &&
                      memcmp(nameBytes, L"..", 2 * sizeof(WCHAR)) == 0;
      if (!isDot && !isDotDot) {
        *OutIsEmpty = FALSE;
        status = STATUS_SUCCESS;
        goto cleanup;
      }

      if (entry->NextEntryOffset == 0) {
        break;
      }
      if ((size_t)entry->NextEntryOffset > totalBytes - offset) {
        status = STATUS_INTERNAL_ERROR;
        goto cleanup;
      }
      offset += entry->NextEntryOffset;
    }
  }

cleanup:
  free(probeBuf);
  NtClose(transient);
  return status;
}
