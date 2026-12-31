/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2025 Google, Inc.
  Copyright (C) 2015 - 2019 Adrien J. <liryna.stark@gmail.com> and Maxime C. <maxime@islog.com>
  Copyright (C) 2007 - 2011 Hiroki Asakawa <info@dokan-dev.net>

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

#include "dokani.h"
#include "dokan_pool.h"

#include <assert.h>

C_ASSERT(sizeof(DOKAN_FILE_INFO) == (sizeof(void *) == 8 ? 64 : 56));
C_ASSERT(FIELD_OFFSET(DOKAN_FILE_INFO, CaseSensitive) == 46);

BOOL CreateSuccesStatusCheck(NTSTATUS status, ULONG disposition) {
  if (NT_SUCCESS(status))
    return TRUE;

  // In case OPEN_ALWAYS & CREATE_ALWAYS are successfully opening an
  // existing file, STATUS_OBJECT_NAME_COLLISION is returned instead of STATUS_SUCCESS.
  if (status == STATUS_OBJECT_NAME_COLLISION &&
    (disposition == FILE_OPEN_IF || disposition == FILE_SUPERSEDE ||
      disposition == FILE_OVERWRITE_IF))
    return TRUE;

  return FALSE;
}

// Reject literal "." and ".." path components per [MS-FSA 2.1.5.1]. Win32
// canonicalizes "." and ".." before calling the kernel, so literal segments
// only reach the filesystem via verbatim "\\?\" or native NtCreateFile paths.
// Scanning handles both '\' and '/' separators and stops at the first ':'
// because anything after ':' is an alternate data stream suffix (where "."
// and ".." are valid stream names rather than directory traversal components).
static BOOL HasLiteralDotOrDotDotSegment(LPCWSTR FileName) {
  LPCWSTR p = FileName;
  while (*p != L'\0' && *p != L':') {
    while (*p == L'\\' || *p == L'/') {
      ++p;
    }
    if (*p == L'\0' || *p == L':') {
      break;
    }
    LPCWSTR segStart = p;
    while (*p != L'\0' && *p != L'\\' && *p != L'/' && *p != L':') {
      ++p;
    }
    size_t segLen = (size_t)(p - segStart);
    if ((segLen == 1 && segStart[0] == L'.') ||
        (segLen == 2 && segStart[0] == L'.' && segStart[1] == L'.')) {
      return TRUE;
    }
  }
  return FALSE;
}

static BOOL CALLBACK DokanInitManageVolumePrivilegeLuid(PINIT_ONCE InitOnce,
                                                        PVOID Parameter,
                                                        PVOID *Context) {
  UNREFERENCED_PARAMETER(InitOnce);
  UNREFERENCED_PARAMETER(Context);
  PLUID luid = (PLUID)Parameter;
  return LookupPrivilegeValueW(NULL, SE_MANAGE_VOLUME_NAME, luid);
}

static BOOL DokanGetManageVolumePrivilegeLuid(PLUID Luid) {
  static INIT_ONCE initOnce = INIT_ONCE_STATIC_INIT;
  static LUID cachedLuid = {0, 0};

  if (!InitOnceExecuteOnce(&initOnce, DokanInitManageVolumePrivilegeLuid,
                           &cachedLuid, NULL)) {
    return FALSE;
  }
  *Luid = cachedLuid;
  return TRUE;
}

