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
 * mirror_operations.c - DOKAN_OPERATIONS callbacks (Dokan contract layer)
 *
 * Layer: Dokan callback contracts.
 *
 * Implements every DOKAN_OPERATIONS callback by forwarding each Windows I/O
 * request to the backing NTFS helpers in mirror_path.c, mirror_security.c, and
 * mirror_io.c. Each callback documents the Windows / Dokan v3.0 contract it
 * fulfills so developers building custom backends (databases, cloud stores,
 * archives) can see what invariants Dokan expects independently of the NTFS
 * storage layer.
 */

#include "mirror_operations.h"
#include "mirror.h"
#include "mirror_io.h"
#include "mirror_path.h"
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <winbase.h>

static void MirrorLogCreateFlags(_In_ ULONG ShareAccess,
                                 _In_ ACCESS_MASK DesiredAccess,
                                 _In_ ULONG FileAttributes,
                                 _In_ ULONG CreateDisposition,
                                 _In_ ULONG CreateOptions) {
  MirrorDbgPrint(L"\tShareMode = 0x%lx\n", ShareAccess);
  MirrorCheckFlag(ShareAccess, FILE_SHARE_READ);
  MirrorCheckFlag(ShareAccess, FILE_SHARE_WRITE);
  MirrorCheckFlag(ShareAccess, FILE_SHARE_DELETE);

  MirrorDbgPrint(L"\tDesiredAccess = 0x%lx\n", DesiredAccess);
  MirrorCheckFlag(DesiredAccess, GENERIC_READ);
  MirrorCheckFlag(DesiredAccess, GENERIC_WRITE);
  MirrorCheckFlag(DesiredAccess, GENERIC_EXECUTE);
  MirrorCheckFlag(DesiredAccess, DELETE);
  MirrorCheckFlag(DesiredAccess, FILE_READ_DATA);
  MirrorCheckFlag(DesiredAccess, FILE_READ_ATTRIBUTES);
  MirrorCheckFlag(DesiredAccess, FILE_READ_EA);
  MirrorCheckFlag(DesiredAccess, READ_CONTROL);
  MirrorCheckFlag(DesiredAccess, FILE_WRITE_DATA);
  MirrorCheckFlag(DesiredAccess, FILE_WRITE_ATTRIBUTES);
  MirrorCheckFlag(DesiredAccess, FILE_WRITE_EA);
  MirrorCheckFlag(DesiredAccess, FILE_APPEND_DATA);
  MirrorCheckFlag(DesiredAccess, WRITE_DAC);
  MirrorCheckFlag(DesiredAccess, WRITE_OWNER);
  MirrorCheckFlag(DesiredAccess, SYNCHRONIZE);
  MirrorCheckFlag(DesiredAccess, FILE_EXECUTE);
  MirrorCheckFlag(DesiredAccess, STANDARD_RIGHTS_READ);
  MirrorCheckFlag(DesiredAccess, STANDARD_RIGHTS_WRITE);
  MirrorCheckFlag(DesiredAccess, STANDARD_RIGHTS_EXECUTE);

  MirrorDbgPrint(
      L"\tFileAttributes = 0x%lx, CreateDisposition = 0x%lx, "
      L"CreateOptions = 0x%lx\n",
      FileAttributes, CreateDisposition, CreateOptions);
}

// NT/Win32 APIs declare read-only security-descriptor inputs as non-const
// PSECURITY_DESCRIPTOR (PVOID); confine the cast to this helper and pass the
// result only to APIs that do not mutate the descriptor.
static PSECURITY_DESCRIPTOR MirrorAsReadOnlySd(_In_opt_ const VOID *Sd) {
  return (PSECURITY_DESCRIPTOR)(ULONG_PTR)Sd;
}

typedef struct _MIRROR_BACKING_CREATE_ARGS {
  POBJECT_ATTRIBUTES ObjectAttributes;
  ACCESS_MASK Access;
  PLARGE_INTEGER AllocationSize;
  ULONG FileAttributes;
  ULONG ShareAccess;
  ULONG Disposition;
  ULONG Options;
  HANDLE OpenerToken;
} MIRROR_BACKING_CREATE_ARGS;

static NTSTATUS MirrorCreateBackingHandle(
    _In_ const MIRROR_BACKING_CREATE_ARGS *Args, _Out_ PHANDLE OutHandle,
    _Out_ PIO_STATUS_BLOCK OutIosb) {
  *OutHandle = INVALID_HANDLE_VALUE;
  ZeroMemory(OutIosb, sizeof(*OutIosb));

  MIRROR_IMPERSONATION imp;
  NTSTATUS status = MirrorBeginImpersonation(Args->OpenerToken, &imp);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  HANDLE handle = INVALID_HANDLE_VALUE;
  status = NtCreateFile(&handle, Args->Access, Args->ObjectAttributes, OutIosb,
                        Args->AllocationSize, Args->FileAttributes,
                        Args->ShareAccess, Args->Disposition, Args->Options,
                        NULL, 0);
  MirrorEndImpersonation(&imp);

  if (NT_SUCCESS(status) && MirrorIsValidHandle(handle)) {
    *OutHandle = handle;
  } else if (NT_SUCCESS(status)) {
    status = STATUS_INVALID_HANDLE;
  }
  return status;
}

// Requests SYNCHRONIZE + FILE_SYNCHRONOUS_IO_NONALERT on writable non-directory
// backing handles when the caller omitted SYNCHRONIZE (native async
// NtCreateFile, including bare MAXIMUM_ALLOWED) so MirrorWriteFile can read the
// exact resolved append EndOffset via FilePositionInformation under exclusive
// HandleLock. Retries once without SYNCHRONIZE on STATUS_ACCESS_DENIED when the
// backing DACL denies it; *OutSynchronous reflects the handle that opened.
static NTSTATUS MirrorCreateBackingHandlePreferSync(
    _In_ const MIRROR_BACKING_CREATE_ARGS *Args, _Out_ PHANDLE OutHandle,
    _Out_ PIO_STATUS_BLOCK OutIosb, _Out_ PBOOL OutSynchronous) {
  const BOOL alreadySync =
      (Args->Options &
       (FILE_SYNCHRONOUS_IO_ALERT | FILE_SYNCHRONOUS_IO_NONALERT)) != 0;
  const BOOL mayWrite =
      (Args->Access & (FILE_APPEND_DATA | FILE_WRITE_DATA | MAXIMUM_ALLOWED)) !=
      0;
  const BOOL canPromote = !alreadySync && mayWrite &&
                          (Args->Options & FILE_DIRECTORY_FILE) == 0 &&
                          (Args->Access & SYNCHRONIZE) == 0;
  if (canPromote) {
    MIRROR_BACKING_CREATE_ARGS syncArgs = *Args;
    syncArgs.Access |= SYNCHRONIZE;
    syncArgs.Options |= FILE_SYNCHRONOUS_IO_NONALERT;
    const NTSTATUS syncStatus =
        MirrorCreateBackingHandle(&syncArgs, OutHandle, OutIosb);
    if (syncStatus != STATUS_ACCESS_DENIED) {
      *OutSynchronous = TRUE;
      return syncStatus;
    }
  }
  *OutSynchronous = alreadySync;
  return MirrorCreateBackingHandle(Args, OutHandle, OutIosb);
}

// Opens the backing NTFS handle while honoring
// DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED: existing targets (including
// FILE_SUPERSEDE, matching live NTFS on Windows 11 build 26300) proceed and
// preserve their existing security descriptor, while requests that would create
// a new object (or new alternate stream, rejected as FILE_CREATED in Dokan
// 3.0.0) fail with Params->SdAssignStatus without creating an orphan (on a
// concurrent FILE_SUPERSEDE unlink race, rollback of FILE_CREATED is
// best-effort; see below).
static NTSTATUS MirrorOpenBackingForCreate(
    _In_ const DOKAN_CREATE_PARAMS *Params,
    _In_ const MIRROR_BACKING_CREATE_ARGS *BaseArgs, _Out_ PHANDLE OutHandle,
    _Out_ PIO_STATUS_BLOCK OutIosb, _Out_ PBOOL OutSynchronous) {
  *OutHandle = INVALID_HANDLE_VALUE;
  ZeroMemory(OutIosb, sizeof(*OutIosb));
  *OutSynchronous = FALSE;

  if ((Params->Flags & DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED) == 0u) {
    return MirrorCreateBackingHandlePreferSync(BaseArgs, OutHandle, OutIosb,
                                               OutSynchronous);
  }

  const ULONG disp = Params->CreateDisposition;
  const NTSTATUS sdStatus = Params->SdAssignStatus;
  if (NT_SUCCESS(sdStatus)) {
    return STATUS_INVALID_PARAMETER;
  }
  if (disp == FILE_CREATE) {
    return sdStatus;
  }
  if (disp == FILE_OPEN_IF || disp == FILE_OVERWRITE_IF) {
    MIRROR_BACKING_CREATE_ARGS args = *BaseArgs;
    args.Disposition = (disp == FILE_OPEN_IF) ? FILE_OPEN : FILE_OVERWRITE;
    const NTSTATUS status = MirrorCreateBackingHandlePreferSync(
        &args, OutHandle, OutIosb, OutSynchronous);
    return (status == STATUS_OBJECT_NAME_NOT_FOUND) ? sdStatus : status;
  }
  if (disp != FILE_SUPERSEDE) {
    return MirrorCreateBackingHandlePreferSync(BaseArgs, OutHandle, OutIosb,
                                               OutSynchronous);
  }
  if ((Params->CreateOptions & FILE_DIRECTORY_FILE) != 0u) {
    return STATUS_INVALID_PARAMETER;
  }

  // FILE_SUPERSEDE has no non-creating disposition, so probe existence first
  // under the opener's token before invoking FILE_SUPERSEDE.
  OBJECT_ATTRIBUTES probeOa = *BaseArgs->ObjectAttributes;
  probeOa.SecurityDescriptor = NULL;
  MIRROR_BACKING_CREATE_ARGS probeArgs;
  ZeroMemory(&probeArgs, sizeof(probeArgs));
  probeArgs.ObjectAttributes = &probeOa;
  probeArgs.Access = FILE_READ_ATTRIBUTES;
  probeArgs.ShareAccess =
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  probeArgs.Disposition = FILE_OPEN;
  probeArgs.Options = Params->CreateOptions &
                      (FILE_OPEN_REPARSE_POINT | FILE_OPEN_FOR_BACKUP_INTENT);
  probeArgs.OpenerToken = BaseArgs->OpenerToken;

  HANDLE probeHandle = INVALID_HANDLE_VALUE;
  IO_STATUS_BLOCK probeIosb;
  const NTSTATUS probeStatus =
      MirrorCreateBackingHandle(&probeArgs, &probeHandle, &probeIosb);
  if (NT_SUCCESS(probeStatus)) {
    NtClose(probeHandle);
  } else if (probeStatus == STATUS_OBJECT_NAME_NOT_FOUND) {
    return sdStatus;
  } else if (probeStatus != STATUS_ACCESS_DENIED &&
             probeStatus != STATUS_SHARING_VIOLATION) {
    return probeStatus;
  }

  const NTSTATUS status = MirrorCreateBackingHandlePreferSync(
      BaseArgs, OutHandle, OutIosb, OutSynchronous);
  if (NT_SUCCESS(status) && OutIosb->Information == FILE_CREATED) {
    // Concurrent unlink race (or probe denied on an absent target): best-effort
    // delete the just-created file before closing. Note that
    // FileDispositionInformation[Ex] requires DELETE on *OutHandle (not
    // required by FILE_SUPERSEDE) and cannot remove FILE_ATTRIBUTE_READONLY
    // files, so an orphan can remain in those cases.
    (void)MirrorSetDispositionOnHandle(*OutHandle, FILE_DISPOSITION_DELETE);
    NtClose(*OutHandle);
    *OutHandle = INVALID_HANDLE_VALUE;
    return sdStatus;
  }
  return status;
}

static BOOL MirrorQueryCreateStandardInfo(
    _In_ HANDLE Handle, _In_ LPCWSTR FileName, _In_opt_ HANDLE OpenerToken,
    _In_ ULONG CreateOptions, _In_ const DOKAN_FILE_INFO *DokanFileInfo,
    _Inout_ DOKAN_CREATE_RESULT *Result) {
  if ((CreateOptions & FILE_DIRECTORY_FILE) != 0) {
    return TRUE;
  }

  const BOOL forceFile = (CreateOptions & FILE_NON_DIRECTORY_FILE) != 0;
  IO_STATUS_BLOCK iosb;
  MIRROR_NT_FILE_STANDARD_INFORMATION stdInfo;
  ZeroMemory(&stdInfo, sizeof(stdInfo));
  NTSTATUS status =
      MirrorNtQueryInformationFile(Handle, &iosb, &stdInfo, sizeof(stdInfo),
                                   MIRROR_FILE_STANDARD_INFORMATION);
  const BOOL queriedDirect = NT_SUCCESS(status);
  // Fall back to a path-based reopen only when IsDirectory is still unknown;
  // never publish optional HAS_SIZES from an unverified path-based reopen
  // (which forces FILE_OPEN_REPARSE_POINT and could observe a replaced file).
  if (status == STATUS_ACCESS_DENIED && !forceFile) {
    HANDLE transient = INVALID_HANDLE_VALUE;
    status = MirrorOpenTransientAttrHandle(FileName, OpenerToken, &transient);
    if (NT_SUCCESS(status)) {
      status = MirrorNtQueryInformationFile(transient, &iosb, &stdInfo,
                                            sizeof(stdInfo),
                                            MIRROR_FILE_STANDARD_INFORMATION);
      NtClose(transient);
    }
  }
  if (!NT_SUCCESS(status)) {
    return forceFile ? FALSE : (DokanFileInfo->IsDirectory != 0);
  }
  const BOOL isDirectory = forceFile ? FALSE : (stdInfo.Directory != 0);
  // Report raw non-negative AllocationSize (never DOKAN_ALLOCATION_SIZE_ZERO).
  if (queriedDirect && !isDirectory && stdInfo.Directory == 0 &&
      stdInfo.EndOfFile.QuadPart >= 0 && stdInfo.AllocationSize.QuadPart >= 0) {
    Result->EndOfFile = stdInfo.EndOfFile;
    Result->AllocationSize = stdInfo.AllocationSize;
    Result->Flags |= DOKAN_CREATE_RESULT_HAS_SIZES;
  }
  return isDirectory;
}

static BOOL MirrorIsExecuteOnly(_In_ BOOL HasGrantedAccess,
                                _In_ ACCESS_MASK GrantedAccess,
                                _In_ ACCESS_MASK DesiredAccess) {
  if (HasGrantedAccess) {
    return (GrantedAccess & FILE_EXECUTE) != 0 &&
           (GrantedAccess & FILE_READ_DATA) == 0;
  }
  return (DesiredAccess & FILE_EXECUTE) != 0 &&
         (DesiredAccess &
          (FILE_READ_DATA | GENERIC_READ | GENERIC_ALL | MAXIMUM_ALLOWED)) == 0;
}

static void MirrorCloseAbortedCreateHandle(_In_ HANDLE Handle,
                                           _In_ ULONG BackingOptions,
                                           _In_ ULONG_PTR CreateInfo) {
  if (CreateInfo == FILE_CREATED) {
    (void)MirrorSetDispositionOnHandle(Handle, FILE_DISPOSITION_DELETE);
  } else if ((BackingOptions & FILE_DELETE_ON_CLOSE) != 0) {
    (void)MirrorSetDispositionOnHandle(Handle, FILE_DISPOSITION_ON_CLOSE);
  }
  NtClose(Handle);
}

// Matches the mount root L"\\" and its default directory index aliases
// (NTFS opens a directory's default $I30 index via ::$INDEX_ALLOCATION or
// :$I30:$INDEX_ALLOCATION, accepting both rooted and unrooted forms for
// defense-in-depth). Named $DATA streams on the root (e.g. L"\\:ads" or
// L":ads") do not match and remain deletable.
static BOOL MirrorIsMountRootPath(_In_ LPCWSTR FileName) {
  if (wcscmp(FileName, L"\\") == 0) {
    return TRUE;
  }
  LPCWSTR stream = (FileName[0] == L'\\') ? (FileName + 1) : FileName;
  return CompareStringOrdinal(stream, -1, L"::$INDEX_ALLOCATION", -1,
                              /*bIgnoreCase=*/TRUE) == CSTR_EQUAL ||
         CompareStringOrdinal(stream, -1, L":$I30:$INDEX_ALLOCATION", -1,
                              /*bIgnoreCase=*/TRUE) == CSTR_EQUAL;
}

