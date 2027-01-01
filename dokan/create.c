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
#include "core/create_rules.h"

#include <assert.h>
#include <stddef.h>

#define DOKAN_CREATE_RESULT_VALID_FLAGS  \
  (DOKAN_CREATE_RESULT_HAS_INFORMATION | \
   DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS | DOKAN_CREATE_RESULT_HAS_SIZES)

C_ASSERT(sizeof(DOKAN_FILE_INFO) == (sizeof(void *) == 8 ? 64 : 56));
C_ASSERT(FIELD_OFFSET(DOKAN_FILE_INFO, CaseSensitive) == 46);

C_ASSERT(sizeof(DOKAN_UNICODE_STRING) == (sizeof(void *) == 8 ? 16u : 8u));
_Static_assert(_Alignof(DOKAN_UNICODE_STRING) == sizeof(void *),
               "DOKAN_UNICODE_STRING must be pointer-aligned");
C_ASSERT(sizeof(DOKAN_ACCESS_STATE) == (sizeof(void *) == 8 ? 64u : 40u));
_Static_assert(_Alignof(DOKAN_ACCESS_STATE) == sizeof(void *),
               "DOKAN_ACCESS_STATE must be pointer-aligned");
C_ASSERT(sizeof(DOKAN_IO_SECURITY_CONTEXT) ==
         (sizeof(void *) == 8 ? 72u : 44u));
_Static_assert(_Alignof(DOKAN_IO_SECURITY_CONTEXT) == sizeof(void *),
               "DOKAN_IO_SECURITY_CONTEXT must be pointer-aligned");

C_ASSERT(DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED == (1u << 0));
C_ASSERT(sizeof(DOKAN_CREATE_PARAMS) == DOKAN_CREATE_PARAMS_V3_0_SIZE);
C_ASSERT(sizeof(DOKAN_CREATE_PARAMS) == (sizeof(void *) == 8 ? 56u : 48u));
C_ASSERT((sizeof(DOKAN_CREATE_PARAMS) & 7u) == 0u);
_Static_assert(_Alignof(DOKAN_CREATE_PARAMS) == 8u,
               "DOKAN_CREATE_PARAMS must be 8-byte aligned");
C_ASSERT(offsetof(DOKAN_CREATE_PARAMS, StructSize) == 0u);
C_ASSERT(offsetof(DOKAN_CREATE_PARAMS, Flags) == 4u);
C_ASSERT(offsetof(DOKAN_CREATE_PARAMS, DesiredAccess) == 8u);
C_ASSERT(offsetof(DOKAN_CREATE_PARAMS, FileAttributes) == 12u);
C_ASSERT(offsetof(DOKAN_CREATE_PARAMS, ShareAccess) == 16u);
C_ASSERT(offsetof(DOKAN_CREATE_PARAMS, CreateDisposition) == 20u);
C_ASSERT(offsetof(DOKAN_CREATE_PARAMS, CreateOptions) == 24u);
C_ASSERT(offsetof(DOKAN_CREATE_PARAMS, SdAssignStatus) == 28u);
C_ASSERT(offsetof(DOKAN_CREATE_PARAMS, AllocationSize) == 32u);
C_ASSERT(offsetof(DOKAN_CREATE_PARAMS, SecurityContext) == 40u);
C_ASSERT(offsetof(DOKAN_CREATE_PARAMS, ReservedPtr) == 40u + sizeof(void *));
C_ASSERT(offsetof(DOKAN_CREATE_PARAMS, ReservedPtr) + sizeof(PVOID) ==
         sizeof(DOKAN_CREATE_PARAMS));

C_ASSERT(DOKAN_CREATE_RESULT_HAS_INFORMATION == (1u << 0));
C_ASSERT(DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS == (1u << 1));
C_ASSERT(DOKAN_CREATE_RESULT_HAS_SIZES == (1u << 2));
C_ASSERT(sizeof(DOKAN_CREATE_RESULT) == DOKAN_CREATE_RESULT_V3_0_SIZE);
C_ASSERT(sizeof(DOKAN_CREATE_RESULT) == 32u);
C_ASSERT((sizeof(DOKAN_CREATE_RESULT) & 7u) == 0u);
_Static_assert(_Alignof(DOKAN_CREATE_RESULT) == 8u,
               "DOKAN_CREATE_RESULT must be 8-byte aligned");