// Capture whether the caller's token holds enabled SeManageVolumePrivilege at
// create time (required by FileValidDataLengthInformation per [MS-FSA]).
// FSCTL_GET_ACCESS_TOKEN rejects requestors whose own thread token is below
// SecurityImpersonation and returns an effective-only TokenImpersonation
// duplicate. The identification tier still supports querying TokenPrivileges,
// so accept SecurityIdentification and above.
static BOOLEAN DokanCaptureManageVolumePrivilege(PDOKAN_IO_EVENT IoEvent) {
  LUID manageVolLuid;
  if (!DokanGetManageVolumePrivilegeLuid(&manageVolLuid)) {
    return FALSE;
  }

  HANDLE token = DokanOpenRequestorTokenForEvent(IoEvent);
  if (token == INVALID_HANDLE_VALUE) {
    return FALSE;
  }

  BOOLEAN hasPrivilege = FALSE;
  ULONG64 stackBuf[128];
  PTOKEN_PRIVILEGES privs = (PTOKEN_PRIVILEGES)stackBuf;
  PTOKEN_PRIVILEGES heapPrivs = NULL;

  TOKEN_TYPE tokenType = TokenPrimary;
  DWORD typeLen = 0;
  if (!GetTokenInformation(token, TokenType, &tokenType, sizeof(tokenType),
                           &typeLen)) {
    goto cleanup;
  }
  if (tokenType == TokenImpersonation) {
    SECURITY_IMPERSONATION_LEVEL impLevel = SecurityAnonymous;
    DWORD impLen = 0;
    if (!GetTokenInformation(token, TokenImpersonationLevel, &impLevel,
                             sizeof(impLevel), &impLen) ||
        impLevel < SecurityIdentification) {
      goto cleanup;
    }
  }

  DWORD bufSize = sizeof(stackBuf);
  DWORD needed = 0;
  if (!GetTokenInformation(token, TokenPrivileges, privs, bufSize, &needed)) {
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || needed == 0) {
      goto cleanup;
    }
    heapPrivs = (PTOKEN_PRIVILEGES)malloc(needed);
    if (heapPrivs == NULL) {
      goto cleanup;
    }
    privs = heapPrivs;
    bufSize = needed;
    if (!GetTokenInformation(token, TokenPrivileges, privs, bufSize, &needed)) {
      goto cleanup;
    }
  }

  for (DWORD i = 0; i < privs->PrivilegeCount; ++i) {
    const LUID_AND_ATTRIBUTES *entry = &privs->Privileges[i];
    if (entry->Luid.LowPart == manageVolLuid.LowPart &&
        entry->Luid.HighPart == manageVolLuid.HighPart) {
      hasPrivilege =
          (entry->Attributes & SE_PRIVILEGE_ENABLED) != 0 ? TRUE : FALSE;
      break;
    }
  }

cleanup:
  if (heapPrivs != NULL) {
    free(heapPrivs);
  }
  CloseHandle(token);
  return hasPrivilege;
}

static VOID DokanInitProbeFileInfo(_Out_ PDOKAN_FILE_INFO FileInfo,
                                   _In_ PDOKAN_IO_EVENT IoEvent,
                                   _In_ ULONG64 FcbId, _In_ ULONG Flags) {
  RtlZeroMemory(FileInfo, sizeof(*FileInfo));
  FileInfo->StructSize = sizeof(*FileInfo);
  FileInfo->Flags = Flags;
  FileInfo->DokanContext = (ULONG64)(UINT_PTR)IoEvent;
  FileInfo->FcbId = FcbId;
  FileInfo->ProcessId = IoEvent->EventContext->ProcessId;
  FileInfo->CaseSensitive =
      (UCHAR)((IoEvent->EventContext->Flags & SL_CASE_SENSITIVE) != 0);
  FileInfo->DokanOptions = IoEvent->DokanInstance->DokanOptions;
}

static VOID DokanRetireUnpublishedOpen(_In_ const DOKAN_INSTANCE *Instance,
                                       _In_ LPCWSTR FileName,
                                       _In_ const DOKAN_FILE_INFO *OpenedInfo,
                                       _In_ ULONG64 FcbId, _In_ ULONG ProcessId,
                                       _In_ ULONG Flags) {
  const DOKAN_OPERATIONS *ops = Instance->DokanOperations;
  DOKAN_FILE_INFO baseInfo;
  // Keep DeletePending FALSE so retiring an unpublished open or probe never
  // triggers deletion of an existing object, and clear DokanContext and
  // CaseSensitive so Cleanup and CloseFile always receive fresh descriptors.
  RtlZeroMemory(&baseInfo, sizeof(baseInfo));
  baseInfo.StructSize = sizeof(baseInfo);
  baseInfo.Flags = Flags;
  baseInfo.Context = OpenedInfo->Context;
  baseInfo.FcbId = FcbId;
  baseInfo.ProcessId = ProcessId;
  baseInfo.IsDirectory = (UCHAR)(OpenedInfo->IsDirectory != 0);
  baseInfo.DokanOptions = Instance->DokanOptions;
  if (ops->Cleanup != NULL) {
    DOKAN_FILE_INFO cleanupInfo = baseInfo;
    ops->Cleanup(FileName, &cleanupInfo);
  }
  if (ops->CloseFile != NULL) {
    DOKAN_FILE_INFO closeInfo = baseInfo;
    ops->CloseFile(FileName, &closeInfo);
  }
}