// Dokan contract (ZwCreateFile):
// - Return STATUS_SUCCESS on every successful open or create and populate
//   Result->Information (with DOKAN_CREATE_RESULT_HAS_INFORMATION),
//   Result->GrantedAccess (with DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS, only on
//   MAXIMUM_ALLOWED opens), and raw non-negative Result->{EndOfFile,
//   AllocationSize} (with DOKAN_CREATE_RESULT_HAS_SIZES) for non-directory
//   opens, alongside DokanFileInfo->IsDirectory and DokanFileInfo->Context.
// - Forward Params->AllocationSize to backing NtCreateFile and honor
//   DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED (allowing existing-object opens,
//   including FILE_SUPERSEDE, while returning Params->SdAssignStatus instead of
//   creating a new object).
// - Guard the mount root L"\\" (and its $INDEX_ALLOCATION aliases) against
//   FILE_DELETE_ON_CLOSE upfront and forward FILE_DELETE_ON_CLOSE directly to
//   backing NTFS so NTFS enforces read-only, overwrite, supersede, and
//   zero-orphan creation rules atomically and deletes when MirrorCleanup closes
//   ctx->Handle.
static NTSTATUS DOKAN_CALLBACK
MirrorCreateFile(LPCWSTR FileName, const DOKAN_CREATE_PARAMS *Params,
                 DOKAN_CREATE_RESULT *Result, DOKAN_FILE_INFO *DokanFileInfo) {
  const ACCESS_MASK desiredAccess = Params->DesiredAccess;
  const ULONG createOptions = Params->CreateOptions;
  // Defensive-only: dokan3.sys rejects FILE_OPEN_BY_FILE_ID with
  // STATUS_NOT_IMPLEMENTED before dispatching IRP_MJ_CREATE to user mode.
  if ((createOptions & FILE_OPEN_BY_FILE_ID) != 0) {
    return STATUS_NOT_IMPLEMENTED;
  }
  if (Params->AllocationSize.QuadPart < 0) {
    return STATUS_INVALID_PARAMETER;
  }

  MIRROR_NT_PATH ntPath;
  NTSTATUS status = MirrorBuildNtPath(&ntPath, FileName);
  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"CreateFile : path build failed (0x%08lx)\n\n",
                   (unsigned long)status);
    return status;
  }

  MirrorDbgPrint(L"CreateFile : %ls\n", ntPath.Buffer);
  MirrorPrintUserName(DokanFileInfo);
  MirrorLogCreateFlags(Params->ShareAccess, desiredAccess,
                       Params->FileAttributes, Params->CreateDisposition,
                       createOptions);

  if ((createOptions & FILE_DELETE_ON_CLOSE) != 0 &&
      MirrorIsMountRootPath(FileName)) {
    MirrorFreeNtPath(&ntPath);
    return STATUS_CANNOT_DELETE;
  }

  const VOID *sd = (Params->SecurityContext != NULL)
                       ? Params->SecurityContext->AccessState.SecurityDescriptor
                       : NULL;
  OBJECT_ATTRIBUTES oa;
  InitializeObjectAttributes(&oa, &ntPath.Us, MirrorGetObjectAttributesFlags(),
                             NULL, MirrorAsReadOnlySd(sd));

  // Strip kernel-only oplock flags (dokan3.sys owns oplocks on the virtual
  // FCB), but forward FILE_DELETE_ON_CLOSE directly to backing NTFS so
  // [MS-FSA] 2.1.5.1.2 / 2.1.5.1.2.1 read-only, overwrite, supersede, and
  // absent-create checks run atomically under NTFS's lock without TOCTOU,
  // orphan files, or premature truncation, and deletion triggers on NtClose in
  // MirrorCleanup.
  ULONG backingOptions = createOptions & FILE_VALID_OPTION_FLAGS;
  backingOptions &=
      ~(ULONG)(FILE_COMPLETE_IF_OPLOCKED | FILE_OPEN_REQUIRING_OPLOCK |
               FILE_RESERVE_OPFILTER);

  if ((desiredAccess & SYNCHRONIZE) != 0 &&
      (backingOptions & FILE_SYNCHRONOUS_IO_ALERT) == 0) {
    backingOptions |= FILE_SYNCHRONOUS_IO_NONALERT;
  }

  // The I/O manager validates (FILE_NO_INTERMEDIATE_BUFFERING &&
  // FILE_APPEND_DATA) before RtlMapGenericMask expands GENERIC_WRITE into
  // FILE_GENERIC_WRITE (which includes FILE_APPEND_DATA). Because dokan3.sys
  // forwards post-mapping DesiredAccess, strip FILE_APPEND_DATA on backing
  // FILE_NO_INTERMEDIATE_BUFFERING opens (explicit caller FILE_APPEND_DATA
  // with FILE_NO_INTERMEDIATE_BUFFERING is already rejected before dokan3.sys).
  // On MAXIMUM_ALLOWED opens, NTFS still grants FILE_APPEND_DATA when the DACL
  // permits it.
  ACCESS_MASK backingAccess = desiredAccess;
  if ((backingOptions & FILE_NO_INTERMEDIATE_BUFFERING) != 0) {
    backingAccess &= ~(ACCESS_MASK)FILE_APPEND_DATA;
  }

  HANDLE openerToken = INVALID_HANDLE_VALUE;
  PMIRROR_HANDLE_CONTEXT ctx = NULL;
  if (g_ImpersonateCallerUser) {
    openerToken = DokanOpenRequestorToken(DokanFileInfo);
    if (!MirrorIsValidHandle(openerToken)) {
      MirrorDbgPrint(L"\tDokanOpenRequestorToken failed: %lu\n\n",
                     GetLastError());
      status = STATUS_ACCESS_DENIED;
      goto fail;
    }
  }

  // Allocate MIRROR_HANDLE_CONTEXT before opening the backing handle so OOM
  // never closes an opened FILE_DELETE_ON_CLOSE handle or orphans a new file.
  ctx = (PMIRROR_HANDLE_CONTEXT)malloc(sizeof(MIRROR_HANDLE_CONTEXT));
  if (ctx == NULL) {
    status = STATUS_INSUFFICIENT_RESOURCES;
    goto fail;
  }

  LARGE_INTEGER allocSize = Params->AllocationSize;
  MIRROR_BACKING_CREATE_ARGS createArgs;
  createArgs.ObjectAttributes = &oa;
  createArgs.Access = backingAccess;
  createArgs.AllocationSize = (allocSize.QuadPart > 0) ? &allocSize : NULL;
  createArgs.FileAttributes = Params->FileAttributes;
  createArgs.ShareAccess = Params->ShareAccess;
  createArgs.Disposition = Params->CreateDisposition;
  createArgs.Options = backingOptions;
  createArgs.OpenerToken = openerToken;

  HANDLE handle = INVALID_HANDLE_VALUE;
  IO_STATUS_BLOCK iosb;
  BOOL synchronous = FALSE;
  status = MirrorOpenBackingForCreate(Params, &createArgs, &handle, &iosb,
                                      &synchronous);
  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"\tNtCreateFile error = 0x%08lx\n\n",
                   (unsigned long)status);
    goto fail;
  }

  // Capture backing volume serial + 128-bit file ID and actual NTFS-granted
  // rights immediately on the opened handle so PagingIo write/EOF-clamp
  // verification, execute-only SEC_IMAGE backup reads, and mandatory
  // MAXIMUM_ALLOWED GrantedAccess reporting use real NTFS identity and grants.
  ACCESS_MASK grantedAccess = 0;
  const NTSTATUS grantStatus = MirrorQueryGrantedAccess(handle, &grantedAccess);
  const BOOL hasGrantedAccess = NT_SUCCESS(grantStatus);
  const BOOL wantsMaxAllowed = (desiredAccess & MAXIMUM_ALLOWED) != 0;
  if (wantsMaxAllowed && !hasGrantedAccess) {
    MirrorCloseAbortedCreateHandle(handle, backingOptions, iosb.Information);
    status = grantStatus;
    goto fail;
  }

  MIRROR_NT_FILE_ID_INFORMATION fileIdentity;
  BOOL hasFileIdentity =
      NT_SUCCESS(MirrorQueryFileIdentity(handle, &fileIdentity));
  BOOL isDirectory = MirrorQueryCreateStandardInfo(
      handle, FileName, openerToken, createOptions, DokanFileInfo, Result);

  ZeroMemory(ctx, sizeof(*ctx));
  InitializeSRWLock(&ctx->HandleLock);
  ctx->Handle = handle;
  ctx->OpenerToken = openerToken;
  ctx->HasFileIdentity = hasFileIdentity;
  ctx->FileIdentity = fileIdentity;
  ctx->IsDirectory = isDirectory;
  ctx->Synchronous = synchronous;
  ctx->NoBuffering = (createOptions & FILE_NO_INTERMEDIATE_BUFFERING) != 0;
  ctx->OpenedDeleteOnClose = (backingOptions & FILE_DELETE_ON_CLOSE) != 0;
  ctx->ExecuteOnly =
      MirrorIsExecuteOnly(hasGrantedAccess, grantedAccess, desiredAccess);

  Result->Information = (ULONG)iosb.Information;
  Result->Flags |= DOKAN_CREATE_RESULT_HAS_INFORMATION;
  if (wantsMaxAllowed) {
    Result->GrantedAccess = grantedAccess;
    Result->Flags |= DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS;
  }

  DokanFileInfo->IsDirectory = (UCHAR)(isDirectory != FALSE);
  DokanFileInfo->Context = (ULONG64)(ULONG_PTR)ctx;

  MirrorDbgPrint(L"\tCreate succeeded (info=%lu)\n\n", Result->Information);
  MirrorFreeNtPath(&ntPath);
  return STATUS_SUCCESS;

fail:
  if (ctx != NULL) {
    free(ctx);
  }
  if (MirrorIsValidHandle(openerToken)) {
    CloseHandle(openerToken);
  }
  MirrorFreeNtPath(&ntPath);
  return status;
}

// Best-effort rollback of per-handle FILE_DELETE_ON_CLOSE when an open is
// cancelled without dokan3.sys promoting deletion to the FCB (such as orphaned
// or locally rejected IRP_MJ_CREATE retirement). Leaves delete-on-close armed
// when DeletePending or DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE is set,
// because dokan3.sys reports FO_FILE_OPEN_CANCELLED on IRP_MJ_CLEANUP without
// suppressing FILE_DELETE_ON_CLOSE promotion. FILE_DISPOSITION_ON_CLOSE targets
// only this handle and requires Windows 10 1809 / Server 2019+; on Windows
// Server 2016 backing NTFS it fails and NtClose still deletes the file.
static void MirrorClearCancelledDeleteOnClose(
    _In_ BOOL WasHandleDeleteOnClose, _In_ HANDLE Handle,
    _In_ const DOKAN_FILE_INFO *DokanFileInfo) {
  const ULONG cancelMask = DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED |
                           DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE;
  if (!WasHandleDeleteOnClose || DokanFileInfo->DeletePending != 0 ||
      (DokanFileInfo->Flags & cancelMask) !=
          DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED) {
    return;
  }
  NTSTATUS status =
      MirrorSetDispositionOnHandle(Handle, FILE_DISPOSITION_ON_CLOSE);
  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(
        L"\tFailed to clear cancelled FILE_DELETE_ON_CLOSE: 0x%08lx\n",
        (unsigned long)status);
  }
}

// Probes backing NTFS immediately after NtClose(ctx->Handle) on delete-relevant
// cleanups (DeletePending or DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE) to
// determine DOKAN_MUTATION_RESULT.Outcome. Normal closes and CHILD_PROBE calls
// skip the probe entirely.
//
// On a final delete cleanup (DeletePending != 0), STATUS_DELETE_PENDING means
// another backing handle is still open (for example, an earlier sibling Cleanup
// still queued in user mode, or an open alternate stream); return UNKNOWN
// rather than ACCEPTED_PENDING so dokan3.sys still latches FinalDeleteCompleted
// and emits FILE_ACTION_REMOVED once all in-flight cleanups on the FCB finish.
static ULONG MirrorProbeCleanupOutcome(_In_ LPCWSTR FileName,
                                       _In_ const MIRROR_HANDLE_CONTEXT *Ctx,
                                       _In_ BOOL IsFinalDelete,
                                       _In_ BOOL WasHandleDeleteOnClose) {
  HANDLE probe = INVALID_HANDLE_VALUE;
  NTSTATUS status =
      MirrorOpenTransientAttrHandle(FileName, Ctx->OpenerToken, &probe);
  if (status == STATUS_OBJECT_NAME_NOT_FOUND ||
      status == STATUS_OBJECT_PATH_NOT_FOUND || status == STATUS_FILE_DELETED) {
    return IsFinalDelete ? DOKAN_CLEANUP_OUTCOME_REMOVED
                         : DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING;
  }
  if (status == STATUS_DELETE_PENDING) {
    return IsFinalDelete ? DOKAN_CLEANUP_OUTCOME_UNKNOWN
                         : DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING;
  }
  if (!NT_SUCCESS(status)) {
    return DOKAN_CLEANUP_OUTCOME_UNKNOWN;
  }

  const BOOL sameObject = Ctx->HasFileIdentity &&
                          MirrorVerifyFileIdentity(probe, &Ctx->FileIdentity);
  IO_STATUS_BLOCK iosb;
  MIRROR_NT_FILE_STANDARD_INFORMATION stdInfo;
  ZeroMemory(&stdInfo, sizeof(stdInfo));
  NTSTATUS stdStatus = STATUS_INVALID_HANDLE;
  if (sameObject) {
    stdStatus =
        MirrorNtQueryInformationFile(probe, &iosb, &stdInfo, sizeof(stdInfo),
                                     MIRROR_FILE_STANDARD_INFORMATION);
  }
  NtClose(probe);

  if (!sameObject || !NT_SUCCESS(stdStatus)) {
    return DOKAN_CLEANUP_OUTCOME_UNKNOWN;
  }
  if (stdInfo.DeletePending != 0) {
    return IsFinalDelete ? DOKAN_CLEANUP_OUTCOME_UNKNOWN
                         : DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING;
  }
  // Named data streams share their host file's FileId, so a concurrent
  // delete-and-recreate of a stream cannot be distinguished by FileId alone.
  if (WasHandleDeleteOnClose &&
      (Ctx->IsDirectory || wcschr(FileName, L':') == NULL)) {
    return DOKAN_CLEANUP_OUTCOME_DECLINED;
  }
  // If a non-DOC final cleanup raced ahead of an earlier DOC sibling's NtClose,
  // or a racing FILE_DISPOSITION_ON_CLOSE clear (later rejected by dokan3.sys
  // with STATUS_FILE_CLOSED) cleared OpenedDeleteOnClose before a non-final
  // HANDLE_DELETE_ON_CLOSE cleanup ran, report DECLINED only for a non-empty
  // directory (leaving empty directories and files UNKNOWN so a pending delete
  // is not rolled back).
  if (Ctx->IsDirectory) {
    BOOL isEmpty = TRUE;
    if (NT_SUCCESS(
            MirrorProbeDirectoryEmpty(FileName, Ctx->OpenerToken, &isEmpty)) &&
        !isEmpty) {
      return DOKAN_CLEANUP_OUTCOME_DECLINED;
    }
  }
  return DOKAN_CLEANUP_OUTCOME_UNKNOWN;
}