C_ASSERT(offsetof(DOKAN_CREATE_RESULT, StructSize) == 0u);
C_ASSERT(offsetof(DOKAN_CREATE_RESULT, Flags) == 4u);
C_ASSERT(offsetof(DOKAN_CREATE_RESULT, Information) == 8u);
C_ASSERT(offsetof(DOKAN_CREATE_RESULT, GrantedAccess) == 12u);
C_ASSERT(offsetof(DOKAN_CREATE_RESULT, EndOfFile) == 16u);
C_ASSERT(offsetof(DOKAN_CREATE_RESULT, AllocationSize) == 24u);
C_ASSERT(offsetof(DOKAN_CREATE_RESULT, AllocationSize) +
             sizeof(LARGE_INTEGER) ==
         sizeof(DOKAN_CREATE_RESULT));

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
    DOKAN_MUTATION_RESULT cleanupResult;
    RtlZeroMemory(&cleanupResult, sizeof(cleanupResult));
    cleanupResult.StructSize = (ULONG)sizeof(cleanupResult);
    // Synthetic cleanup (CHILD_PROBE or locally rejected create): no kernel
    // IRP_MJ_CLEANUP exists, so cleanupResult is intentionally ignored.
    ops->Cleanup(FileName, &cleanupResult, &cleanupInfo);
  }
  if (ops->CloseFile != NULL) {
    DOKAN_FILE_INFO closeInfo = baseInfo;
    ops->CloseFile(FileName, &closeInfo);
  }
}

static VOID DokanInitCreateResult(_Out_ DOKAN_CREATE_RESULT *Result) {
  RtlZeroMemory(Result, sizeof(*Result));
  Result->StructSize = (ULONG)sizeof(*Result);
}

static BOOL DokanDispositionMayCreate(_In_ ULONG Disposition) {
  return Disposition == FILE_CREATE || Disposition == FILE_OPEN_IF ||
         Disposition == FILE_OVERWRITE_IF || Disposition == FILE_SUPERSEDE;
}

static VOID DokanResolveEffectiveCreateAccess(
    _In_ const DOKAN_IO_SECURITY_CONTEXT *SecurityContext,
    _Out_ ACCESS_MASK *OutRemaining, _Out_opt_ ACCESS_MASK *OutPrev) {
  ACCESS_MASK remaining = SecurityContext->AccessState.RemainingDesiredAccess;
  const ACCESS_MASK prev = SecurityContext->AccessState.PreviouslyGrantedAccess;
  if (remaining == 0u && prev == 0u) {
    remaining = SecurityContext->DesiredAccess;
  }
  *OutRemaining = remaining;
  if (OutPrev != NULL) {
    *OutPrev = prev;
  }
}

static VOID DokanInitCreateParams(
    _Out_ DOKAN_CREATE_PARAMS *Params, _In_ const CREATE_CONTEXT *CreateCtx,
    _In_ const DOKAN_IO_SECURITY_CONTEXT *SecurityContext,
    _In_ ULONG CallDisposition, _In_ ULONG Options,
    _In_ BOOL OpenTargetDirectory) {
  ACCESS_MASK remaining = 0u;
  DokanResolveEffectiveCreateAccess(SecurityContext, &remaining, NULL);
  RtlZeroMemory(Params, sizeof(*Params));
  Params->StructSize = (ULONG)sizeof(*Params);
  // Keep MAXIMUM_ALLOWED in Params->DesiredAccess aligned with the effective
  // remaining mask validated by DokanValidateCreateGrantedAccess (matching
  // sys/create.c and also covering RemainingDesiredAccess setting
  // MAXIMUM_ALLOWED when SecurityContext->DesiredAccess does not).
  Params->DesiredAccess =
      (SecurityContext->DesiredAccess & ~(ACCESS_MASK)MAXIMUM_ALLOWED) |
      (remaining & MAXIMUM_ALLOWED);
  Params->FileAttributes = OpenTargetDirectory ? 0u : CreateCtx->FileAttributes;
  Params->ShareAccess = CreateCtx->ShareAccess;
  Params->CreateDisposition = CallDisposition;
  Params->CreateOptions = Options;
  Params->SdAssignStatus = STATUS_SUCCESS;
  Params->SecurityContext = SecurityContext;
  if (!OpenTargetDirectory) {
    Params->AllocationSize = CreateCtx->AllocationSize;
    if ((CreateCtx->CreateFlags & DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED) != 0u &&
        DokanDispositionMayCreate(CallDisposition)) {
      assert(!NT_SUCCESS(CreateCtx->SdAssignStatus));
      Params->Flags |= DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED;
      Params->SdAssignStatus = CreateCtx->SdAssignStatus;
    }
  }
}