// Non-destructive SL_OPEN_TARGET_DIRECTORY child existence probe per
// [MS-FSA 2.1.5.1.2]. Runs on an isolated scratch DOKAN_FILE_INFO (FcbId = 0,
// CHILD_PROBE) that is never inserted into OpenTable and never touches the
// parent directory open's descriptor. DokanContext stays valid only during the
// probe ZwCreateFile call (for DokanOpenRequestorToken / DokanResetTimeout).
static NTSTATUS DokanProbeTargetDirectoryChild(
    _In_ PDOKAN_IO_EVENT IoEvent, _In_ LPCWSTR ChildFileName,
    _In_ const DOKAN_IO_SECURITY_CONTEXT *SecurityContext,
    _In_ DWORD OrigOptions, _Out_ BOOL *ChildExisted) {
  *ChildExisted = TRUE;
  const DOKAN_INSTANCE *instance = IoEvent->DokanInstance;
  const DOKAN_OPERATIONS *ops = instance->DokanOperations;
  if (ops->Cleanup == NULL || ops->CloseFile == NULL) {
    return STATUS_SUCCESS;
  }

  // Copy the security context and override only DesiredAccess so callers
  // inspecting AccessState.OriginalDesiredAccess still observe the original
  // request's access mask.
  DOKAN_IO_SECURITY_CONTEXT probeSecurity = *SecurityContext;
  probeSecurity.DesiredAccess = FILE_READ_ATTRIBUTES;
  const DWORD probeOptions = OrigOptions & FILE_OPEN_REPARSE_POINT;
  DOKAN_FILE_INFO probeInfo;
  DokanInitProbeFileInfo(&probeInfo, IoEvent, /*FcbId=*/0,
                         DOKAN_FILE_INFO_FLAG_CHILD_PROBE);

  NTSTATUS probeStatus =
      ops->ZwCreateFile(ChildFileName, &probeSecurity, FILE_READ_ATTRIBUTES,
                        /*FileAttributes=*/0,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        FILE_OPEN, probeOptions, &probeInfo);

  if (CreateSuccesStatusCheck(probeStatus, FILE_OPEN)) {
    DokanRetireUnpublishedOpen(instance, ChildFileName, &probeInfo,
                               /*FcbId=*/0, IoEvent->EventContext->ProcessId,
                               DOKAN_FILE_INFO_FLAG_CHILD_PROBE);
    return STATUS_SUCCESS;
  }
  if (probeStatus == STATUS_OBJECT_NAME_NOT_FOUND) {
    DbgPrint("SL_OPEN_TARGET_DIRECTORY file not found\n");
    *ChildExisted = FALSE;
    return STATUS_SUCCESS;
  }
  if (probeStatus == STATUS_OBJECT_NAME_INVALID ||
      probeStatus == STATUS_NAME_TOO_LONG ||
      probeStatus == STATUS_OBJECT_PATH_SYNTAX_BAD) {
    return probeStatus;
  }
  return STATUS_SUCCESS;
}