// Dokan contract (Cleanup - IRP_MJ_CLEANUP):
// Invoked when the last user-mode handle for a FileObject closes. Release
// backing share locks synchronously here (closing ctx->Handle under exclusive
// HandleLock), which also lets backing NTFS execute FILE_DELETE_ON_CLOSE
// atomically (multi-handle delete-pending, post-open READONLY files, and
// non-empty directory preservation), and report Result->Outcome on
// delete-relevant cleanups, while keeping DokanFileInfo->Context and
// ctx->OpenerToken alive until CloseFile because memory-mapped sections can
// still issue PagingIo concurrently with or after Cleanup.
static VOID DOKAN_CALLBACK MirrorCleanup(LPCWSTR FileName,
                                         DOKAN_MUTATION_RESULT *Result,
                                         const DOKAN_FILE_INFO *DokanFileInfo) {
  PMIRROR_HANDLE_CONTEXT ctx = MirrorGetContext(DokanFileInfo);
  if (ctx == NULL) {
    MirrorDbgPrint(L"Cleanup: %ls\n\tinvalid context\n\n", FileName);
    return;
  }

  MirrorDbgPrint(L"Cleanup: %ls (DeletePending=%u, Flags=0x%lx)\n\n", FileName,
                 (unsigned)DokanFileInfo->DeletePending,
                 (unsigned long)DokanFileInfo->Flags);

  BOOL closedHandle = FALSE;
  BOOL wasHandleDoc = FALSE;
  AcquireSRWLockExclusive(&ctx->HandleLock);
  HANDLE handle = ctx->Handle;
  if (MirrorIsValidHandle(handle)) {
    ctx->Handle = INVALID_HANDLE_VALUE;
    wasHandleDoc =
        InterlockedCompareExchange(&ctx->OpenedDeleteOnClose, 0, 0) != 0;
    MirrorClearCancelledDeleteOnClose(wasHandleDoc, handle, DokanFileInfo);
    NtClose(handle);
    closedHandle = TRUE;
  }
  ReleaseSRWLockExclusive(&ctx->HandleLock);

  const BOOL isFinalDelete = DokanFileInfo->DeletePending != 0;
  const BOOL isHandleDoc = (DokanFileInfo->Flags &
                            DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE) != 0u;
  const BOOL isChildProbe =
      (DokanFileInfo->Flags & DOKAN_FILE_INFO_FLAG_CHILD_PROBE) != 0u;
  if (closedHandle && Result != NULL && !isChildProbe &&
      (isFinalDelete || isHandleDoc)) {
    Result->Outcome =
        MirrorProbeCleanupOutcome(FileName, ctx, isFinalDelete, wasHandleDoc);
  }
}

// Dokan contract (CloseFile - IRP_MJ_CLOSE):
// Invoked once the kernel drops the final FileObject reference (after all
// cached/mapped paging I/O has drained). Close ctx->OpenerToken and free the
// context struct referenced by DokanFileInfo->Context here.
static VOID DOKAN_CALLBACK
MirrorCloseFile(LPCWSTR FileName, const DOKAN_FILE_INFO *DokanFileInfo) {
  PMIRROR_HANDLE_CONTEXT ctx = MirrorGetContext(DokanFileInfo);
  if (ctx != NULL) {
    MirrorDbgPrint(L"CloseFile: %ls\n", FileName);
    if (MirrorIsValidHandle(ctx->Handle)) {
      MirrorDbgPrint(
          L"\tclosing backing handle in CloseFile (no prior Cleanup)\n\n");
      const BOOL wasHandleDoc =
          InterlockedCompareExchange(&ctx->OpenedDeleteOnClose, 0, 0) != 0;
      MirrorClearCancelledDeleteOnClose(wasHandleDoc, ctx->Handle,
                                        DokanFileInfo);
      NtClose(ctx->Handle);
      ctx->Handle = INVALID_HANDLE_VALUE;
    }
    if (MirrorIsValidHandle(ctx->OpenerToken)) {
      CloseHandle(ctx->OpenerToken);
      ctx->OpenerToken = INVALID_HANDLE_VALUE;
    }
    free(ctx);
  } else {
    MirrorDbgPrint(L"Close: %ls\n\n", FileName);
  }
}

// Dokan contract (ReadFile):
// - Read from ctx->Handle under shared HandleLock for normal reads so handle
//   access checks (e.g. execute-only denial of non-paging reads) hold.
// - Support post-cleanup PagingIo (when ctx->Handle was closed in Cleanup) and
//   execute-only SEC_IMAGE paging reads via a transient handle.
// - For FILE_NO_INTERMEDIATE_BUFFERING handles, bounce unaligned IPC buffers
//   through an aligned buffer while preserving the caller's exact BufferLength.
static NTSTATUS DOKAN_CALLBACK MirrorReadFile(
    LPCWSTR FileName, LPVOID Buffer, DWORD BufferLength, LPDWORD ReadLength,
    LONGLONG Offset, const DOKAN_FILE_INFO *DokanFileInfo) {
  *ReadLength = 0;
  PMIRROR_HANDLE_CONTEXT ctx = MirrorGetContext(DokanFileInfo);
  BOOL noBuffering = ctx != NULL && ctx->NoBuffering;
  BOOL executeOnly = ctx != NULL && ctx->ExecuteOnly;
  BOOL isPaging = DokanFileInfo->PagingIo != 0;
  NTSTATUS status = STATUS_INVALID_HANDLE;

  MirrorDbgPrint(L"ReadFile : %ls, offset %I64d, length %lu\n", FileName,
                 Offset, (unsigned long)BufferLength);

  if (ctx != NULL && !(isPaging && executeOnly)) {
    PVOID bounceBuf = NULL;
    status = MirrorAllocNoBufferingBounce(DokanFileInfo, noBuffering, Buffer,
                                          BufferLength, FALSE, &bounceBuf);
    if (!NT_SUCCESS(status)) {
      return status;
    }

    PVOID ioBuf = (bounceBuf != NULL) ? bounceBuf : Buffer;
    BOOL triedLive = FALSE;
    AcquireSRWLockShared(&ctx->HandleLock);
    if (MirrorIsValidHandle(ctx->Handle)) {
      status = MirrorReadHandle(ctx->Handle, ctx->Synchronous, ioBuf,
                                BufferLength, ReadLength, Offset);
      triedLive = TRUE;
    }
    ReleaseSRWLockShared(&ctx->HandleLock);

    if (triedLive && (!isPaging || status != STATUS_ACCESS_DENIED)) {
      if (NT_SUCCESS(status) && bounceBuf != NULL) {
        DWORD toCopy = *ReadLength;
        if (toCopy > BufferLength) {
          toCopy = BufferLength;
        }
        if (toCopy > 0) {
          memcpy(Buffer, bounceBuf, toCopy);
        }
      }
      if (bounceBuf != NULL) {
        _aligned_free(bounceBuf);
      }
      goto done;
    }

    if (bounceBuf != NULL) {
      _aligned_free(bounceBuf);
    }
  }

  // Transient fallback for post-cleanup handles, execute-only SEC_IMAGE paging
  // reads, or live paging reads denied on the caller's handle. Every fallback
  // opens under ctx->OpenerToken under /p; PagingIo escalates to a scoped
  // FileIdInformation-verified SE_BACKUP_NAME open strictly for execute-only
  // SEC_IMAGE reads denied on the plain open.
  HANDLE transientHandle = INVALID_HANDLE_VALUE;
  NTSTATUS openStatus;
  if (isPaging) {
    openStatus =
        MirrorOpenTransientPagingReadHandle(FileName, ctx, &transientHandle);
  } else {
    openStatus = MirrorOpenTransientNtHandle(
        FileName, MirrorGetOpenerToken(ctx), FILE_READ_DATA | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        FILE_SYNCHRONOUS_IO_NONALERT, &transientHandle);
  }
  if (!NT_SUCCESS(openStatus)) {
    MirrorDbgPrint(L"\ttransient read open failed: 0x%08lx\n\n",
                   (unsigned long)openStatus);
    return openStatus;
  }

  status = MirrorReadHandle(transientHandle, /*Synchronous=*/TRUE, Buffer,
                            BufferLength, ReadLength, Offset);
  NtClose(transientHandle);

done:
  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(
        L"\tread status = 0x%08lx, buffer length = %lu, read length = %lu\n\n",
        (unsigned long)status, (unsigned long)BufferLength,
        (unsigned long)*ReadLength);
  } else {
    MirrorDbgPrint(
        L"\tbytes requested = %lu, bytes read = %lu, offset = %I64d\n\n",
        (unsigned long)BufferLength, (unsigned long)*ReadLength, Offset);
  }
  return status;
}