static BOOL DokanResolveCreateInformation(_In_ ULONG Disposition,
                                          _In_ BOOL HasInformation,
                                          _In_ ULONG ReportedInfo,
                                          _Out_ PULONG OutInfo) {
  *OutInfo = 0u;
  if (!HasInformation) {
    if (ReportedInfo != 0u) {
      return FALSE;
    }
    switch (Disposition) {
      case FILE_OPEN:
        *OutInfo = FILE_OPENED;
        return TRUE;
      case FILE_CREATE:
        *OutInfo = FILE_CREATED;
        return TRUE;
      case FILE_OVERWRITE:
        *OutInfo = FILE_OVERWRITTEN;
        return TRUE;
      default:
        return FALSE;
    }
  }

  BOOL valid = FALSE;
  switch (Disposition) {
    case FILE_OPEN:
      valid = (ReportedInfo == FILE_OPENED);
      break;
    case FILE_CREATE:
      valid = (ReportedInfo == FILE_CREATED);
      break;
    case FILE_OVERWRITE:
      valid = (ReportedInfo == FILE_OVERWRITTEN);
      break;
    case FILE_OPEN_IF:
      valid = (ReportedInfo == FILE_OPENED || ReportedInfo == FILE_CREATED);
      break;
    case FILE_OVERWRITE_IF:
      valid =
          (ReportedInfo == FILE_OVERWRITTEN || ReportedInfo == FILE_CREATED);
      break;
    case FILE_SUPERSEDE:
      valid = (ReportedInfo == FILE_SUPERSEDED || ReportedInfo == FILE_CREATED);
      break;
    default:
      return FALSE;
  }
  if (!valid) {
    return FALSE;
  }
  *OutInfo = ReportedInfo;
  return TRUE;
}

static NTSTATUS DokanValidateCreateGrantedAccess(
    _In_ const DOKAN_IO_SECURITY_CONTEXT *SecurityContext,
    _In_ const DOKAN_CREATE_RESULT *Result) {
  ACCESS_MASK remaining = 0u;
  ACCESS_MASK prev = 0u;
  DokanResolveEffectiveCreateAccess(SecurityContext, &remaining, &prev);
  if ((remaining & DOKAN_CORE_GENERIC_ACCESS_MASK) != 0u) {
    GENERIC_MAPPING mapping = {FILE_GENERIC_READ, FILE_GENERIC_WRITE,
                               FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS};
    MapGenericMask(&remaining, &mapping);
  }
  const bool hasGranted =
      (Result->Flags & DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS) != 0u;
  return (NTSTATUS)DokanCoreValidateCreateGrantedAccess(
      hasGranted, (uint32_t)Result->GrantedAccess, (uint32_t)remaining,
      (uint32_t)prev, /*require_on_max_allowed=*/true);
}