// Interim 3.0 bridge (#316): when kernel SeAssignSecurity failed on a
// conditional create, avoid creating an orphan object (and an unnecessary
// inline 0x21 rollback when DokanCompleteCreate rejects FILE_CREATED) until
// ZwCreateFile exposes DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED directly to
// filesystems.
// Returns STATUS_SUCCESS when dispatch should proceed with *CallDisposition, or
// a failing NTSTATUS to abort before calling ZwCreateFile.
static NTSTATUS DokanPrepareSdAssignFailedCreate(
    PDOKAN_IO_EVENT IoEvent, LPCWSTR FileName,
    const DOKAN_IO_SECURITY_CONTEXT *SecurityContext, DWORD OrigOptions,
    ULONG Disposition, PULONG CallDisposition) {
  if ((IoEvent->EventContext->Flags & SL_OPEN_TARGET_DIRECTORY) != 0) {
    *CallDisposition = FILE_OPEN;
    return STATUS_SUCCESS;
  }
  *CallDisposition = Disposition;
  const CREATE_CONTEXT *createCtx = &IoEvent->EventContext->Operation.Create;
  if ((createCtx->CreateFlags & DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED) == 0u) {
    return STATUS_SUCCESS;
  }
  const NTSTATUS sdAssignStatus = createCtx->SdAssignStatus;
  assert(!NT_SUCCESS(sdAssignStatus));

  if (Disposition == FILE_CREATE) {
    return sdAssignStatus;
  }
  if (Disposition == FILE_OPEN_IF) {
    *CallDisposition = FILE_OPEN;
    return STATUS_SUCCESS;
  }
  if (Disposition == FILE_OVERWRITE_IF) {
    *CallDisposition = FILE_OVERWRITE;
    return STATUS_SUCCESS;
  }
  if (Disposition != FILE_SUPERSEDE) {
    return STATUS_SUCCESS;
  }

  const DOKAN_OPERATIONS *ops = IoEvent->DokanInstance->DokanOperations;
  if (ops->Cleanup == NULL || ops->CloseFile == NULL) {
    return STATUS_SUCCESS;
  }

  // FILE_SUPERSEDE has no non-creating disposition, so probe existence first
  // without mutating the caller's security context or creating the target.
  DOKAN_IO_SECURITY_CONTEXT probeSecurity = *SecurityContext;
  probeSecurity.DesiredAccess = FILE_READ_ATTRIBUTES;
  probeSecurity.AccessState.RemainingDesiredAccess = FILE_READ_ATTRIBUTES;
  probeSecurity.AccessState.PreviouslyGrantedAccess = 0;
  probeSecurity.AccessState.OriginalDesiredAccess = FILE_READ_ATTRIBUTES;
  const DWORD probeOptions = OrigOptions & FILE_OPEN_REPARSE_POINT;
  DOKAN_FILE_INFO probeInfo;
  DokanInitProbeFileInfo(&probeInfo, IoEvent, createCtx->FcbId,
                         DOKAN_FILE_INFO_FLAG_NESTED);
  NTSTATUS probeStatus = ops->ZwCreateFile(
      FileName, &probeSecurity, FILE_READ_ATTRIBUTES, /*FileAttributes=*/0,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_OPEN,
      probeOptions, &probeInfo);

  if (CreateSuccesStatusCheck(probeStatus, FILE_OPEN)) {
    DokanRetireUnpublishedOpen(
        IoEvent->DokanInstance, FileName, &probeInfo, createCtx->FcbId,
        IoEvent->EventContext->ProcessId, DOKAN_FILE_INFO_FLAG_NESTED);
    return STATUS_SUCCESS;
  }
  if (probeStatus == STATUS_OBJECT_NAME_NOT_FOUND) {
    return sdAssignStatus;
  }
  // Only proceed to FILE_SUPERSEDE when the probe status indicates the target
  // may already exist and requires FILE_SUPERSEDE's own access or sharing check
  // (for example, DELETE without FILE_READ_ATTRIBUTES). Propagate all other
  // probe failures (including STATUS_NO_MEMORY, STATUS_INSUFFICIENT_RESOURCES,
  // path/name errors, and STATUS_DELETE_PENDING) so these hard failures never
  // trigger a creating callback.
  if (probeStatus == STATUS_ACCESS_DENIED ||
      probeStatus == STATUS_SHARING_VIOLATION) {
    return STATUS_SUCCESS;
  }
  return probeStatus;
}