static NTSTATUS MirrorClampPagingWriteLength(
    _In_opt_ PMIRROR_HANDLE_CONTEXT Ctx, _In_ LPCWSTR FileName,
    _In_ LONGLONG Offset, _Inout_ LPDWORD Length, _Out_ PBOOL AtOrPastEof) {
  *AtOrPastEof = FALSE;
  MIRROR_NT_FILE_STANDARD_INFORMATION stdInfo;
  NTSTATUS status =
      MirrorQueryStandardInfoForContext(Ctx, FileName,
                                        /*IsPaging=*/TRUE, &stdInfo);
  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"\tcannot query file size for paging write: 0x%08lx\n\n",
                   (unsigned long)status);
    return status;
  }
  const UINT64 fileSize =
      (stdInfo.EndOfFile.QuadPart > 0) ? (UINT64)stdInfo.EndOfFile.QuadPart : 0;
  const UINT64 uOffset = (UINT64)Offset;
  if (uOffset >= fileSize) {
    *AtOrPastEof = TRUE;
    return STATUS_SUCCESS;
  }
  const UINT64 remaining = fileSize - uOffset;
  if ((UINT64)*Length > remaining) {
    *Length = (DWORD)remaining;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS MirrorTryLiveWrite(_Inout_ PMIRROR_HANDLE_CONTEXT Ctx,
                                   _In_ const DOKAN_FILE_INFO *DokanFileInfo,
                                   _In_reads_bytes_(Length) LPCVOID Buffer,
                                   _In_ DWORD Length, _In_ LONGLONG Offset,
                                   _In_ BOOL IsPaging,
                                   _In_ BOOL WriteToEndOfFile,
                                   _Out_ PMIRROR_WRITE_OUTCOME OutOutcome,
                                   _Out_ PBOOL TriedLive) {
  ZeroMemory(OutOutcome, sizeof(*OutOutcome));
  *TriedLive = FALSE;

  PVOID bounceBuf = NULL;
  NTSTATUS status = MirrorAllocNoBufferingBounce(
      DokanFileInfo, Ctx->NoBuffering, Buffer, Length, TRUE, &bounceBuf);
  if (!NT_SUCCESS(status)) {
    *TriedLive = TRUE;
    return status;
  }

  LPCVOID ioBuf = (bounceBuf != NULL) ? bounceBuf : Buffer;
  status = STATUS_INVALID_HANDLE;
  // Serialize synchronous non-paging appends against concurrent I/O on the
  // same backing handle so FilePositionInformation reads this write's offset.
  if (!IsPaging && WriteToEndOfFile && Ctx->Synchronous) {
    AcquireSRWLockExclusive(&Ctx->HandleLock);
    if (MirrorIsValidHandle(Ctx->Handle)) {
      status =
          MirrorWriteAndQueryHandle(Ctx->Handle, /*Synchronous=*/TRUE,
                                    /*IsPaging=*/FALSE, ioBuf, Length, Offset,
                                    /*WriteToEndOfFile=*/TRUE, OutOutcome);
      *TriedLive = TRUE;
    }
    ReleaseSRWLockExclusive(&Ctx->HandleLock);
  } else {
    AcquireSRWLockShared(&Ctx->HandleLock);
    if (MirrorIsValidHandle(Ctx->Handle)) {
      status = MirrorWriteAndQueryHandle(Ctx->Handle, Ctx->Synchronous,
                                         IsPaging, ioBuf, Length, Offset,
                                         WriteToEndOfFile, OutOutcome);
      *TriedLive = TRUE;
    }
    ReleaseSRWLockShared(&Ctx->HandleLock);
  }

  if (bounceBuf != NULL) {
    _aligned_free(bounceBuf);
  }
  return status;
}

// On bare write-only/append-only handles where direct FileStandardInformation
// is denied, retry via an identity-verified transient attribute handle outside
// HandleLock.
static VOID MirrorRetryPostWriteSizes(_In_ LPCWSTR FileName,
                                      _In_opt_ const MIRROR_HANDLE_CONTEXT *Ctx,
                                      _In_ BOOL WriteToEndOfFile,
                                      _Inout_ PMIRROR_WRITE_OUTCOME Outcome) {
  if (Outcome->HasPostSizes ||
      Outcome->PostQueryStatus != STATUS_ACCESS_DENIED || Ctx == NULL ||
      !Ctx->HasFileIdentity) {
    return;
  }
  MIRROR_NT_FILE_STANDARD_INFORMATION stdInfo;
  Outcome->PostQueryStatus =
      MirrorQueryVerifiedTransientStandardInfo(FileName, Ctx, &stdInfo);
  if (NT_SUCCESS(Outcome->PostQueryStatus)) {
    MirrorRecordPostWriteStandardInfo(&stdInfo, WriteToEndOfFile, Outcome);
  }
}

static NTSTATUS MirrorPopulateWriteResult(
    _In_ LPCWSTR FileName, _In_opt_ const MIRROR_HANDLE_CONTEXT *Ctx,
    _In_ LONGLONG Offset, _In_ BOOL IsPaging, _In_ BOOL WriteToEndOfFile,
    _Inout_ PMIRROR_WRITE_OUTCOME Outcome, _Inout_ DOKAN_WRITE_RESULT *Result) {
  if (IsPaging || Outcome->BytesWritten == 0) {
    Result->BytesWritten = Outcome->BytesWritten;
    return STATUS_SUCCESS;
  }

  MirrorRetryPostWriteSizes(FileName, Ctx, WriteToEndOfFile, Outcome);

  if (WriteToEndOfFile) {
    if (!Outcome->HasEndOffset) {
      return !NT_SUCCESS(Outcome->PostQueryStatus) ? Outcome->PostQueryStatus
                                                   : STATUS_INVALID_PARAMETER;
    }
    Result->EndOffset.QuadPart = Outcome->EndOffset;
    Result->Flags |= DOKAN_WRITE_RESULT_HAS_END_OFFSET |
                     DOKAN_WRITE_RESULT_GROWTH_KNOWN |
                     DOKAN_WRITE_RESULT_EOF_EXTENDED;
  } else {
    if ((ULONGLONG)Outcome->BytesWritten > (ULONGLONG)(MAXLONGLONG - Offset)) {
      return STATUS_INVALID_PARAMETER;
    }
    const LONGLONG endOffset = Offset + (LONGLONG)Outcome->BytesWritten;
    Result->EndOffset.QuadPart = endOffset;
    Result->Flags |= DOKAN_WRITE_RESULT_HAS_END_OFFSET;
    // Report GROWTH_KNOWN | EOF_EXTENDED only when the write extended past the
    // sampled pre-write EOF (and no concurrent shrink was observed). Leave
    // GROWTH_KNOWN clear when endOffset <= PreEof because PreEof and
    // PostEndOfFile are not atomic with WriteFile: a concurrent truncate-to-0
    // followed by this write regrowing to PreEof would otherwise suppress
    // FILE_NOTIFY_CHANGE_SIZE instead of falling back to dokan3.sys's cached
    // FileSize comparison.
    if (Outcome->HasPreEof && endOffset > Outcome->PreEof &&
        (!Outcome->HasPostSizes ||
         Outcome->PostEndOfFile.QuadPart >= Outcome->PreEof)) {
      Result->Flags |=
          DOKAN_WRITE_RESULT_GROWTH_KNOWN | DOKAN_WRITE_RESULT_EOF_EXTENDED;
    }
  }

  // Report raw non-negative AllocationSize (never DOKAN_ALLOCATION_SIZE_ZERO).
  if (Outcome->HasPostSizes) {
    Result->EndOfFile = Outcome->PostEndOfFile;
    Result->AllocationSize = Outcome->PostAllocationSize;
    Result->Flags |= DOKAN_WRITE_RESULT_HAS_SIZES;
  }
  Result->BytesWritten = Outcome->BytesWritten;
  return STATUS_SUCCESS;
}

static NTSTATUS MirrorDispatchWrite(
    _In_ LPCWSTR FileName, _Inout_opt_ PMIRROR_HANDLE_CONTEXT Ctx,
    _In_ const DOKAN_FILE_INFO *DokanFileInfo,
    _In_reads_bytes_(Length) LPCVOID Buffer, _In_ DWORD Length,
    _In_ LONGLONG Offset, _In_ BOOL IsPaging, _In_ BOOL WriteToEndOfFile,
    _Out_ PMIRROR_WRITE_OUTCOME OutOutcome, _Out_ PBOOL TransientOpenFailed) {
  ZeroMemory(OutOutcome, sizeof(*OutOutcome));
  *TransientOpenFailed = FALSE;
  const BOOL noBuffering = Ctx != NULL && Ctx->NoBuffering;

  // Paging writes clamped to a non-aligned EOF on a NoBuffering handle cannot
  // be issued as unbuffered Win32 WriteFile on 512e or 4Kn backing volumes;
  // try a transient buffered handle first, falling back to the live handle on
  // sharing violation.
  if (IsPaging && noBuffering && Length > 0) {
    const size_t align = MirrorGetNoBufferingBounceAlignment(DokanFileInfo);
    if (((size_t)Length % align) != 0 ||
        ((UINT64)Offset % (UINT64)align) != 0) {
      BOOL opened = FALSE;
      const NTSTATUS transientStatus = MirrorRunTransientWrite(
          FileName, Ctx, /*IsPaging=*/TRUE, Buffer, Length, Offset,
          /*WriteToEndOfFile=*/FALSE, OutOutcome, &opened);
      if (opened) {
        return transientStatus;
      }
    }
  }

  NTSTATUS status = STATUS_INVALID_HANDLE;
  BOOL triedLive = FALSE;
  if (Ctx != NULL) {
    status =
        MirrorTryLiveWrite(Ctx, DokanFileInfo, Buffer, Length, Offset, IsPaging,
                           WriteToEndOfFile, OutOutcome, &triedLive);
    const BOOL retryTransientPaging =
        IsPaging && (status == STATUS_ACCESS_DENIED ||
                     (noBuffering && status == STATUS_INVALID_PARAMETER));
    if (triedLive && !retryTransientPaging) {
      return status;
    }
  }

  BOOL opened = FALSE;
  const NTSTATUS transientStatus =
      MirrorRunTransientWrite(FileName, Ctx, IsPaging, Buffer, Length, Offset,
                              WriteToEndOfFile, OutOutcome, &opened);
  if (opened || !triedLive) {
    status = transientStatus;
  }
  if (!opened) {
    *TransientOpenFailed = TRUE;
  }
  return status;
}

// Dokan contract (WriteFile):
// - Honor DokanFileInfo->WriteToEndOfFile (and Offset == -1) atomically
//   (OVERLAPPED offset 0xFFFFFFFF/0xFFFFFFFF) and report the resolved
//   Result->EndOffset (mandatory on non-empty non-paging appends), plus
//   GROWTH_KNOWN/EOF_EXTENDED and raw non-negative HAS_SIZES when available.
// - PagingIo writes must never extend EndOfFile (clamp to current file size;
//   complete paging write-to-EOF as 0 bytes).
// - Support post-cleanup PagingIo, unaligned EOF-clamped paging writes on
//   NoBuffering handles, and paging writes on read-only handles via a
//   transient buffered write handle.
static NTSTATUS DOKAN_CALLBACK
MirrorWriteFile(LPCWSTR FileName, LPCVOID Buffer, DWORD NumberOfBytesToWrite,
                LONGLONG Offset, DOKAN_WRITE_RESULT *Result,
                const DOKAN_FILE_INFO *DokanFileInfo) {
  if (Result == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  Result->BytesWritten = 0;
  PMIRROR_HANDLE_CONTEXT ctx = MirrorGetContext(DokanFileInfo);
  const BOOL isPaging = DokanFileInfo->PagingIo != 0;
  const BOOL writeToEof = DokanFileInfo->WriteToEndOfFile != 0 || Offset == -1;
  NTSTATUS status = STATUS_INVALID_HANDLE;
  MIRROR_WRITE_OUTCOME outcome;
  ZeroMemory(&outcome, sizeof(outcome));

  MirrorDbgPrint(L"WriteFile : %ls, offset %I64d, length %lu\n", FileName,
                 Offset, (unsigned long)NumberOfBytesToWrite);

  if (writeToEof && isPaging) {
    return STATUS_SUCCESS;
  }
  if (!writeToEof && Offset < 0) {
    return STATUS_INVALID_PARAMETER;
  }

  if (isPaging) {
    BOOL atOrPastEof = FALSE;
    status = MirrorClampPagingWriteLength(ctx, FileName, Offset,
                                          &NumberOfBytesToWrite, &atOrPastEof);
    if (!NT_SUCCESS(status) || atOrPastEof) {
      return status;
    }
  }

  BOOL transientOpenFailed = FALSE;
  status = MirrorDispatchWrite(FileName, ctx, DokanFileInfo, Buffer,
                               NumberOfBytesToWrite, Offset, isPaging,
                               writeToEof, &outcome, &transientOpenFailed);
  if (transientOpenFailed) {
    MirrorDbgPrint(L"\ttransient write open failed: 0x%08lx\n\n",
                   (unsigned long)status);
    return status;
  }

  if (NT_SUCCESS(status)) {
    status = MirrorPopulateWriteResult(FileName, ctx, Offset, isPaging,
                                       writeToEof, &outcome, Result);
  }
  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(
        L"\twrite status = 0x%08lx, buffer length = %lu, written = %lu\n",
        (unsigned long)status, (unsigned long)NumberOfBytesToWrite,
        (unsigned long)outcome.BytesWritten);
  } else {
    MirrorDbgPrint(L"\twrote %lu bytes, offset %I64d\n\n",
                   (unsigned long)Result->BytesWritten, Offset);
  }
  return status;
}

// Dokan contract (FlushFileBuffers):
// Flushes buffered data on the backing handle; returns STATUS_SUCCESS if the
// handle has already been closed in Cleanup.
static NTSTATUS DOKAN_CALLBACK
MirrorFlushFileBuffers(LPCWSTR FileName, const DOKAN_FILE_INFO *DokanFileInfo) {
  PMIRROR_HANDLE_CONTEXT ctx = MirrorGetContext(DokanFileInfo);
  MirrorDbgPrint(L"FlushFileBuffers : %ls\n", FileName);

  if (ctx == NULL) {
    MirrorDbgPrint(L"\tinvalid handle\n\n");
    return STATUS_SUCCESS;
  }

  BOOL flushed = TRUE;
  DWORD error = ERROR_SUCCESS;
  AcquireSRWLockShared(&ctx->HandleLock);
  if (MirrorIsValidHandle(ctx->Handle)) {
    flushed = FlushFileBuffers(ctx->Handle);
    if (!flushed) {
      error = GetLastError();
    }
  }
  ReleaseSRWLockShared(&ctx->HandleLock);

  if (flushed) {
    return STATUS_SUCCESS;
  }
  MirrorDbgPrint(L"\tflush error code = %lu\n", error);
  return DokanNtStatusFromWin32(error);
}

// Clears DLL-allocated DOKAN_FILE_INFORMATION fields while preserving
// StructSize and never writing past a smaller buffer supplied by an older 3.x
// dokan3.dll.
static void MirrorResetFileInfo(_Inout_ PDOKAN_FILE_INFORMATION OutInfo) {
  const ULONG structSize = OutInfo->StructSize;
  const size_t clearBytes =
      structSize < sizeof(*OutInfo) ? (size_t)structSize : sizeof(*OutInfo);
  if (clearBytes > sizeof(OutInfo->StructSize)) {
    ZeroMemory((PUCHAR)OutInfo + sizeof(OutInfo->StructSize),
               clearBytes - sizeof(OutInfo->StructSize));
  }
}

static NTSTATUS MirrorQueryFileInfoOnHandle(
    _In_ HANDLE Handle, _Inout_ PDOKAN_FILE_INFORMATION OutInfo) {
  MirrorResetFileInfo(OutInfo);
  IO_STATUS_BLOCK iosb;
  MIRROR_NT_FILE_STAT_INFORMATION statInfo;
  ZeroMemory(&statInfo, sizeof(statInfo));
  NTSTATUS status = MirrorNtQueryInformationFile(
      Handle, &iosb, &statInfo, sizeof(statInfo), MIRROR_FILE_STAT_INFORMATION);
  if (NT_SUCCESS(status)) {
    OutInfo->FileAttributes = statInfo.FileAttributes;
    OutInfo->NumberOfLinks = statInfo.NumberOfLinks;
    OutInfo->CreationTime = statInfo.CreationTime;
    OutInfo->LastAccessTime = statInfo.LastAccessTime;
    OutInfo->LastWriteTime = statInfo.LastWriteTime;
    OutInfo->ChangeTime = statInfo.ChangeTime;
    OutInfo->AllocationSize =
        MirrorEncodeAllocationSize(statInfo.AllocationSize, statInfo.EndOfFile);
    OutInfo->EndOfFile = statInfo.EndOfFile;
    OutInfo->FileIndex = (ULONG64)statInfo.FileId.QuadPart;
    if ((statInfo.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
      OutInfo->ReparseTag = statInfo.ReparseTag;
    }
    OutInfo->EffectiveAccess = statInfo.EffectiveAccess;
    OutInfo->Flags |= DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS;
    return STATUS_SUCCESS;
  }

  if (!MirrorIsUnsupportedInfoClassStatus(status)) {
    return status;
  }

  // Fallback for OS builds or remote servers without FileStatInformation.
  MIRROR_NT_FILE_ALL_INFORMATION allInfo;
  ZeroMemory(&allInfo, sizeof(allInfo));
  status = MirrorNtQueryInformationFile(
      Handle, &iosb, &allInfo, sizeof(allInfo), MIRROR_FILE_ALL_INFORMATION);
  if ((!NT_SUCCESS(status) && status != STATUS_BUFFER_OVERFLOW) ||
      iosb.Information <
          offsetof(MIRROR_NT_FILE_ALL_INFORMATION, NameInformation)) {
    return NT_SUCCESS(status) ? STATUS_INFO_LENGTH_MISMATCH : status;
  }

  OutInfo->FileAttributes = allInfo.BasicInformation.FileAttributes;
  OutInfo->NumberOfLinks = allInfo.StandardInformation.NumberOfLinks;
  OutInfo->CreationTime = allInfo.BasicInformation.CreationTime;
  OutInfo->LastAccessTime = allInfo.BasicInformation.LastAccessTime;
  OutInfo->LastWriteTime = allInfo.BasicInformation.LastWriteTime;
  OutInfo->ChangeTime = allInfo.BasicInformation.ChangeTime;
  OutInfo->AllocationSize =
      MirrorEncodeAllocationSize(allInfo.StandardInformation.AllocationSize,
                                 allInfo.StandardInformation.EndOfFile);
  OutInfo->EndOfFile = allInfo.StandardInformation.EndOfFile;
  OutInfo->FileIndex =
      (ULONG64)allInfo.InternalInformation.IndexNumber.QuadPart;
  OutInfo->ReparseTag = 0;
  // FileAllInformation does not report EffectiveAccess; leave
  // DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS clear and EffectiveAccess at 0.
  OutInfo->EffectiveAccess = 0;

  if ((OutInfo->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    MIRROR_NT_FILE_ATTRIBUTE_TAG_INFORMATION tagInfo;
    ZeroMemory(&tagInfo, sizeof(tagInfo));
    NTSTATUS tagStatus =
        MirrorNtQueryInformationFile(Handle, &iosb, &tagInfo, sizeof(tagInfo),
                                     MIRROR_FILE_ATTRIBUTE_TAG_INFORMATION);
    if (NT_SUCCESS(tagStatus)) {
      OutInfo->ReparseTag = tagInfo.ReparseTag;
    }
  }

  return STATUS_SUCCESS;
}

// Queries the zero-access subset of DOKAN_FILE_INFORMATION
// (FileStandardInformation and FileInternalInformation) on Ctx->Handle under
// shared HandleLock, returning ClosedStatus if MirrorCleanup already closed
// the backing handle. Timestamps, non-directory FileAttributes (left 0),
// ReparseTag, and EffectiveAccess (with DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS
// clear) intentionally stay zero because the Windows I/O Manager rejects
// user-mode queries for classes requiring FILE_READ_ATTRIBUTES before reaching
// Dokan.
static NTSTATUS MirrorQueryZeroAccessInfoForContext(
    _In_ PMIRROR_HANDLE_CONTEXT Ctx, _In_ NTSTATUS ClosedStatus,
    _Inout_ PDOKAN_FILE_INFORMATION OutInfo,
    _Out_opt_ PBOOL OutUnlinkedOrDeletePending) {
  MirrorResetFileInfo(OutInfo);
  if (OutUnlinkedOrDeletePending != NULL) {
    *OutUnlinkedOrDeletePending = FALSE;
  }
  NTSTATUS status = ClosedStatus;
  AcquireSRWLockShared(&Ctx->HandleLock);
  if (MirrorIsValidHandle(Ctx->Handle)) {
    IO_STATUS_BLOCK iosb;
    MIRROR_NT_FILE_STANDARD_INFORMATION stdInfo;
    ZeroMemory(&stdInfo, sizeof(stdInfo));
    status = MirrorNtQueryInformationFile(Ctx->Handle, &iosb, &stdInfo,
                                          sizeof(stdInfo),
                                          MIRROR_FILE_STANDARD_INFORMATION);
    if (NT_SUCCESS(status)) {
      if (OutUnlinkedOrDeletePending != NULL) {
        *OutUnlinkedOrDeletePending =
            (stdInfo.NumberOfLinks == 0 || stdInfo.DeletePending != 0);
      }
      if (stdInfo.Directory != 0) {
        OutInfo->FileAttributes = FILE_ATTRIBUTE_DIRECTORY;
      }
      OutInfo->NumberOfLinks = stdInfo.NumberOfLinks;
      OutInfo->AllocationSize =
          MirrorEncodeAllocationSize(stdInfo.AllocationSize, stdInfo.EndOfFile);
      OutInfo->EndOfFile = stdInfo.EndOfFile;

      MIRROR_NT_FILE_INTERNAL_INFORMATION internalInfo;
      ZeroMemory(&internalInfo, sizeof(internalInfo));
      NTSTATUS internalStatus = MirrorNtQueryInformationFile(
          Ctx->Handle, &iosb, &internalInfo, sizeof(internalInfo),
          MIRROR_FILE_INTERNAL_INFORMATION);
      if (NT_SUCCESS(internalStatus)) {
        OutInfo->FileIndex = (ULONG64)internalInfo.IndexNumber.QuadPart;
      }
    }
  }
  ReleaseSRWLockShared(&Ctx->HandleLock);
  return status;
}

// Queries metadata via a caller-impersonated transient attribute reopen when
// the live handle is closed or lacks FILE_READ_ATTRIBUTES. For a live handle,
// requires positive FileIdInformation verification before trusting transient
// metadata, and falls back to zero-access queries on Ctx->Handle if identity is
// missing or mismatched (after POSIX rename replacement), if the path is
// delete-pending, vacated, or blocked by a non-directory ancestor, or if the
// reopen gets STATUS_ACCESS_DENIED while Ctx->Handle is already unlinked or
// delete-pending (keeping STATUS_ACCESS_DENIED for live unreplaced files).
static _Success_(NT_SUCCESS(return)) NTSTATUS
    MirrorQueryFileInfoFallback(_In_ LPCWSTR FileName,
                                _In_opt_ PMIRROR_HANDLE_CONTEXT Ctx,
                                _In_ BOOL TriedLive,
                                _In_ const MIRROR_IMPERSONATION *Imp,
                                _Inout_ PDOKAN_FILE_INFORMATION OutInfo) {
  HANDLE transient = INVALID_HANDLE_VALUE;
  NTSTATUS openStatus = MirrorOpenAttrHandleInScope(FileName, Imp, &transient);
  if (NT_SUCCESS(openStatus)) {
    const BOOL sameObject =
        !TriedLive || Ctx == NULL ||
        (Ctx->HasFileIdentity &&
         MirrorVerifyFileIdentity(transient, &Ctx->FileIdentity));
    NTSTATUS status;
    if (sameObject) {
      status = MirrorQueryFileInfoOnHandle(transient, OutInfo);
    } else {
      status = MirrorQueryZeroAccessInfoForContext(
          Ctx, STATUS_FILE_DELETED, OutInfo,
          /*OutUnlinkedOrDeletePending=*/NULL);
    }
    if (MirrorIsValidHandle(transient)) {
      NtClose(transient);
    }
    return status;
  }
  if (Ctx == NULL || !TriedLive) {
    return openStatus;
  }
  if (openStatus == STATUS_DELETE_PENDING ||
      openStatus == STATUS_OBJECT_NAME_NOT_FOUND ||
      openStatus == STATUS_OBJECT_PATH_NOT_FOUND ||
      openStatus == STATUS_NOT_A_DIRECTORY) {
    return MirrorQueryZeroAccessInfoForContext(
        Ctx, openStatus, OutInfo, /*OutUnlinkedOrDeletePending=*/NULL);
  }
  if (openStatus == STATUS_ACCESS_DENIED) {
    BOOL unlinkedOrDeletePending = FALSE;
    NTSTATUS zeroStatus = MirrorQueryZeroAccessInfoForContext(
        Ctx, openStatus, OutInfo, &unlinkedOrDeletePending);
    if (NT_SUCCESS(zeroStatus) && unlinkedOrDeletePending) {
      return zeroStatus;
    }
    MirrorResetFileInfo(OutInfo);
  }
  return openStatus;
}

// Dokan contract (GetFileInformation):
// Populate DOKAN_FILE_INFORMATION (preserving DLL-initialized StructSize)
// including independent ChangeTime, FileIndex, ReparseTag, EffectiveAccess
// (with DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS when FileStatInformation
// succeeds, including literal 0), and AllocationSize (encoding true zero
// allocation on non-empty files via DOKAN_ALLOCATION_SIZE_ZERO). Falls back to
// a caller-impersonated transient attribute handle when the caller's handle was
// opened without FILE_READ_ATTRIBUTES; for a live handle, if that path-based
// open cannot be positively matched by FileIdInformation (missing or mismatched
// after POSIX rename displacement), fails with STATUS_DELETE_PENDING,
// STATUS_OBJECT_NAME_NOT_FOUND, STATUS_OBJECT_PATH_NOT_FOUND, or
// STATUS_NOT_A_DIRECTORY, or fails with STATUS_ACCESS_DENIED when the live
// handle is already unlinked or delete-pending, falls back to zero-access
// queries (FileStandardInformation + FileInternalInformation) on the live
// handle so zero-access info classes succeed without relaxing DACLs.
static NTSTATUS DOKAN_CALLBACK MirrorGetFileInformation(
    LPCWSTR FileName, PDOKAN_FILE_INFORMATION HandleFileInformation,
    const DOKAN_FILE_INFO *DokanFileInfo) {
  if (HandleFileInformation == NULL ||
      HandleFileInformation->StructSize < DOKAN_FILE_INFORMATION_V3_0_SIZE) {
    return STATUS_INVALID_PARAMETER;
  }
  PMIRROR_HANDLE_CONTEXT ctx = MirrorGetContext(DokanFileInfo);
  HANDLE openerToken = MirrorGetOpenerToken(ctx);
  BOOL triedLive = FALSE;

  MirrorDbgPrint(L"GetFileInfo : %ls\n", FileName);

  // Impersonate the caller around FileStatInformation and any transient
  // fallback open (outside HandleLock) so NTFS computes EffectiveAccess and
  // enforces DACLs against the caller's token under /p.
  MIRROR_IMPERSONATION imp;
  NTSTATUS status = MirrorBeginImpersonation(openerToken, &imp);
  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"\tGetFileInfo impersonation error = 0x%08lx\n\n",
                   (unsigned long)status);
    return status;
  }

  status = STATUS_INVALID_HANDLE;
  if (ctx != NULL) {
    AcquireSRWLockShared(&ctx->HandleLock);
    if (MirrorIsValidHandle(ctx->Handle)) {
      status = MirrorQueryFileInfoOnHandle(ctx->Handle, HandleFileInformation);
      triedLive = TRUE;
    }
    ReleaseSRWLockShared(&ctx->HandleLock);
  }

  if (!triedLive || status == STATUS_ACCESS_DENIED) {
    status = MirrorQueryFileInfoFallback(FileName, ctx, triedLive, &imp,
                                         HandleFileInformation);
  }

  MirrorEndImpersonation(&imp);

  if (NT_SUCCESS(status)) {
    MirrorDbgPrint(L"\tFILE ATTRIBUTE = 0x%lx, EOF = %I64d\n",
                   HandleFileInformation->FileAttributes,
                   HandleFileInformation->EndOfFile.QuadPart);
  } else {
    MirrorDbgPrint(L"\tGetFileInfo error = 0x%08lx\n", (unsigned long)status);
  }
  return status;
}

static void MirrorUnpackDirEntry(_In_ ULONG InfoClass,
                                 _In_ const UCHAR *EntryPtr,
                                 _Out_ PDOKAN_FIND_DATA OutFindData,
                                 _Out_ PULONG OutNextEntryOffset,
                                 _Out_ PULONG OutNameLen,
                                 _Out_ const WCHAR **OutNamePtr) {
  ZeroMemory(OutFindData, sizeof(*OutFindData));
  OutFindData->StructSize = (ULONG)sizeof(*OutFindData);
  if (InfoClass == MIRROR_FILE_ID_EXTD_BOTH_DIR_INFORMATION) {
    const MIRROR_NT_FILE_ID_EXTD_BOTH_DIR_INFORMATION *entry =
        (const MIRROR_NT_FILE_ID_EXTD_BOTH_DIR_INFORMATION *)EntryPtr;
    *OutNextEntryOffset = entry->NextEntryOffset;
    *OutNameLen = entry->FileNameLength;
    *OutNamePtr = entry->FileName;
    OutFindData->FileAttributes = entry->FileAttributes;
    if ((entry->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
      OutFindData->ReparseTag = entry->ReparsePointTag;
    }
    OutFindData->CreationTime = entry->CreationTime;
    OutFindData->LastAccessTime = entry->LastAccessTime;
    OutFindData->LastWriteTime = entry->LastWriteTime;
    OutFindData->ChangeTime = entry->ChangeTime;
    OutFindData->AllocationSize =
        MirrorEncodeAllocationSize(entry->AllocationSize, entry->EndOfFile);
    OutFindData->EndOfFile = entry->EndOfFile;
    memcpy(&OutFindData->FileIndex, entry->FileId.Identifier,
           sizeof(OutFindData->FileIndex));
  } else {
    const MIRROR_NT_FILE_ID_BOTH_DIR_INFORMATION *entry =
        (const MIRROR_NT_FILE_ID_BOTH_DIR_INFORMATION *)EntryPtr;
    *OutNextEntryOffset = entry->NextEntryOffset;
    *OutNameLen = entry->FileNameLength;
    *OutNamePtr = entry->FileName;
    OutFindData->FileAttributes = entry->FileAttributes;
    if ((entry->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
      OutFindData->ReparseTag = entry->EaSize;
    }
    OutFindData->CreationTime = entry->CreationTime;
    OutFindData->LastAccessTime = entry->LastAccessTime;
    OutFindData->LastWriteTime = entry->LastWriteTime;
    OutFindData->ChangeTime = entry->ChangeTime;
    OutFindData->AllocationSize =
        MirrorEncodeAllocationSize(entry->AllocationSize, entry->EndOfFile);
    OutFindData->EndOfFile = entry->EndOfFile;
    OutFindData->FileIndex = (ULONG64)entry->FileId.QuadPart;
  }
}

static NTSTATUS MirrorEmitDirEntry(_In_ BOOL RootFolder, _In_ LPCWSTR EntryName,
                                   _Inout_ PDOKAN_FIND_DATA FindData,
                                   _In_ PFillFindData FillFindData,
                                   _In_ const DOKAN_FILE_INFO *DokanFileInfo,
                                   _Inout_ int *Count) {
  // Volume root directory does not expose "." and ".." entries.
  if (RootFolder &&
      (wcscmp(EntryName, L".") == 0 || wcscmp(EntryName, L"..") == 0)) {
    return STATUS_SUCCESS;
  }
  FindData->FileName = EntryName;
  // Stop immediately if Dokan's entry collector returns anything other than
  // STATUS_SUCCESS (such as STATUS_BUFFER_OVERFLOW or an NT_ERROR status).
  NTSTATUS fillStatus = FillFindData(FindData, DokanFileInfo);
  if (fillStatus != STATUS_SUCCESS) {
    return fillStatus;
  }
  (*Count)++;
  return STATUS_SUCCESS;
}

static NTSTATUS MirrorEnumDirectoryOnHandle(
    _In_ HANDLE Handle, _In_ BOOL Synchronous, _In_ LPCWSTR FileName,
    _In_ PFillFindData FillFindData,
    _In_ const DOKAN_FILE_INFO *DokanFileInfo) {
  PUCHAR dirBuf = (PUCHAR)malloc(MIRROR_DIR_ENUM_BUFFER_SIZE);
  if (dirBuf == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  MIRROR_NAME_BUFFER nameBuf;
  MirrorInitNameBuffer(&nameBuf);
  NTSTATUS status = STATUS_SUCCESS;
  int count = 0;

  BOOL rootFolder = MirrorIsMountRootPath(FileName);
  ULONG infoClass = MIRROR_FILE_ID_EXTD_BOTH_DIR_INFORMATION;
  BOOLEAN restartScan = TRUE;

  for (;;) {
    IO_STATUS_BLOCK iosb;
    status = MirrorQueryDirectoryFile(Handle, Synchronous, &iosb, dirBuf,
                                      MIRROR_DIR_ENUM_BUFFER_SIZE, infoClass,
                                      FALSE, NULL, restartScan);
    if (restartScan && infoClass == MIRROR_FILE_ID_EXTD_BOTH_DIR_INFORMATION &&
        MirrorIsUnsupportedInfoClassStatus(status)) {
      infoClass = MIRROR_FILE_ID_BOTH_DIR_INFORMATION;
      continue;
    }
    if (status == STATUS_NO_MORE_FILES || status == STATUS_NO_SUCH_FILE) {
      status = STATUS_SUCCESS;
      break;
    }
    if (!NT_SUCCESS(status)) {
      MirrorDbgPrint(L"\tNtQueryDirectoryFile error = 0x%08lx\n\n",
                     (unsigned long)status);
      goto cleanup;
    }

    restartScan = FALSE;
    if (iosb.Information == 0) {
      break;
    }
    if (iosb.Information > MIRROR_DIR_ENUM_BUFFER_SIZE) {
      status = STATUS_INTERNAL_ERROR;
      goto cleanup;
    }

    size_t totalBytes = (size_t)iosb.Information;
    size_t offset = 0;
    size_t headerSize =
        offsetof(MIRROR_NT_FILE_ID_BOTH_DIR_INFORMATION, FileName);
    if (infoClass == MIRROR_FILE_ID_EXTD_BOTH_DIR_INFORMATION) {
      headerSize =
          offsetof(MIRROR_NT_FILE_ID_EXTD_BOTH_DIR_INFORMATION, FileName);
    }

    for (;;) {
      if (offset > totalBytes || headerSize > totalBytes - offset) {
        status = STATUS_INTERNAL_ERROR;
        goto cleanup;
      }

      DOKAN_FIND_DATA dokanFindData;
      ULONG nextEntryOffset = 0;
      ULONG nameLen = 0;
      const WCHAR *namePtr = NULL;
      MirrorUnpackDirEntry(infoClass, dirBuf + offset, &dokanFindData,
                           &nextEntryOffset, &nameLen, &namePtr);

      if ((size_t)nameLen > totalBytes - offset - headerSize) {
        status = STATUS_INTERNAL_ERROR;
        goto cleanup;
      }

      LPCWSTR entryName = NULL;
      status = MirrorCopyCountedName(namePtr, nameLen, &nameBuf, &entryName);
      if (!NT_SUCCESS(status)) {
        goto cleanup;
      }

      status = MirrorEmitDirEntry(rootFolder, entryName, &dokanFindData,
                                  FillFindData, DokanFileInfo, &count);
      if (status != STATUS_SUCCESS) {
        goto cleanup;
      }

      if (nextEntryOffset == 0) {
        break;
      }
      if ((size_t)nextEntryOffset > totalBytes - offset) {
        status = STATUS_INTERNAL_ERROR;
        goto cleanup;
      }
      offset += nextEntryOffset;
    }
  }

  MirrorDbgPrint(L"\tFindFiles returned %d entries in %ls\n\n", count,
                 FileName);

cleanup:
  MirrorFreeNameBuffer(&nameBuf);
  free(dirBuf);
  return status;
}

// Dokan contract (FindFiles):
// Enumerate all entries in a single call and return STATUS_SUCCESS (Dokan
// caches and filters wildcard patterns centrally when FindFilesWithPattern is
// NULL). Stop immediately and return FillFindData's status when it is not
// STATUS_SUCCESS (such as STATUS_BUFFER_OVERFLOW or an NT_ERROR status).
static NTSTATUS DOKAN_CALLBACK
MirrorFindFiles(LPCWSTR FileName, PFillFindData FillFindData, ULONG FindFlags,
                const DOKAN_FILE_INFO *DokanFileInfo) {
  UNREFERENCED_PARAMETER(FindFlags);

  PMIRROR_HANDLE_CONTEXT ctx = MirrorGetContext(DokanFileInfo);
  NTSTATUS status = STATUS_INVALID_HANDLE;
  BOOL triedLive = FALSE;

  MirrorDbgPrint(L"FindFiles : %ls\n", FileName);

  if (ctx != NULL) {
    AcquireSRWLockShared(&ctx->HandleLock);
    if (MirrorIsValidHandle(ctx->Handle)) {
      status = MirrorEnumDirectoryOnHandle(
          ctx->Handle, ctx->Synchronous, FileName, FillFindData, DokanFileInfo);
      triedLive = TRUE;
    }
    ReleaseSRWLockShared(&ctx->HandleLock);
    if (triedLive) {
      return status;
    }
  }

  HANDLE transient = INVALID_HANDLE_VALUE;
  status = MirrorOpenTransientNtHandle(
      FileName, MirrorGetOpenerToken(ctx), FILE_LIST_DIRECTORY | SYNCHRONIZE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      FILE_DIRECTORY_FILE | FILE_OPEN_FOR_BACKUP_INTENT |
          FILE_SYNCHRONOUS_IO_NONALERT,
      &transient);
  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"\ttransient dir open failed: 0x%08lx\n\n",
                   (unsigned long)status);
    return status;
  }

  status = MirrorEnumDirectoryOnHandle(transient, TRUE, FileName, FillFindData,
                                       DokanFileInfo);
  NtClose(transient);
  return status;
}

// Dokan contract (SetFileDisposition):
// Unified file + directory delete disposition callback. Never allow marking
// the mounted root directory L"\\" (or its $INDEX_ALLOCATION aliases) for
// deletion (probe emptiness read-only on a transient handle to report
// STATUS_DIRECTORY_NOT_EMPTY vs STATUS_CANNOT_DELETE without perturbing caller
// directory cursors or marking the backing root delete-pending).
static NTSTATUS DOKAN_CALLBACK
MirrorSetFileDisposition(LPCWSTR FileName, ULONG DispositionFlags,
                         const DOKAN_FILE_INFO *DokanFileInfo) {
  PMIRROR_HANDLE_CONTEXT ctx = MirrorGetContext(DokanFileInfo);
  MirrorDbgPrint(L"SetFileDisposition %ls - flags=0x%lx, DeletePending=%u\n",
                 FileName, DispositionFlags,
                 (unsigned)DokanFileInfo->DeletePending);

  if (ctx == NULL) {
    MirrorDbgPrint(L"\tinvalid handle\n\n");
    return STATUS_INVALID_HANDLE;
  }

  // Forward flags backed by dokan3.sys disposition tracking. Keep
  // FILE_DISPOSITION_ON_CLOSE so clearing FILE_DELETE_ON_CLOSE also cancels it
  // on the backing NTFS handle (MirrorCreateFile forwards FILE_DELETE_ON_CLOSE
  // directly); do not forward FILE_DISPOSITION_POSIX_SEMANTICS.
  ULONG flags =
      DispositionFlags & (FILE_DISPOSITION_DELETE | FILE_DISPOSITION_ON_CLOSE |
                          FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE);

  if (MirrorIsMountRootPath(FileName)) {
    BOOL handleValid = FALSE;
    AcquireSRWLockShared(&ctx->HandleLock);
    handleValid = MirrorIsValidHandle(ctx->Handle);
    ReleaseSRWLockShared(&ctx->HandleLock);

    if (!handleValid) {
      MirrorDbgPrint(L"\tinvalid handle\n\n");
      return STATUS_INVALID_HANDLE;
    }
    if ((flags & FILE_DISPOSITION_DELETE) == 0) {
      return STATUS_SUCCESS;
    }

    BOOL isEmpty = FALSE;
    NTSTATUS probeStatus =
        MirrorProbeDirectoryEmpty(L"\\", ctx->OpenerToken, &isEmpty);
    if (NT_SUCCESS(probeStatus) && !isEmpty) {
      MirrorDbgPrint(L"\tSetFileDisposition root not empty\n\n");
      return STATUS_DIRECTORY_NOT_EMPTY;
    }
    MirrorDbgPrint(L"\tSetFileDisposition root cannot be deleted\n\n");
    return STATUS_CANNOT_DELETE;
  }

  NTSTATUS status = STATUS_INVALID_HANDLE;
  AcquireSRWLockShared(&ctx->HandleLock);
  if (MirrorIsValidHandle(ctx->Handle)) {
    status = MirrorSetDispositionOnHandle(ctx->Handle, flags);
    if (NT_SUCCESS(status) && (flags & FILE_DISPOSITION_ON_CLOSE) != 0 &&
        (flags & FILE_DISPOSITION_DELETE) == 0) {
      InterlockedExchange(&ctx->OpenedDeleteOnClose, 0);
    }
  }
  ReleaseSRWLockShared(&ctx->HandleLock);

  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"\tSetFileDisposition error = 0x%08lx\n\n",
                   (unsigned long)status);
  }
  return status;
}