static NTSTATUS DokanValidateCreateResult(
    _In_ const DOKAN_CREATE_PARAMS *Params,
    _In_ const DOKAN_CREATE_RESULT *Result, _Out_ PULONG OutInformation) {
  *OutInformation = 0u;
  if (Result->StructSize != (ULONG)sizeof(*Result)) {
    return STATUS_INVALID_PARAMETER;
  }
  if ((Result->Flags & ~DOKAN_CREATE_RESULT_VALID_FLAGS) != 0u) {
    return STATUS_INVALID_PARAMETER;
  }
  const BOOL hasInfo =
      (Result->Flags & DOKAN_CREATE_RESULT_HAS_INFORMATION) != 0u;
  if (!DokanResolveCreateInformation(Params->CreateDisposition, hasInfo,
                                     Result->Information, OutInformation)) {
    return STATUS_INVALID_PARAMETER;
  }
  if ((Result->Flags & DOKAN_CREATE_RESULT_HAS_SIZES) != 0u) {
    if (Result->EndOfFile.QuadPart < 0 || Result->AllocationSize.QuadPart < 0) {
      return STATUS_INVALID_PARAMETER;
    }
  } else if (Result->EndOfFile.QuadPart != 0 ||
             Result->AllocationSize.QuadPart != 0) {
    return STATUS_INVALID_PARAMETER;
  }
  // Match DokanCompleteCreate (sys/create.c) and live NTFS: when
  // SeAssignSecurity failed on a conditional create, reject FILE_CREATED with
  // SdAssignStatus while allowing FILE_OPENED, FILE_OVERWRITTEN, and
  // FILE_SUPERSEDED on existing objects.
  if ((Params->Flags & DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED) != 0u &&
      *OutInformation == FILE_CREATED) {
    assert(!NT_SUCCESS(Params->SdAssignStatus));
    return Params->SdAssignStatus;
  }
  return DokanValidateCreateGrantedAccess(Params->SecurityContext, Result);
}