static BOOL DokanFinalizeSdAssignFailedCreate(PDOKAN_IO_EVENT IoEvent,
                                              LPCWSTR FileName,
                                              ULONG OrigDisposition,
                                              ULONG CallDisposition,
                                              NTSTATUS *Status) {
  if ((IoEvent->EventContext->Flags & SL_OPEN_TARGET_DIRECTORY) != 0) {
    return TRUE;
  }
  const CREATE_CONTEXT *createCtx = &IoEvent->EventContext->Operation.Create;
  if ((createCtx->CreateFlags & DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED) == 0u) {
    return TRUE;
  }
  const NTSTATUS sdAssignStatus = createCtx->SdAssignStatus;
  assert(!NT_SUCCESS(sdAssignStatus));

  if ((OrigDisposition == FILE_OPEN_IF ||
       OrigDisposition == FILE_OVERWRITE_IF) &&
      *Status == STATUS_OBJECT_NAME_NOT_FOUND) {
    *Status = sdAssignStatus;
    return FALSE;
  }
  // If FILE_SUPERSEDE still created a new object (for example, after a
  // concurrent unlink or when Cleanup/CloseFile are not both supplied), retire
  // the handle locally before OpenTable publication because
  // DokanCompleteCreate rejects FILE_CREATED replies on SD_ASSIGN_FAILED.
  if (CallDisposition == FILE_SUPERSEDE && NT_SUCCESS(*Status)) {
    DokanRetireUnpublishedOpen(IoEvent->DokanInstance, FileName,
                               &IoEvent->DokanFileInfo, createCtx->FcbId,
                               IoEvent->EventContext->ProcessId,
                               DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    IoEvent->DokanFileInfo.Context = 0;
    IoEvent->DokanFileInfo.DeletePending = FALSE;
    *Status = sdAssignStatus;
    return FALSE;
  }
  return TRUE;
}

static ULONG DokanCreateSuccessInformation(ULONG Disposition, NTSTATUS Status) {
  if (Disposition == FILE_OVERWRITE) {
    return FILE_OVERWRITTEN;
  }
  if (Disposition != FILE_CREATE && Disposition != FILE_OPEN_IF &&
      Disposition != FILE_OVERWRITE_IF && Disposition != FILE_SUPERSEDE) {
    return FILE_OPENED;
  }
  if (Status != STATUS_OBJECT_NAME_COLLISION) {
    return FILE_CREATED;
  }
  if (Disposition == FILE_OPEN_IF) {
    return FILE_OPENED;
  }
  if (Disposition == FILE_OVERWRITE_IF) {
    return FILE_OVERWRITTEN;
  }
  if (Disposition == FILE_SUPERSEDE) {
    return FILE_SUPERSEDED;
  }
  return FILE_CREATED;
}

VOID DispatchCreate(PDOKAN_IO_EVENT IoEvent) {
  static volatile LONG globalEventId = 0;
  ULONG currentEventId = InterlockedIncrement(&globalEventId);
  NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;
  ULONG disposition;
  ULONG callDisposition;
  DWORD options;
  DOKAN_IO_SECURITY_CONTEXT ioSecurityContext;
  ZeroMemory(&ioSecurityContext, sizeof(ioSecurityContext));
  WCHAR *fileName = NULL;
  BOOL childExisted = TRUE;
  BOOL openTargetDirectory =
      (IoEvent->EventContext->Flags & SL_OPEN_TARGET_DIRECTORY) != 0;
  WCHAR *origFileName = NULL;
  DWORD origOptions;

  if (!DokanPrepareDispatchResult(IoEvent, 0, /*UseExtraMemoryPool=*/FALSE,
                                  /*ClearNonPoolBuffer=*/TRUE, NULL)) {
    return;
  }

  const ULONG64 fcbId = IoEvent->EventContext->Operation.Create.FcbId;
  IoEvent->DokanFileInfo.FcbId = fcbId;
  IoEvent->DokanFileInfo.CaseSensitive =
      (IoEvent->EventContext->Flags & SL_CASE_SENSITIVE) != 0;

  assert(IoEvent->DokanOpenInfo == NULL);

  if (!DokanDecodeCreateEventPayload(IoEvent->EventContext, &ioSecurityContext,
                                     &fileName) ||
      fileName == NULL) {
    status = STATUS_INVALID_PARAMETER;
    goto fail;
  }

  CheckFileName(fileName);

  if (HasLiteralDotOrDotDotSegment(fileName)) {
    status = STATUS_OBJECT_NAME_INVALID;
    goto fail;
  }

  if (openTargetDirectory && DokanIsVolumeRootPath(fileName)) {
    // Per [MS-FSA 2.1.5.1.2], the volume root has no parent directory.
    // Defense-in-depth: dokan3.sys (sys/create.c) also rejects L"\\" with
    // STATUS_INVALID_PARAMETER before userland dispatch.
    status = STATUS_INVALID_PARAMETER;
    goto fail;
  }

  IoEvent->DokanOpenInfo = PopFileOpenInfo();
  if (!IoEvent->DokanOpenInfo) {
    status = STATUS_INSUFFICIENT_RESOURCES;
    goto fail;
  }
  IoEvent->DokanOpenInfo->EventContext = IoEvent->EventContext;
  IoEvent->DokanOpenInfo->DokanInstance = IoEvent->DokanInstance;
  IoEvent->DokanOpenInfo->EventId = currentEventId;
  IoEvent->DokanOpenInfo->FcbId = fcbId;

  // The high 8 bits of this parameter correspond to the Disposition parameter
  disposition = (IoEvent->EventContext->Operation.Create.CreateOptions >> 24) &
                0x000000ff;
  // The low 24 bits of this member correspond to the CreateOptions parameter
  options = IoEvent->EventContext->Operation.Create.CreateOptions &
            FILE_VALID_OPTION_FLAGS;

  origOptions = options;
  callDisposition = openTargetDirectory ? FILE_OPEN : disposition;

  if (openTargetDirectory) {
    // NOTE: SL_OPEN_TARGET_DIRECTORY means open the parent directory of the
    // specified file without creating, truncating, or deleting the child or
    // parent ([MS-FSA 2.1.5.1.2] / WDK IRP_MJ_CREATE). We pull out the parent
    // directory name and switch the flags to open it as a directory.
    // https://learn.microsoft.com/en-us/windows-hardware/drivers/ifs/irp-mj-create
    origFileName = _wcsdup(fileName);

    options |= FILE_DIRECTORY_FILE;
    options &= ~(DWORD)(FILE_NON_DIRECTORY_FILE | FILE_DELETE_ON_CLOSE);

    DbgPrint("SL_OPEN_TARGET_DIRECTORY specified\n");

    // Strip the last section of the file path.
    WCHAR *lastP = NULL;
    for (WCHAR *p = fileName; *p; p++) {
      if ((*p == L'\\' || *p == L'/') && p[1]) {
        lastP = p;
      }
    }

    if (lastP) {
      *lastP = L'\0';
    }

    if (!fileName[0]) {
      fileName[0] = L'\\';
      fileName[1] = L'\0';
    }
  } else if (options & FILE_DIRECTORY_FILE) {
    // To open directory (even if this flag is not specified, a directory can
    // still be opened).
    IoEvent->DokanFileInfo.IsDirectory = TRUE;
  }

  DbgPrint("###Create file handle = 0x%p, eventID = %04d, event Info = 0x%p\n",
           IoEvent->DokanOpenInfo, currentEventId, IoEvent);

  if (openTargetDirectory && origFileName == NULL) {
    status = STATUS_INSUFFICIENT_RESOURCES;
  } else if (IoEvent->DokanInstance->DokanOperations->ZwCreateFile) {
    if ((origOptions & FILE_NON_DIRECTORY_FILE) &&
        (origOptions & FILE_DIRECTORY_FILE)) {
      status = STATUS_INVALID_PARAMETER;
    } else {
      status = STATUS_SUCCESS;
      if (openTargetDirectory) {
        status = DokanProbeTargetDirectoryChild(IoEvent, origFileName,
                                                &ioSecurityContext, origOptions,
                                                &childExisted);
        IoEvent->DokanFileInfo.IsDirectory = TRUE;
      }
      if (!NT_SUCCESS(status)) {
        goto fail;
      }

      status = DokanPrepareSdAssignFailedCreate(IoEvent, fileName,
                                                &ioSecurityContext, origOptions,
                                                disposition, &callDisposition);
      if (!NT_SUCCESS(status)) {
        goto fail;
      }

      PDOKAN_FILENAME_SLOT preparedName = DokanFilenameTablePrepare(
          &IoEvent->DokanInstance->FileNameTable, fileName);
      if (preparedName == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
      }
      // Publish before ZwCreateFile (matching kernel DokanGetFCB lifetime) so a
      // concurrent rename of the file or an ancestor updates this slot while
      // ZwCreateFile runs; failed creates detach on fail:.
      IoEvent->DokanOpenInfo->NameSlot = DokanFilenameTableCommit(
          &IoEvent->DokanInstance->FileNameTable, preparedName);

      status = IoEvent->DokanInstance->DokanOperations->ZwCreateFile(
          fileName, &ioSecurityContext, ioSecurityContext.DesiredAccess,
          openTargetDirectory
              ? 0
              : IoEvent->EventContext->Operation.Create.FileAttributes,
          IoEvent->EventContext->Operation.Create.ShareAccess, callDisposition,
          options, &IoEvent->DokanFileInfo);

      if (!DokanFinalizeSdAssignFailedCreate(IoEvent, fileName, disposition,
                                             callDisposition, &status)) {
        goto fail;
      }

      if (openTargetDirectory) {
        if (status == STATUS_OBJECT_NAME_NOT_FOUND) {
          status = STATUS_OBJECT_PATH_NOT_FOUND;
        } else if (status == STATUS_NOT_A_DIRECTORY) {
          status = STATUS_INVALID_PARAMETER;
        }
      }
    }
  } else {
    status = STATUS_NOT_IMPLEMENTED;
  }

  // save the information about this access in DOKAN_OPEN_INFO
  IoEvent->DokanOpenInfo->IsDirectory = IoEvent->DokanFileInfo.IsDirectory;
  IoEvent->DokanOpenInfo->UserContext = IoEvent->DokanFileInfo.Context;

  if (!CreateSuccesStatusCheck(status, callDisposition)) {
    if (openTargetDirectory) {
      DbgPrint("SL_OPEN_TARGET_DIRECTORY specified\n");
    }
    goto fail;
  }

  if (!openTargetDirectory && !IoEvent->DokanFileInfo.IsDirectory &&
      IoEvent->DokanInstance->DokanOperations->SetValidDataLength != NULL &&
      (ioSecurityContext.DesiredAccess &
       (FILE_WRITE_DATA | GENERIC_WRITE | GENERIC_ALL | MAXIMUM_ALLOWED)) !=
          0) {
    IoEvent->DokanOpenInfo->HasManageVolumePrivilege =
        DokanCaptureManageVolumePrivilege(IoEvent);
  }

  // Publish only after all immutable per-open fields are initialized; failed
  // creates never enter OpenTable, and insertion cannot fail on an initialized
  // mount instance.
  IoEvent->DokanOpenInfo->TableEntry.CreateSerialNumber =
      IoEvent->EventContext->SerialNumber;
  IoEvent->DokanOpenInfo->CreateProcessId = IoEvent->EventContext->ProcessId;
  IoEvent->DokanOpenInfo->CleanedUp = 0;
  IoEvent->EventResult->Context = DokanOpenTableInsert(
      &IoEvent->DokanInstance->OpenTable, &IoEvent->DokanOpenInfo->TableEntry);
  assert(IoEvent->EventResult->Context != 0);

  IoEvent->EventResult->Status = STATUS_SUCCESS;
  if (openTargetDirectory) {
    IoEvent->EventResult->Operation.Create.Information =
        childExisted ? FILE_EXISTS : FILE_DOES_NOT_EXIST;
  } else {
    IoEvent->EventResult->Operation.Create.Information =
        DokanCreateSuccessInformation(callDisposition, status);
  }

  if (IoEvent->DokanFileInfo.IsDirectory) {
    IoEvent->EventResult->Operation.Create.Flags |=
        DOKAN_CREATE_REPLY_DIRECTORY;
  }
  goto cleanup;

fail:
  IoEvent->EventResult->Operation.Create.Information =
      (status == STATUS_OBJECT_NAME_COLLISION) ? FILE_EXISTS
                                               : FILE_DOES_NOT_EXIST;
  IoEvent->EventResult->Status = status;
  if (IoEvent->DokanOpenInfo) {
    DokanFilenameTableDetach(&IoEvent->DokanInstance->FileNameTable,
                             &IoEvent->DokanOpenInfo->NameSlot);
    PushFileOpenInfo(IoEvent->DokanOpenInfo);
    IoEvent->DokanOpenInfo = NULL;
  }

cleanup:
  if (origFileName) {
    free(origFileName);
  }

  IoEvent->EventResult->Flags |= DOKAN_EVENT_INFO_CREATE_REPLY;
  if (!NT_SUCCESS(IoEvent->EventResult->Status)) {
    IoEvent->EventResult->Context = 0;
  }

  DbgPrint("Dokan Information: DokanEndDispatchCreate() status = %lx, file "
           "handle = 0x%p, eventID = %04d, result = 0x%x\n",
           IoEvent->EventResult->Status, IoEvent->DokanOpenInfo,
           IoEvent->DokanOpenInfo ? IoEvent->DokanOpenInfo->EventId : -1,
           IoEvent->EventResult->Operation.Create.Information);
}