static NTSTATUS MirrorResolveRenameTarget(_In_ LPCWSTR FileName,
                                          _In_ LPCWSTR NewFileName,
                                          _Out_ PMIRROR_NT_PATH NtNewPath,
                                          _Out_ PHANDLE OutRootDirectory,
                                          _Out_ LPCWSTR *OutTargetName,
                                          _Out_ size_t *OutTargetChars) {
  MirrorInitNtPath(NtNewPath);
  *OutRootDirectory = NULL;
  *OutTargetName = NULL;
  *OutTargetChars = 0;

  if (NewFileName[0] == L':') {
    size_t chars = wcsnlen(NewFileName, MIRROR_MAX_NT_PATH_CHARS + 1);
    if (chars > MIRROR_MAX_NT_PATH_CHARS) {
      return STATUS_NAME_TOO_LONG;
    }
    *OutTargetName = NewFileName;
    *OutTargetChars = chars;
    return STATUS_SUCCESS;
  }

  size_t srcBaseLen = 0;
  size_t dstBaseLen = 0;
  LPCWSTR srcStream = NULL;
  LPCWSTR dstStream = NULL;
  MirrorSplitStreamSuffix(FileName, &srcBaseLen, &srcStream);
  MirrorSplitStreamSuffix(NewFileName, &dstBaseLen, &dstStream);

  // NewFileName[0] == L':' already returned above, whereas dokan3.sys omits
  // the leading '\\' on root-handle-relative stream opens (FileName = L":ads")
  // while root-relative rename targets carry L"\\:new".
  BOOL srcIsRootBase = (srcBaseLen == 0 && srcStream != NULL) ||
                       (srcBaseLen == 1 && FileName[0] == L'\\');
  BOOL dstIsRootBase = dstBaseLen == 1 && NewFileName[0] == L'\\';

  BOOL sameBaseStreamRename = FALSE;
  if (dstStream != NULL) {
    if (srcIsRootBase && dstIsRootBase) {
      sameBaseStreamRename = TRUE;
    } else if (srcBaseLen == dstBaseLen && srcBaseLen > 0 &&
               srcBaseLen <= (size_t)INT_MAX) {
      BOOL ignoreCase = !g_CaseSensitive;
      if (CompareStringOrdinal(FileName, (int)srcBaseLen, NewFileName,
                               (int)dstBaseLen, ignoreCase) == CSTR_EQUAL) {
        sameBaseStreamRename = TRUE;
      }
    }
  }

  if (sameBaseStreamRename) {
    size_t chars = wcsnlen(dstStream, MIRROR_MAX_NT_PATH_CHARS + 1);
    if (chars > MIRROR_MAX_NT_PATH_CHARS) {
      return STATUS_NAME_TOO_LONG;
    }
    *OutTargetName = dstStream;
    *OutTargetChars = chars;
    return STATUS_SUCCESS;
  }

  // Under /p, pass the startup-opened backing root handle with a root-relative
  // path so FileRenameInformation bypasses the caller's DosDevices map.
  HANDLE rootDir = MirrorGetRootDirectoryHandle();
  if (MirrorIsValidHandle(rootDir) && NewFileName[0] == L'\\' &&
      NewFileName[1] != L'\0' && NewFileName[1] != L'\\' &&
      NewFileName[1] != L':') {
    LPCWSTR relTarget = NewFileName + 1;
    size_t chars = wcsnlen(relTarget, MIRROR_MAX_NT_PATH_CHARS + 1);
    if (chars > MIRROR_MAX_NT_PATH_CHARS) {
      return STATUS_NAME_TOO_LONG;
    }
    *OutRootDirectory = rootDir;
    *OutTargetName = relTarget;
    *OutTargetChars = chars;
    return STATUS_SUCCESS;
  }

  NTSTATUS pathStatus = MirrorBuildNtPath(NtNewPath, NewFileName);
  if (!NT_SUCCESS(pathStatus)) {
    return pathStatus;
  }
  *OutTargetName = NtNewPath->Buffer;
  *OutTargetChars = (size_t)(NtNewPath->Us.Length / sizeof(WCHAR));
  return STATUS_SUCCESS;
}