// Non-destructive SL_OPEN_TARGET_DIRECTORY child existence probe per
// [MS-FSA 2.1.5.1.2]. Runs on isolated scratch DOKAN_IO_SECURITY_CONTEXT,
// DOKAN_CREATE_PARAMS, DOKAN_CREATE_RESULT, and DOKAN_FILE_INFO (FcbId = 0,
// CHILD_PROBE) that are never inserted into OpenTable and never touch the
// parent directory open's descriptors. DokanContext stays valid only during the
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

  // Override DesiredAccess, RemainingDesiredAccess, PreviouslyGrantedAccess,
  // and SecurityDescriptor so a parent MAXIMUM_ALLOWED or creator SD never
  // leaks into the probe, while preserving AccessState.OriginalDesiredAccess.
  DOKAN_IO_SECURITY_CONTEXT probeSecurity = *SecurityContext;
  probeSecurity.DesiredAccess = FILE_READ_ATTRIBUTES;
  probeSecurity.AccessState.RemainingDesiredAccess = FILE_READ_ATTRIBUTES;
  probeSecurity.AccessState.PreviouslyGrantedAccess = 0u;
  probeSecurity.AccessState.SecurityDescriptor = NULL;

  DOKAN_CREATE_PARAMS probeParams;
  RtlZeroMemory(&probeParams, sizeof(probeParams));
  probeParams.StructSize = (ULONG)sizeof(probeParams);
  probeParams.DesiredAccess = FILE_READ_ATTRIBUTES;
  probeParams.ShareAccess =
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  probeParams.CreateDisposition = FILE_OPEN;
  probeParams.CreateOptions = OrigOptions & FILE_OPEN_REPARSE_POINT;
  probeParams.SdAssignStatus = STATUS_SUCCESS;
  probeParams.SecurityContext = &probeSecurity;

  DOKAN_CREATE_RESULT probeResult;
  DokanInitCreateResult(&probeResult);

  DOKAN_FILE_INFO probeInfo;
  DokanInitProbeFileInfo(&probeInfo, IoEvent, /*FcbId=*/0,
                         DOKAN_FILE_INFO_FLAG_CHILD_PROBE);

  const NTSTATUS probeStatus =
      ops->ZwCreateFile(ChildFileName, &probeParams, &probeResult, &probeInfo);
  const ULONG pid = IoEvent->EventContext->ProcessId;

  if (NT_SUCCESS(probeStatus) && probeStatus != STATUS_SUCCESS) {
    if (probeInfo.Context != 0) {
      DokanRetireUnpublishedOpen(instance, ChildFileName, &probeInfo,
                                 /*FcbId=*/0, pid,
                                 DOKAN_FILE_INFO_FLAG_CHILD_PROBE |
                                     DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    }
    return STATUS_INVALID_PARAMETER;
  }
  if (probeStatus == STATUS_SUCCESS) {
    ULONG probeInfoCode = 0u;
    const NTSTATUS validateStatus =
        DokanValidateCreateResult(&probeParams, &probeResult, &probeInfoCode);
    const ULONG retireFlags = NT_SUCCESS(validateStatus)
                                  ? DOKAN_FILE_INFO_FLAG_CHILD_PROBE
                                  : (DOKAN_FILE_INFO_FLAG_CHILD_PROBE |
                                     DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    DokanRetireUnpublishedOpen(instance, ChildFileName, &probeInfo,
                               /*FcbId=*/0, pid, retireFlags);
    return validateStatus;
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

static VOID DokanStripLastPathComponent(_Inout_z_ WCHAR *FileName) {
  BOOL found = FALSE;
  size_t lastSep = 0;
  for (size_t i = 0; FileName[i] != L'\0'; ++i) {
    if ((FileName[i] == L'\\' || FileName[i] == L'/') &&
        FileName[i + 1] != L'\0') {
      lastSep = i;
      found = TRUE;
    }
  }
  if (!found) {
    return;
  }
  if (lastSep == 0) {
    FileName[0] = L'\\';
    FileName[1] = L'\0';
  } else {
    FileName[lastSep] = L'\0';
  }
}

static BOOL DokanCreateMayWriteData(
    _In_ const DOKAN_IO_SECURITY_CONTEXT *SecurityContext,
    _In_ const DOKAN_CREATE_RESULT *Result) {
  if ((Result->Flags & DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS) != 0u) {
    const ACCESS_MASK combined =
        Result->GrantedAccess |
        SecurityContext->AccessState.PreviouslyGrantedAccess;
    return (combined & FILE_WRITE_DATA) != 0u;
  }
  return ((SecurityContext->DesiredAccess |
           SecurityContext->AccessState.PreviouslyGrantedAccess) &
          (FILE_WRITE_DATA | GENERIC_WRITE | GENERIC_ALL)) != 0u;
}

typedef struct _DOKAN_CREATE_DISPATCH_STATE {
  LPCWSTR FileName;
  LPCWSTR OrigFileName;
  const DOKAN_IO_SECURITY_CONTEXT *SecurityContext;
  ULONG CallDisposition;
  DWORD Options;
  DWORD OrigOptions;
  BOOL OpenTargetDirectory;
  BOOL ChildExisted;
  ULONG ResolvedInfo;
  DOKAN_CREATE_RESULT Result;
} DOKAN_CREATE_DISPATCH_STATE;

static NTSTATUS DokanFinalizeCreateCallback(
    _Inout_ PDOKAN_IO_EVENT IoEvent, _In_ const DOKAN_CREATE_PARAMS *Params,
    _In_ NTSTATUS CallbackStatus, _Inout_ DOKAN_CREATE_DISPATCH_STATE *State) {
  const ULONG64 fcbId = IoEvent->EventContext->Operation.Create.FcbId;
  const ULONG pid = IoEvent->EventContext->ProcessId;
  // Reject STATUS_PENDING (reserved for future async completion, #1386) and any
  // other non-zero NT_SUCCESS status to match DokanCoreNormalizeCreateReply.
  if (NT_SUCCESS(CallbackStatus) && CallbackStatus != STATUS_SUCCESS) {
    if (IoEvent->DokanFileInfo.Context != 0) {
      DokanRetireUnpublishedOpen(IoEvent->DokanInstance, State->FileName,
                                 &IoEvent->DokanFileInfo, fcbId, pid,
                                 DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
    }
    IoEvent->DokanFileInfo.Context = 0;
    IoEvent->DokanFileInfo.DeletePending = FALSE;
    return STATUS_INVALID_PARAMETER;
  }
  if (CallbackStatus == STATUS_SUCCESS) {
    const NTSTATUS validateStatus =
        DokanValidateCreateResult(Params, &State->Result, &State->ResolvedInfo);
    if (!NT_SUCCESS(validateStatus)) {
      DokanRetireUnpublishedOpen(IoEvent->DokanInstance, State->FileName,
                                 &IoEvent->DokanFileInfo, fcbId, pid,
                                 DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED);
      IoEvent->DokanFileInfo.Context = 0;
      IoEvent->DokanFileInfo.DeletePending = FALSE;
      return validateStatus;
    }
    return STATUS_SUCCESS;
  }
  if (State->OpenTargetDirectory) {
    if (CallbackStatus == STATUS_OBJECT_NAME_NOT_FOUND) {
      return STATUS_OBJECT_PATH_NOT_FOUND;
    }
    if (CallbackStatus == STATUS_NOT_A_DIRECTORY) {
      return STATUS_INVALID_PARAMETER;
    }
  }
  return CallbackStatus;
}

static NTSTATUS DokanInvokeAndValidateCreate(
    _Inout_ PDOKAN_IO_EVENT IoEvent,
    _Inout_ DOKAN_CREATE_DISPATCH_STATE *State) {
  State->ChildExisted = TRUE;
  State->ResolvedInfo = 0u;
  DokanInitCreateResult(&State->Result);

  const DOKAN_OPERATIONS *ops = IoEvent->DokanInstance->DokanOperations;
  if (ops->ZwCreateFile == NULL) {
    return STATUS_NOT_IMPLEMENTED;
  }
  if ((State->OrigOptions & FILE_NON_DIRECTORY_FILE) != 0 &&
      (State->OrigOptions & FILE_DIRECTORY_FILE) != 0) {
    return STATUS_INVALID_PARAMETER;
  }

  if (State->OpenTargetDirectory) {
    if (State->OrigFileName == NULL) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    const NTSTATUS probeStatus = DokanProbeTargetDirectoryChild(
        IoEvent, State->OrigFileName, State->SecurityContext,
        State->OrigOptions, &State->ChildExisted);
    IoEvent->DokanFileInfo.IsDirectory = TRUE;
    if (!NT_SUCCESS(probeStatus)) {
      return probeStatus;
    }
  }

  const CREATE_CONTEXT *createCtx = &IoEvent->EventContext->Operation.Create;
  DOKAN_CREATE_PARAMS createParams;
  DokanInitCreateParams(&createParams, createCtx, State->SecurityContext,
                        State->CallDisposition, State->Options,
                        State->OpenTargetDirectory);
  if (createParams.AllocationSize.QuadPart < 0) {
    return STATUS_INVALID_PARAMETER;
  }
  // Defense-in-depth: dokan3.sys rejects FILE_CREATE at dispatch when
  // SeAssignSecurity fails.
  if ((createParams.Flags & DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED) != 0u &&
      State->CallDisposition == FILE_CREATE) {
    return createParams.SdAssignStatus;
  }

  PDOKAN_FILENAME_SLOT preparedName = DokanFilenameTablePrepare(
      &IoEvent->DokanInstance->FileNameTable, State->FileName);
  if (preparedName == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  // Publish before ZwCreateFile (matching kernel DokanGetFCB lifetime) so a
  // concurrent rename of the file or an ancestor updates this slot while
  // ZwCreateFile runs; failed creates detach on fail:.
  IoEvent->DokanOpenInfo->NameSlot = DokanFilenameTableCommit(
      &IoEvent->DokanInstance->FileNameTable, preparedName);

  const NTSTATUS status = ops->ZwCreateFile(
      State->FileName, &createParams, &State->Result, &IoEvent->DokanFileInfo);
  return DokanFinalizeCreateCallback(IoEvent, &createParams, status, State);
}

static VOID DokanMarshalCreateReply(_Inout_ PEVENT_INFORMATION EventResult,
                                    _In_ const DOKAN_CREATE_RESULT *Result,
                                    _In_ ULONG ResolvedInfo,
                                    _In_ BOOL IsDirectory,
                                    _In_ BOOL OpenTargetDirectory,
                                    _In_ BOOL ChildExisted) {
  ULONG replyFlags = 0u;
  EventResult->Status = STATUS_SUCCESS;
  if (OpenTargetDirectory) {
    EventResult->Operation.Create.Information =
        ChildExisted ? FILE_EXISTS : FILE_DOES_NOT_EXIST;
  } else {
    EventResult->Operation.Create.Information = ResolvedInfo;
  }
  if (IsDirectory) {
    replyFlags |= DOKAN_CREATE_REPLY_DIRECTORY;
  }
  if ((Result->Flags & DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS) != 0u) {
    replyFlags |= DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS;
    EventResult->Operation.Create.GrantedAccess = Result->GrantedAccess;
  }
  if ((Result->Flags & DOKAN_CREATE_RESULT_HAS_SIZES) != 0u) {
    replyFlags |= DOKAN_CREATE_REPLY_HAS_SIZES;
    EventResult->Operation.Create.EndOfFile = Result->EndOfFile;
    EventResult->Operation.Create.AllocationSize = Result->AllocationSize;
  }
  EventResult->Operation.Create.Flags = replyFlags;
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
    DokanStripLastPathComponent(fileName);
  } else if (options & FILE_DIRECTORY_FILE) {
    // To open directory (even if this flag is not specified, a directory can
    // still be opened).
    IoEvent->DokanFileInfo.IsDirectory = TRUE;
  }

  DbgPrint("###Create file handle = 0x%p, eventID = %04d, event Info = 0x%p\n",
           IoEvent->DokanOpenInfo, currentEventId, IoEvent);

  DOKAN_CREATE_DISPATCH_STATE dispatchState;
  RtlZeroMemory(&dispatchState, sizeof(dispatchState));
  dispatchState.FileName = fileName;
  dispatchState.OrigFileName = origFileName;
  dispatchState.SecurityContext = &ioSecurityContext;
  dispatchState.CallDisposition = callDisposition;
  dispatchState.Options = options;
  dispatchState.OrigOptions = origOptions;
  dispatchState.OpenTargetDirectory = openTargetDirectory;
  status = DokanInvokeAndValidateCreate(IoEvent, &dispatchState);
  if (status != STATUS_SUCCESS) {
    goto fail;
  }

  // Save the validated information about this access in DOKAN_OPEN_INFO.
  IoEvent->DokanOpenInfo->IsDirectory = IoEvent->DokanFileInfo.IsDirectory;
  IoEvent->DokanOpenInfo->UserContext = IoEvent->DokanFileInfo.Context;

  if (!openTargetDirectory && !IoEvent->DokanFileInfo.IsDirectory &&
      IoEvent->DokanInstance->DokanOperations->SetValidDataLength != NULL &&
      DokanCreateMayWriteData(&ioSecurityContext, &dispatchState.Result)) {
    IoEvent->DokanOpenInfo->HasManageVolumePrivilege =
        DokanCaptureManageVolumePrivilege(IoEvent);
  }

  // Publish only after all validation passes and immutable per-open fields are
  // initialized; failed or rejected creates never enter OpenTable, and
  // insertion cannot fail on an initialized mount instance.
  IoEvent->DokanOpenInfo->TableEntry.CreateSerialNumber =
      IoEvent->EventContext->SerialNumber;
  IoEvent->DokanOpenInfo->CreateProcessId = IoEvent->EventContext->ProcessId;
  IoEvent->DokanOpenInfo->CleanedUp = 0;
  IoEvent->EventResult->Context = DokanOpenTableInsert(
      &IoEvent->DokanInstance->OpenTable, &IoEvent->DokanOpenInfo->TableEntry);
  assert(IoEvent->EventResult->Context != 0);

  DokanMarshalCreateReply(IoEvent->EventResult, &dispatchState.Result,
                          dispatchState.ResolvedInfo,
                          IoEvent->DokanFileInfo.IsDirectory != 0,
                          openTargetDirectory, dispatchState.ChildExisted);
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
  free(origFileName);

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