// FileRenameInformationEx flags forwarded unconditionally to the backing
// volume (without falling back to class 10 when any extended flag is set, so
// backing volumes without POSIX rename such as FAT32/exFAT reject 0x02).
// FILE_SUPPORTS_POSIX_UNLINK_RENAME stays off in MirrorGetVolumeInformation
// until FILE_DISPOSITION_POSIX_SEMANTICS is also supported.
#define MIRROR_RENAME_BASE_FLAGS                                 \
  (FILE_RENAME_REPLACE_IF_EXISTS | FILE_RENAME_POSIX_SEMANTICS | \
   FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE |                  \
   FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE |            \
   FILE_RENAME_IGNORE_READONLY_ATTRIBUTE)

// Storage-reserve resize flags (0x1B0) require manage-volume access per the
// WDK and [MS-FSCC] 2.4.43.
#define MIRROR_RENAME_SR_RESIZE_FLAGS \
  (FILE_RENAME_PRESERVE_AVAILABLE_SPACE | FILE_RENAME_FORCE_RESIZE_SR)

static NTSTATUS MirrorValidateRenameFlags(_In_ ULONG RenameFlags) {
  ULONG allowedFlags = MIRROR_RENAME_BASE_FLAGS;
  if (g_ImpersonateCallerUser) {
    // mirror.c enables SE_MANAGE_VOLUME_NAME on the process token for
    // FileValidDataLengthInformation, so a backing handle opened without /p
    // carries the mirror process's open-time privilege. Forward 0x1B0 only
    // under /p, where both ctx->Handle and the rename call impersonate
    // ctx->OpenerToken, so callers cannot borrow the mirror process privilege.
    allowedFlags |= MIRROR_RENAME_SR_RESIZE_FLAGS;
  }
  if ((RenameFlags & ~allowedFlags) != 0) {
    return STATUS_NOT_SUPPORTED;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS MirrorSetRenameForContext(
    _In_ PMIRROR_HANDLE_CONTEXT Ctx,
    _Inout_updates_bytes_(BufferSize)
        PMIRROR_NT_FILE_RENAME_INFORMATION RenameInfo,
    _In_ ULONG BufferSize, _In_ ULONG RenameFlags) {
  NTSTATUS status = STATUS_INVALID_HANDLE;
  // Hold HandleLock shared across both attempts (matching
  // MirrorSetFileDisposition + MirrorSetDispositionOnHandle) so a concurrent
  // MirrorCleanup cannot close the handle between class 65 and the fallback.
  AcquireSRWLockShared(&Ctx->HandleLock);
  if (MirrorIsValidHandle(Ctx->Handle)) {
    IO_STATUS_BLOCK iosb;
    RenameInfo->Flags = RenameFlags;
    status =
        MirrorNtSetInformationFile(Ctx->Handle, &iosb, RenameInfo, BufferSize,
                                   MIRROR_FILE_RENAME_INFORMATION_EX);
    // Fall back to legacy FileRenameInformation (class 10) for backing
    // filesystems without class 65 (such as FAT32 and exFAT) only when no
    // extended flags are set, so extended flags are never silently dropped.
    // Because MirrorIsUnsupportedInfoClassStatus also matches
    // STATUS_INVALID_PARAMETER and STATUS_NOT_SUPPORTED, a genuine error with
    // either status on a class 65-capable volume is retried and reproduced.
    if ((RenameFlags & ~(ULONG)FILE_RENAME_REPLACE_IF_EXISTS) == 0 &&
        MirrorIsUnsupportedInfoClassStatus(status)) {
      RenameInfo->Flags = 0;
      RenameInfo->ReplaceIfExists =
          (BOOLEAN)((RenameFlags & FILE_RENAME_REPLACE_IF_EXISTS) != 0);
      status =
          MirrorNtSetInformationFile(Ctx->Handle, &iosb, RenameInfo, BufferSize,
                                     MIRROR_FILE_RENAME_INFORMATION);
    }
  }
  ReleaseSRWLockShared(&Ctx->HandleLock);
  return status;
}

// Dokan contract (MoveFile):
// Renames or moves an open file, directory, or alternate data stream via
// FileRenameInformationEx (class 65), forwarding an explicit flag allowlist
// (and storage-reserve resize flags 0x1B0 only under /p) and rejecting
// unsupported flags with STATUS_NOT_SUPPORTED. Falls back to legacy class 10
// only when no extended flags are set. For same-base-file stream renames,
// dokan3.sys prepends the base path to NewFileName, whereas NTFS requires only
// the ":stream" suffix; extract that suffix whenever the base paths match.
static NTSTATUS DOKAN_CALLBACK
MirrorMoveFile(LPCWSTR FileName, LPCWSTR NewFileName, ULONG RenameFlags,
               const DOKAN_FILE_INFO *DokanFileInfo) {
  PMIRROR_HANDLE_CONTEXT ctx = MirrorGetContext(DokanFileInfo);
  if (ctx == NULL) {
    MirrorDbgPrint(L"MoveFile %ls -> %ls\n\tinvalid handle\n\n", FileName,
                   NewFileName);
    return STATUS_INVALID_HANDLE;
  }

  if (NewFileName == NULL || NewFileName[0] == L'\0') {
    return STATUS_INVALID_PARAMETER;
  }

  NTSTATUS flagStatus = MirrorValidateRenameFlags(RenameFlags);
  if (!NT_SUCCESS(flagStatus)) {
    MirrorDbgPrint(L"MoveFile %ls -> %ls: unsupported flags=0x%lx\n\n",
                   FileName, NewFileName, RenameFlags);
    return flagStatus;
  }

  MIRROR_NT_PATH ntNewPath;
  HANDLE rootDirectory = NULL;
  LPCWSTR targetName = NULL;
  size_t targetChars = 0;
  NTSTATUS resolveStatus =
      MirrorResolveRenameTarget(FileName, NewFileName, &ntNewPath,
                                &rootDirectory, &targetName, &targetChars);
  if (!NT_SUCCESS(resolveStatus)) {
    MirrorFreeNtPath(&ntNewPath);
    return resolveStatus;
  }
  if (targetName == NULL || targetChars == 0) {
    MirrorFreeNtPath(&ntNewPath);
    return STATUS_INVALID_PARAMETER;
  }

  MirrorDbgPrint(L"MoveFile %ls -> %ls (target=%ls, flags=0x%lx)\n\n", FileName,
                 NewFileName, targetName, RenameFlags);

  size_t nameBytes = targetChars * sizeof(WCHAR);
  size_t headerBytes = offsetof(MIRROR_NT_FILE_RENAME_INFORMATION, FileName);
  size_t bufferSize = headerBytes + nameBytes;
  if (bufferSize < sizeof(MIRROR_NT_FILE_RENAME_INFORMATION)) {
    bufferSize = sizeof(MIRROR_NT_FILE_RENAME_INFORMATION);
  }

  PMIRROR_NT_FILE_RENAME_INFORMATION renameInfo =
      (PMIRROR_NT_FILE_RENAME_INFORMATION)malloc(bufferSize);
  if (renameInfo == NULL) {
    MirrorFreeNtPath(&ntNewPath);
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  ZeroMemory(renameInfo, bufferSize);
  renameInfo->RootDirectory = rootDirectory;
  renameInfo->FileNameLength = (ULONG)nameBytes;
  memcpy(renameInfo->FileName, targetName, nameBytes);

  // Impersonate the caller around FileRenameInformationEx (outside HandleLock)
  // so NTFS enforces target-directory FILE_ADD_FILE, traverse, overwrite
  // (including FILE_WRITE_ATTRIBUTES for
  // FILE_RENAME_IGNORE_READONLY_ATTRIBUTE), and storage-reserve privilege
  // checks against the caller's token under /p.
  MIRROR_IMPERSONATION imp;
  NTSTATUS status = MirrorBeginImpersonation(ctx->OpenerToken, &imp);
  if (NT_SUCCESS(status)) {
    status = MirrorSetRenameForContext(ctx, renameInfo, (ULONG)bufferSize,
                                       RenameFlags);
    MirrorEndImpersonation(&imp);
  }

  free(renameInfo);
  MirrorFreeNtPath(&ntNewPath);

  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"\tMoveFile error = 0x%08lx\n", (unsigned long)status);
  }
  return status;
}

// Dokan contract (LockFile / UnlockFile):
// Invoked only when DOKAN_OPTION_FILELOCK_USER_MODE (/f) is enabled; otherwise
// dokan3.sys manages byte-range locks in kernel mode. Forwards directly to
// NtLockFile / NtUnlockFile so unsigned 64-bit ranges, Key, and
// DOKAN_LOCK_EXCLUSIVE are preserved. Because 3.0.0 callbacks are synchronous
// without cancel notifications (#1386), MirrorLockHandle always passes
// FailImmediately = TRUE (returning STATUS_LOCK_NOT_GRANTED on contention,
// even when DOKAN_LOCK_FAIL_IMMEDIATELY is clear) to prevent phantom locks
// after IRP cancellation or DOKAN_OPTIONS.Timeout, MirrorCleanup deadlocks on
// exclusive HandleLock, promoted synchronous FILE_OBJECT deadlocks on
// overlapped opens, and pull-thread exhaustion.
static NTSTATUS DOKAN_CALLBACK MirrorLockFile(
    LPCWSTR FileName, ULONGLONG ByteOffset, ULONGLONG Length, ULONG Key,
    ULONG LockFlags, const DOKAN_FILE_INFO *DokanFileInfo) {
  MirrorDbgPrint(L"LockFile %ls offset=%I64u len=%I64u key=0x%lx flags=0x%lx\n",
                 FileName, ByteOffset, Length, (unsigned long)Key,
                 (unsigned long)LockFlags);
  NTSTATUS status = MirrorLockHandle(MirrorGetContext(DokanFileInfo),
                                     ByteOffset, Length, Key, LockFlags);
  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"\tLockFile error = 0x%08lx\n\n", (unsigned long)status);
  } else {
    MirrorDbgPrint(L"\tsuccess\n\n");
  }
  return status;
}

static NTSTATUS DOKAN_CALLBACK
MirrorUnlockFile(LPCWSTR FileName, ULONGLONG ByteOffset, ULONGLONG Length,
                 ULONG Key, const DOKAN_FILE_INFO *DokanFileInfo) {
  MirrorDbgPrint(L"UnlockFile %ls offset=%I64u len=%I64u key=0x%lx\n", FileName,
                 ByteOffset, Length, (unsigned long)Key);
  NTSTATUS status = MirrorUnlockHandle(MirrorGetContext(DokanFileInfo),
                                       ByteOffset, Length, Key);
  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"\tUnlockFile error = 0x%08lx\n\n", (unsigned long)status);
  } else {
    MirrorDbgPrint(L"\tsuccess\n\n");
  }
  return status;
}

// Dokan contract (SetEndOfFile / SetAllocationSize / SetValidDataLength /
// SetFileBasicInformation):
// Forward NT file size and atomic basic-info updates directly to the backing
// handle. Note that Dokan validates caller SeManageVolumePrivilege centrally
// before dispatching SetValidDataLength.
static NTSTATUS DOKAN_CALLBACK
MirrorSetEndOfFile(LPCWSTR FileName, LONGLONG ByteOffset,
                   const DOKAN_FILE_INFO *DokanFileInfo) {
  MirrorDbgPrint(L"SetEndOfFile %ls, %I64d\n", FileName, ByteOffset);
  MIRROR_NT_FILE_END_OF_FILE_INFORMATION eofInfo;
  eofInfo.EndOfFile.QuadPart = ByteOffset;
  NTSTATUS status = MirrorSetInfoForContext(
      MirrorGetContext(DokanFileInfo), &eofInfo, sizeof(eofInfo),
      MIRROR_FILE_END_OF_FILE_INFORMATION);
  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"\tSetEndOfFile error = 0x%08lx\n\n",
                   (unsigned long)status);
  }
  return status;
}

static NTSTATUS DOKAN_CALLBACK MirrorSetAllocationSize(
    LPCWSTR FileName, LONGLONG AllocSize, DOKAN_MUTATION_RESULT *Result,
    const DOKAN_FILE_INFO *DokanFileInfo) {
  if (Result == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  MirrorDbgPrint(L"SetAllocationSize %ls, %I64d\n", FileName, AllocSize);
  PMIRROR_HANDLE_CONTEXT ctx = MirrorGetContext(DokanFileInfo);
  if (ctx == NULL) {
    return STATUS_INVALID_HANDLE;
  }

  MIRROR_NT_FILE_ALLOCATION_INFORMATION allocInfo;
  allocInfo.AllocationSize.QuadPart = AllocSize;
  MIRROR_NT_FILE_STANDARD_INFORMATION stdInfo;
  ZeroMemory(&stdInfo, sizeof(stdInfo));
  NTSTATUS status = STATUS_INVALID_HANDLE;
  NTSTATUS queryStatus = STATUS_INVALID_HANDLE;

  AcquireSRWLockShared(&ctx->HandleLock);
  if (MirrorIsValidHandle(ctx->Handle)) {
    IO_STATUS_BLOCK iosb;
    status = MirrorNtSetInformationFile(ctx->Handle, &iosb, &allocInfo,
                                        sizeof(allocInfo),
                                        MIRROR_FILE_ALLOCATION_INFORMATION);
    if (NT_SUCCESS(status)) {
      queryStatus = MirrorNtQueryInformationFile(
          ctx->Handle, &iosb, &stdInfo, sizeof(stdInfo),
          MIRROR_FILE_STANDARD_INFORMATION);
    }
  }
  ReleaseSRWLockShared(&ctx->HandleLock);

  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"\tSetAllocationSize error = 0x%08lx\n\n",
                   (unsigned long)status);
    return status;
  }
  if (queryStatus == STATUS_ACCESS_DENIED && ctx->HasFileIdentity) {
    queryStatus =
        MirrorQueryVerifiedTransientStandardInfo(FileName, ctx, &stdInfo);
  }
  // Report raw non-negative AllocationSize (never DOKAN_ALLOCATION_SIZE_ZERO).
  if (NT_SUCCESS(queryStatus) && stdInfo.EndOfFile.QuadPart >= 0 &&
      stdInfo.AllocationSize.QuadPart >= 0) {
    Result->EndOfFile = stdInfo.EndOfFile;
    Result->AllocationSize = stdInfo.AllocationSize;
    Result->Flags |= DOKAN_MUTATION_RESULT_HAS_SIZES;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS DOKAN_CALLBACK
MirrorSetValidDataLength(LPCWSTR FileName, LONGLONG ValidDataLength,
                         const DOKAN_FILE_INFO *DokanFileInfo) {
  MirrorDbgPrint(L"SetValidDataLength %ls, %I64d\n", FileName, ValidDataLength);
  MIRROR_NT_FILE_VALID_DATA_LENGTH_INFORMATION vdlInfo;
  vdlInfo.ValidDataLength.QuadPart = ValidDataLength;
  NTSTATUS status = MirrorSetInfoForContext(
      MirrorGetContext(DokanFileInfo), &vdlInfo, sizeof(vdlInfo),
      MIRROR_FILE_VALID_DATA_LENGTH_INFORMATION);
  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"\tSetValidDataLength error = 0x%08lx\n\n",
                   (unsigned long)status);
  }
  return status;
}

static NTSTATUS DOKAN_CALLBACK MirrorSetFileBasicInformation(
    LPCWSTR FileName, const DOKAN_BASIC_INFORMATION *BasicInfo,
    const DOKAN_FILE_INFO *DokanFileInfo) {
  MirrorDbgPrint(L"SetFileBasicInformation %ls 0x%lx\n", FileName,
                 BasicInfo->FileAttributes);

  MIRROR_NT_FILE_BASIC_INFORMATION ntBasic;
  ZeroMemory(&ntBasic, sizeof(ntBasic));
  ntBasic.CreationTime = BasicInfo->CreationTime;
  ntBasic.LastAccessTime = BasicInfo->LastAccessTime;
  ntBasic.LastWriteTime = BasicInfo->LastWriteTime;
  ntBasic.ChangeTime = BasicInfo->ChangeTime;
  ntBasic.FileAttributes = BasicInfo->FileAttributes;

  NTSTATUS status =
      MirrorSetInfoForContext(MirrorGetContext(DokanFileInfo), &ntBasic,
                              sizeof(ntBasic), MIRROR_FILE_BASIC_INFORMATION);
  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"\tSetFileBasicInformation error = 0x%08lx\n\n",
                   (unsigned long)status);
  } else {
    MirrorDbgPrint(L"\n");
  }
  return status;
}

static NTSTATUS MirrorQuerySecurityOnHandle(
    _In_ HANDLE Handle, _In_ SECURITY_INFORMATION SecInfo,
    _Out_writes_bytes_opt_(BufferLength)
        PSECURITY_DESCRIPTOR SecurityDescriptor,
    _In_ ULONG BufferLength, _Out_ PULONG LengthNeeded) {
  *LengthNeeded = 0;
  NTSTATUS status = NtQuerySecurityObject(Handle, SecInfo, SecurityDescriptor,
                                          BufferLength, LengthNeeded);
  // Dokan's DispatchQuerySecurity preserves *LengthNeeded only when the
  // callback returns STATUS_SUCCESS or STATUS_BUFFER_OVERFLOW.
  if (status == STATUS_BUFFER_TOO_SMALL) {
    MirrorDbgPrint(
        L"  NtQuerySecurityObject: STATUS_BUFFER_TOO_SMALL (needed=%lu)\n",
        *LengthNeeded);
    return STATUS_BUFFER_OVERFLOW;
  }
  return status;
}

static void MirrorLogSecurityFlags(_In_ SECURITY_INFORMATION SecInfo) {
  MirrorCheckFlag(SecInfo, OWNER_SECURITY_INFORMATION);
  MirrorCheckFlag(SecInfo, GROUP_SECURITY_INFORMATION);
  MirrorCheckFlag(SecInfo, DACL_SECURITY_INFORMATION);
  MirrorCheckFlag(SecInfo, SACL_SECURITY_INFORMATION);
  MirrorCheckFlag(SecInfo, LABEL_SECURITY_INFORMATION);
  MirrorCheckFlag(SecInfo, ATTRIBUTE_SECURITY_INFORMATION);
  MirrorCheckFlag(SecInfo, SCOPE_SECURITY_INFORMATION);
  MirrorCheckFlag(SecInfo, PROCESS_TRUST_LABEL_SECURITY_INFORMATION);
  MirrorCheckFlag(SecInfo, BACKUP_SECURITY_INFORMATION);
  MirrorCheckFlag(SecInfo, PROTECTED_DACL_SECURITY_INFORMATION);
  MirrorCheckFlag(SecInfo, PROTECTED_SACL_SECURITY_INFORMATION);
  MirrorCheckFlag(SecInfo, UNPROTECTED_DACL_SECURITY_INFORMATION);
  MirrorCheckFlag(SecInfo, UNPROTECTED_SACL_SECURITY_INFORMATION);
}

// Dokan contract (GetFileSecurity):
// - Return STATUS_BUFFER_OVERFLOW (with *LengthNeeded populated) when
//   BufferLength is too small so Dokan relays the required size to the caller.
// - Query ctx->Handle first under shared HandleLock; fall back to a transient
//   READ_CONTROL handle on post-cleanup handles or kernel-initiated security
//   queries (such as DuplicateHandle / ObGetObjectSecurity) on handles opened
//   without READ_CONTROL.
static NTSTATUS DOKAN_CALLBACK MirrorGetFileSecurity(
    LPCWSTR FileName, SECURITY_INFORMATION SecurityInformation,
    PSECURITY_DESCRIPTOR SecurityDescriptor, ULONG BufferLength,
    PULONG LengthNeeded, const DOKAN_FILE_INFO *DokanFileInfo) {
  *LengthNeeded = 0;
  PMIRROR_HANDLE_CONTEXT ctx = MirrorGetContext(DokanFileInfo);
  SECURITY_INFORMATION secInfo = SecurityInformation;

  MirrorDbgPrint(L"GetFileSecurity %ls\n", FileName);
  MirrorLogSecurityFlags(secInfo);

  BOOL requestingSacl =
      (secInfo & (SACL_SECURITY_INFORMATION | BACKUP_SECURITY_INFORMATION)) !=
      0;
  if (!g_ImpersonateCallerUser && !g_HasSeSecurityPrivilege && requestingSacl) {
    secInfo &= ~(SECURITY_INFORMATION)(SACL_SECURITY_INFORMATION |
                                       BACKUP_SECURITY_INFORMATION);
    requestingSacl = FALSE;
  }

  NTSTATUS status = STATUS_INVALID_HANDLE;
  BOOL triedLive = FALSE;

  if (ctx != NULL) {
    AcquireSRWLockShared(&ctx->HandleLock);
    if (MirrorIsValidHandle(ctx->Handle)) {
      status = MirrorQuerySecurityOnHandle(
          ctx->Handle, secInfo, SecurityDescriptor, BufferLength, LengthNeeded);
      triedLive = TRUE;
    }
    ReleaseSRWLockShared(&ctx->HandleLock);

    if (triedLive && status != STATUS_ACCESS_DENIED) {
      if (!NT_SUCCESS(status) && status != STATUS_BUFFER_OVERFLOW) {
        MirrorDbgPrint(L"  NtQuerySecurityObject error: 0x%08lx\n",
                       (unsigned long)status);
      }
      return status;
    }
  }

  ACCESS_MASK access = 0;
  if ((secInfo & ~(SECURITY_INFORMATION)SACL_SECURITY_INFORMATION) != 0) {
    access |= READ_CONTROL;
  }
  if (requestingSacl) {
    access |= ACCESS_SYSTEM_SECURITY;
  }
  if (access == 0) {
    access = READ_CONTROL;
  }
  HANDLE transient = INVALID_HANDLE_VALUE;
  NTSTATUS openStatus = MirrorOpenTransientNtHandle(
      FileName, MirrorGetOpenerToken(ctx), access,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      FILE_OPEN_FOR_BACKUP_INTENT | FILE_OPEN_REPARSE_POINT |
          FILE_SYNCHRONOUS_IO_NONALERT,
      &transient);
  if (!NT_SUCCESS(openStatus)) {
    MirrorDbgPrint(L"\ttransient GetFileSecurity open error = 0x%08lx\n\n",
                   (unsigned long)openStatus);
    return triedLive ? STATUS_ACCESS_DENIED : openStatus;
  }

  status = MirrorQuerySecurityOnHandle(transient, secInfo, SecurityDescriptor,
                                       BufferLength, LengthNeeded);
  NtClose(transient);
  if (!NT_SUCCESS(status) && status != STATUS_BUFFER_OVERFLOW) {
    MirrorDbgPrint(L"  NtQuerySecurityObject fallback error: 0x%08lx\n",
                   (unsigned long)status);
  }
  return status;
}

// Dokan contract (SetFileSecurity):
// Apply security descriptor updates directly on ctx->Handle without a
// transient fallback so handle WRITE_DAC / WRITE_OWNER / ACCESS_SYSTEM_SECURITY
// access rights are strictly enforced.
static NTSTATUS DOKAN_CALLBACK MirrorSetFileSecurity(
    LPCWSTR FileName, SECURITY_INFORMATION SecurityInformation,
    const VOID *SecurityDescriptor, ULONG SecurityDescriptorLength,
    const DOKAN_FILE_INFO *DokanFileInfo) {
  UNREFERENCED_PARAMETER(SecurityDescriptorLength);

  PMIRROR_HANDLE_CONTEXT ctx = MirrorGetContext(DokanFileInfo);
  MirrorDbgPrint(L"SetFileSecurity %ls\n", FileName);

  if (ctx == NULL) {
    MirrorDbgPrint(L"\tinvalid handle\n\n");
    return STATUS_INVALID_HANDLE;
  }

  // Impersonate the caller around NtSetSecurityObject (outside HandleLock) so
  // NTFS validates OWNER_SECURITY_INFORMATION, mandatory labels, and caller
  // privileges against the caller's token under /p.
  MIRROR_IMPERSONATION imp;
  NTSTATUS status = MirrorBeginImpersonation(ctx->OpenerToken, &imp);
  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"  MirrorBeginImpersonation error: 0x%08lx\n",
                   (unsigned long)status);
    return status;
  }

  status = STATUS_INVALID_HANDLE;
  AcquireSRWLockShared(&ctx->HandleLock);
  if (MirrorIsValidHandle(ctx->Handle)) {
    status = NtSetSecurityObject(ctx->Handle, SecurityInformation,
                                 MirrorAsReadOnlySd(SecurityDescriptor));
  }
  ReleaseSRWLockShared(&ctx->HandleLock);
  MirrorEndImpersonation(&imp);

  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(L"  NtSetSecurityObject error: 0x%08lx\n",
                   (unsigned long)status);
  }
  return status;
}

// Cached backing volume root for MirrorGetVolumeInformation, resolved once in
// MirrorInitBackend() (immutable while DokanMain runs, so callbacks read it
// without locking) and released in MirrorShutdownBackend(). Like the /p root
// handle, adding or removing a volume mount point at the backing root while
// mounted is not observed until remount. Remains NULL if startup probing fails
// so callbacks fall back to uncached resolution.
static PWCHAR gVolumeInfoRoot = NULL;

static BOOL MirrorQueryVolumeInfoAtRoot(
    _In_ LPCWSTR RootPath, _Out_ LPDWORD MaxComponentLength,
    _Out_ LPDWORD FsFlags, _Out_writes_opt_z_(FsNameSize) LPWSTR FsNameBuffer,
    _In_ DWORD FsNameSize, _Out_ LPDWORD LastError) {
  *MaxComponentLength = 0;
  *FsFlags = 0;
  *LastError = ERROR_SUCCESS;
  if (FsNameBuffer != NULL && FsNameSize > 0) {
    FsNameBuffer[0] = L'\0';
  }
  BOOL ok = GetVolumeInformationW(RootPath, NULL, 0, NULL, MaxComponentLength,
                                  FsFlags, FsNameBuffer, FsNameSize);
  if (ok) {
    if (FsNameBuffer != NULL && FsNameSize > 0) {
      FsNameBuffer[FsNameSize - 1] = L'\0';
    }
  } else {
    *LastError = GetLastError();
  }
  return ok;
}

static BOOL MirrorQueryVolumeInfoUncached(_Out_ LPDWORD MaxComponentLength,
                                          _Out_ LPDWORD FsFlags,
                                          _Out_writes_opt_z_(FsNameSize)
                                              LPWSTR FsNameBuffer,
                                          _In_ DWORD FsNameSize,
                                          _Out_ LPDWORD LastError) {
  *MaxComponentLength = 0;
  *FsFlags = 0;
  *LastError = ERROR_SUCCESS;
  if (FsNameBuffer != NULL && FsNameSize > 0) {
    FsNameBuffer[0] = L'\0';
  }

  // Query the verbatim root directly first so >MAX_PATH volume mount points
  // resolve to the mounted volume rather than falling back to the host drive.
  MIRROR_NT_PATH win32Root;
  if (NT_SUCCESS(MirrorBuildRootWin32VerbatimPath(&win32Root))) {
    BOOL ok = MirrorQueryVolumeInfoAtRoot(win32Root.Buffer, MaxComponentLength,
                                          FsFlags, FsNameBuffer, FsNameSize,
                                          LastError);
    MirrorFreeNtPath(&win32Root);
    if (ok) {
      return TRUE;
    }
  }

  WCHAR volumeRoot[MAX_PATH + 1];
  if (MirrorGetVolumeRoot(volumeRoot, ARRAYSIZE(volumeRoot))) {
    return MirrorQueryVolumeInfoAtRoot(volumeRoot, MaxComponentLength, FsFlags,
                                       FsNameBuffer, FsNameSize, LastError);
  }
  if (*LastError == ERROR_SUCCESS) {
    *LastError = GetLastError();
  }
  return FALSE;
}

static PWCHAR MirrorProbeVolumeInfoRoot(void) {
  // Issue the same FileFsAttributeInformation query as runtime so a root is
  // cached only when attribute retrieval succeeds. Match
  // MirrorQueryVolumeInfoUncached order so >MAX_PATH volume mount points
  // resolve to the mounted volume.
  DWORD maxComponentLength = 0;
  DWORD fsFlags = 0;
  DWORD lastError = ERROR_SUCCESS;
  WCHAR fsName[MAX_PATH + 1];

  MIRROR_NT_PATH win32Root;
  if (NT_SUCCESS(MirrorBuildRootWin32VerbatimPath(&win32Root))) {
    BOOL ok = MirrorQueryVolumeInfoAtRoot(win32Root.Buffer, &maxComponentLength,
                                          &fsFlags, fsName, ARRAYSIZE(fsName),
                                          &lastError);
    PWCHAR cached = ok ? _wcsdup(win32Root.Buffer) : NULL;
    MirrorFreeNtPath(&win32Root);
    if (ok) {
      return cached;
    }
  }

  WCHAR volumeRoot[MAX_PATH + 1];
  if (MirrorGetVolumeRoot(volumeRoot, ARRAYSIZE(volumeRoot)) &&
      MirrorQueryVolumeInfoAtRoot(volumeRoot, &maxComponentLength, &fsFlags,
                                  fsName, ARRAYSIZE(fsName), &lastError)) {
    return _wcsdup(volumeRoot);
  }
  return NULL;
}

static void MirrorCacheVolumeInfoRoot(void) {
  gVolumeInfoRoot = MirrorProbeVolumeInfoRoot();
  if (gVolumeInfoRoot != NULL) {
    MirrorDbgPrint(L"GetVolumeInformation: cached backing volume root %ls\n",
                   gVolumeInfoRoot);
  } else {
    MirrorDbgPrint(
        L"GetVolumeInformation: backing volume root not cached;"
        L" resolving per query\n");
  }
}

static BOOL MirrorQueryVolumeInfo(_Out_ LPDWORD MaxComponentLength,
                                  _Out_ LPDWORD FsFlags,
                                  _Out_writes_opt_z_(FsNameSize)
                                      LPWSTR FsNameBuffer,
                                  _In_ DWORD FsNameSize,
                                  _Out_ LPDWORD LastError) {
  if (gVolumeInfoRoot == NULL) {
    return MirrorQueryVolumeInfoUncached(MaxComponentLength, FsFlags,
                                         FsNameBuffer, FsNameSize, LastError);
  }
  return MirrorQueryVolumeInfoAtRoot(gVolumeInfoRoot, MaxComponentLength,
                                     FsFlags, FsNameBuffer, FsNameSize,
                                     LastError);
}

// Dokan contract (GetVolumeInformation):
// Advertise volume label, serial number, maximum component length, and the
// intersection of capabilities supported by the mirror sample and backing FS.
// Volume root resolution is cached at mount startup to avoid repeating a
// failing subdirectory GetVolumeInformationW lookup and GetVolumePathNameW walk
// on every query, while keeping the GetVolumeInformationW call itself live.
static NTSTATUS DOKAN_CALLBACK
MirrorGetVolumeInformation(DOKAN_VOLUME_INFORMATION *VolumeInfo,
                           const DOKAN_FILE_INFO *DokanFileInfo) {
  UNREFERENCED_PARAMETER(DokanFileInfo);
  if (VolumeInfo == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  if (VolumeInfo->VolumeNameBuffer != NULL && VolumeInfo->VolumeNameSize > 0u) {
    (void)MirrorCopyString(VolumeInfo->VolumeNameBuffer,
                           VolumeInfo->VolumeNameSize, g_VolumeName);
  }
  VolumeInfo->VolumeSerialNumber = 0x19831116ULL;
  VolumeInfo->MaximumComponentLength = 255u;
  VolumeInfo->FileSystemFlags =
      FILE_CASE_PRESERVED_NAMES | FILE_SUPPORTS_REMOTE_STORAGE |
      FILE_UNICODE_ON_DISK | FILE_PERSISTENT_ACLS | FILE_NAMED_STREAMS;
  if (g_CaseSensitive) {
    VolumeInfo->FileSystemFlags |= FILE_CASE_SENSITIVE_SEARCH;
  }
  // Leave DOKAN_VOLUME_INFO_HAS_CREATION_TIME clear (VolumeCreationTime = 0)
  // and SupportsObjects = FALSE (Dokan does not support Object ID FSCTLs).

  DWORD fsFlags = 0;
  DWORD lastError = ERROR_SUCCESS;
  DWORD maxComponentLength = 0;
  if (!MirrorQueryVolumeInfo(&maxComponentLength, &fsFlags,
                             VolumeInfo->FileSystemNameBuffer,
                             VolumeInfo->FileSystemNameSize, &lastError)) {
    MirrorDbgPrint(
        L"GetVolumeInformation: unable to query underlying fs,"
        L" using defaults. Last error = %lu\n",
        lastError);

    // Any NUL-terminated name fitting in FileSystemNameSize WCHARs is allowed,
    // though Windows checks feature availability based on NTFS/FAT names.
    if (VolumeInfo->FileSystemNameBuffer != NULL &&
        VolumeInfo->FileSystemNameSize > 0u) {
      (void)MirrorCopyString(VolumeInfo->FileSystemNameBuffer,
                             VolumeInfo->FileSystemNameSize, L"NTFS");
    }
    return STATUS_SUCCESS;
  }

  VolumeInfo->MaximumComponentLength = maxComponentLength;
  MirrorDbgPrint(L"GetVolumeInformation: max component length %lu\n",
                 VolumeInfo->MaximumComponentLength);
  if (VolumeInfo->FileSystemNameBuffer != NULL) {
    MirrorDbgPrint(L"GetVolumeInformation: file system name %ls\n",
                   VolumeInfo->FileSystemNameBuffer);
  }
  VolumeInfo->FileSystemFlags &= fsFlags;
  MirrorDbgPrint(
      L"GetVolumeInformation: got file system flags 0x%08lx,"
      L" returning 0x%08lx\n",
      fsFlags, VolumeInfo->FileSystemFlags);

  return STATUS_SUCCESS;
}

static NTSTATUS DOKAN_CALLBACK MirrorDokanGetDiskFreeSpace(
    PULONGLONG FreeBytesAvailable, PULONGLONG TotalNumberOfBytes,
    PULONGLONG TotalNumberOfFreeBytes, const DOKAN_FILE_INFO *DokanFileInfo) {
  UNREFERENCED_PARAMETER(DokanFileInfo);

  LPCWSTR rootDisplay = MirrorGetRootDisplay();
  if (GetDiskFreeSpaceExW(rootDisplay, (PULARGE_INTEGER)FreeBytesAvailable,
                          (PULARGE_INTEGER)TotalNumberOfBytes,
                          (PULARGE_INTEGER)TotalNumberOfFreeBytes)) {
    return STATUS_SUCCESS;
  }
  DWORD error = GetLastError();

  MIRROR_NT_PATH win32Root;
  if (NT_SUCCESS(MirrorBuildRootWin32VerbatimPath(&win32Root))) {
    BOOL ok = GetDiskFreeSpaceExW(win32Root.Buffer,
                                  (PULARGE_INTEGER)FreeBytesAvailable,
                                  (PULARGE_INTEGER)TotalNumberOfBytes,
                                  (PULARGE_INTEGER)TotalNumberOfFreeBytes);
    if (!ok) {
      error = GetLastError();
    }
    MirrorFreeNtPath(&win32Root);
    if (ok) {
      return STATUS_SUCCESS;
    }
  }

  WCHAR volumeRoot[MAX_PATH + 1];
  if (MirrorGetVolumeRoot(volumeRoot, ARRAYSIZE(volumeRoot))) {
    if (GetDiskFreeSpaceExW(volumeRoot, (PULARGE_INTEGER)FreeBytesAvailable,
                            (PULARGE_INTEGER)TotalNumberOfBytes,
                            (PULARGE_INTEGER)TotalNumberOfFreeBytes)) {
      return STATUS_SUCCESS;
    }
    error = GetLastError();
  }

  MirrorDbgPrint(L"GetDiskFreeSpaceExW failed for path %ls (error=%lu)\n",
                 rootDisplay, error);
  return DokanNtStatusFromWin32(error);
}

static NTSTATUS MirrorQueryStreamsOnHandle(_In_ HANDLE Handle,
                                           _Inout_ PUCHAR *Buf,
                                           _Inout_ PULONG BufSize,
                                           _Out_ size_t *OutTotalBytes) {
  *OutTotalBytes = 0;
  IO_STATUS_BLOCK iosb;
  NTSTATUS status = STATUS_SUCCESS;

  for (;;) {
    status = MirrorNtQueryInformationFile(Handle, &iosb, *Buf, *BufSize,
                                          MIRROR_FILE_STREAM_INFORMATION);
    if (status == STATUS_BUFFER_OVERFLOW || status == STATUS_BUFFER_TOO_SMALL) {
      if (*BufSize >= MIRROR_STREAM_MAX_BUFFER_SIZE) {
        return status;
      }
      ULONG nextSize = MIRROR_STREAM_MAX_BUFFER_SIZE;
      if (*BufSize <= MIRROR_STREAM_MAX_BUFFER_SIZE / 2) {
        nextSize = *BufSize * 2;
      }
      PUCHAR newBuf = (PUCHAR)realloc(*Buf, nextSize);
      if (newBuf == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
      }
      *Buf = newBuf;
      *BufSize = nextSize;
      continue;
    }
    break;
  }

  if (!NT_SUCCESS(status)) {
    return status;
  }
  if (iosb.Information > *BufSize) {
    return STATUS_INTERNAL_ERROR;
  }
  *OutTotalBytes = (size_t)iosb.Information;
  return STATUS_SUCCESS;
}

// Dokan contract (FindStreams):
// Enumerate alternate data streams for FileStreamInformation. Directories
// without named streams return STATUS_SUCCESS with zero entries (never
// STATUS_END_OF_FILE). Stop immediately and return FillFindStreamData's status
// when it is not STATUS_SUCCESS (such as STATUS_BUFFER_OVERFLOW or an NT_ERROR
// status).
static NTSTATUS DOKAN_CALLBACK
MirrorFindStreams(LPCWSTR FileName, PFillFindStreamData FillFindStreamData,
                  const DOKAN_FILE_INFO *DokanFileInfo) {
  PMIRROR_HANDLE_CONTEXT ctx = MirrorGetContext(DokanFileInfo);
  ULONG bufSize = MIRROR_STREAM_INITIAL_BUFFER_SIZE;
  PUCHAR streamBuf = (PUCHAR)malloc(bufSize);
  if (streamBuf == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  MIRROR_NAME_BUFFER nameBuf;
  MirrorInitNameBuffer(&nameBuf);
  NTSTATUS status = STATUS_INVALID_HANDLE;
  size_t totalBytes = 0;
  BOOL triedLive = FALSE;
  int count = 0;

  MirrorDbgPrint(L"FindStreams : %ls\n", FileName);

  if (ctx != NULL) {
    AcquireSRWLockShared(&ctx->HandleLock);
    if (MirrorIsValidHandle(ctx->Handle)) {
      status = MirrorQueryStreamsOnHandle(ctx->Handle, &streamBuf, &bufSize,
                                          &totalBytes);
      triedLive = TRUE;
    }
    ReleaseSRWLockShared(&ctx->HandleLock);
  }

  if (!triedLive || status == STATUS_ACCESS_DENIED) {
    HANDLE transient = INVALID_HANDLE_VALUE;
    NTSTATUS openStatus = MirrorOpenTransientAttrHandle(
        FileName, MirrorGetOpenerToken(ctx), &transient);
    if (!NT_SUCCESS(openStatus)) {
      MirrorDbgPrint(L"\ttransient FindStreams open error = 0x%08lx\n\n",
                     (unsigned long)openStatus);
      status = openStatus;
      goto cleanup;
    }
    status = MirrorQueryStreamsOnHandle(transient, &streamBuf, &bufSize,
                                        &totalBytes);
    NtClose(transient);
  }

  if (!NT_SUCCESS(status)) {
    MirrorDbgPrint(
        L"\tNtQueryInformationFile(FileStreamInformation) error = "
        L"0x%08lx\n\n",
        (unsigned long)status);
    goto cleanup;
  }

  if (totalBytes == 0) {
    MirrorDbgPrint(L"\tFindStreams returned 0 entries for %ls\n\n", FileName);
    status = STATUS_SUCCESS;
    goto cleanup;
  }

  size_t offset = 0;
  const size_t headerSize =
      offsetof(MIRROR_NT_FILE_STREAM_INFORMATION, StreamName);

  for (;;) {
    if (offset > totalBytes || headerSize > totalBytes - offset) {
      status = STATUS_INTERNAL_ERROR;
      goto cleanup;
    }

    const MIRROR_NT_FILE_STREAM_INFORMATION *entry =
        (const MIRROR_NT_FILE_STREAM_INFORMATION *)(streamBuf + offset);
    if ((size_t)entry->StreamNameLength > totalBytes - offset - headerSize) {
      status = STATUS_INTERNAL_ERROR;
      goto cleanup;
    }

    LPCWSTR streamName = NULL;
    status = MirrorCopyCountedName(entry->StreamName, entry->StreamNameLength,
                                   &nameBuf, &streamName);
    if (!NT_SUCCESS(status)) {
      goto cleanup;
    }

    DOKAN_STREAM_DATA streamData;
    ZeroMemory(&streamData, sizeof(streamData));
    streamData.StructSize = (ULONG)sizeof(streamData);
    streamData.StreamSize = entry->StreamSize;
    streamData.StreamAllocationSize = MirrorEncodeAllocationSize(
        entry->StreamAllocationSize, entry->StreamSize);
    streamData.StreamName = streamName;

    NTSTATUS fillStatus = FillFindStreamData(&streamData, DokanFileInfo);
    if (fillStatus != STATUS_SUCCESS) {
      MirrorDbgPrint(
          L"\tFindStreams stopped after %d entries in %ls with 0x%08lx\n\n",
          count, FileName, (unsigned long)fillStatus);
      status = fillStatus;
      goto cleanup;
    }
    count++;

    if (entry->NextEntryOffset == 0) {
      break;
    }
    if ((size_t)entry->NextEntryOffset > totalBytes - offset) {
      status = STATUS_INTERNAL_ERROR;
      goto cleanup;
    }
    offset += entry->NextEntryOffset;
  }

  MirrorDbgPrint(L"\tFindStreams returned %d entries in %ls\n\n", count,
                 FileName);
  status = STATUS_SUCCESS;

cleanup:
  MirrorFreeNameBuffer(&nameBuf);
  free(streamBuf);
  return status;
}

static NTSTATUS DOKAN_CALLBACK
MirrorMounted(LPCWSTR MountPoint, const DOKAN_FILE_INFO *DokanFileInfo) {
  UNREFERENCED_PARAMETER(DokanFileInfo);

  MirrorDbgPrint(L"Mounted as %ls\n", MountPoint);
  return STATUS_SUCCESS;
}

static NTSTATUS DOKAN_CALLBACK
MirrorUnmounted(const DOKAN_FILE_INFO *DokanFileInfo) {
  UNREFERENCED_PARAMETER(DokanFileInfo);

  MirrorDbgPrint(L"Unmounted\n");
  return STATUS_SUCCESS;
}

void MirrorInitOperations(_Out_ PDOKAN_OPERATIONS Operations) {
  ZeroMemory(Operations, sizeof(*Operations));
  Operations->StructSize = sizeof(*Operations);
  Operations->ZwCreateFile = MirrorCreateFile;
  Operations->Cleanup = MirrorCleanup;
  Operations->CloseFile = MirrorCloseFile;
  Operations->ReadFile = MirrorReadFile;
  Operations->WriteFile = MirrorWriteFile;
  Operations->FlushFileBuffers = MirrorFlushFileBuffers;
  Operations->GetFileInformation = MirrorGetFileInformation;
  Operations->FindFiles = MirrorFindFiles;
  Operations->FindFilesWithPattern = NULL;
  Operations->SetFileBasicInformation = MirrorSetFileBasicInformation;
  Operations->SetFileDisposition = MirrorSetFileDisposition;
  Operations->MoveFile = MirrorMoveFile;
  Operations->SetEndOfFile = MirrorSetEndOfFile;
  Operations->SetAllocationSize = MirrorSetAllocationSize;
  Operations->SetValidDataLength = MirrorSetValidDataLength;
  Operations->LockFile = MirrorLockFile;
  Operations->UnlockFile = MirrorUnlockFile;
  Operations->GetFileSecurity = MirrorGetFileSecurity;
  Operations->SetFileSecurity = MirrorSetFileSecurity;
  Operations->GetDiskFreeSpace = MirrorDokanGetDiskFreeSpace;
  Operations->GetVolumeInformation = MirrorGetVolumeInformation;
  Operations->Unmounted = MirrorUnmounted;
  Operations->FindStreams = MirrorFindStreams;
  Operations->Mounted = MirrorMounted;
}

NTSTATUS MirrorInitBackend(void) {
  NTSTATUS status = MirrorInitIo();
  if (!NT_SUCCESS(status)) {
    return status;
  }
  MirrorCacheVolumeInfoRoot();
  return STATUS_SUCCESS;
}

void MirrorShutdownBackend(void) {
  free(gVolumeInfoRoot);
  gVolumeInfoRoot = NULL;
  MirrorShutdownIo();
}
