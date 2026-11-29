/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2025 Google, Inc.
  Copyright (C) 2015 - 2019 Adrien J. <liryna.stark@gmail.com>
  Copyright (C) 2015 - 2019 Maxime C. <maxime@islog.com>
  Copyright (C) 2007 - 2011 Hiroki Asakawa <info@dokan-dev.net>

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
 * mirror_security.c - Scoped caller impersonation and NT object identity
 *
 * Layer: NTFS backend plumbing.
 *
 * Implements fail-closed thread impersonation (MIRROR_IMPERSONATION),
 * OBJECT_ATTRIBUTES flags (OBJ_CASE_INSENSITIVE /
 * OBJ_IGNORE_IMPERSONATED_DEVICEMAP), raw verbatim NT opens with optional
 * SecurityIdentification QoS, FileIdInformation / FileAccessInformation
 * queries, and scoped SE_BACKUP_NAME reads for execute-only SEC_IMAGE paging.
 */

#include "mirror_security.h"
#include "mirror.h"
#include "mirror_path.h"
#include <string.h>
#include <winbase.h>

static VOID MirrorClearThreadToken(void) {
  if (!SetThreadToken(NULL, NULL)) {
    MirrorDbgPrint(L"\tSetThreadToken(NULL, NULL) failed: %lu\n",
                   GetLastError());
    if (!RevertToSelf()) {
      MirrorDbgPrint(L"\tRevertToSelf fallback failed: %lu\n", GetLastError());
      // Never return a worker thread to the Dokan pool still impersonating a
      // caller or elevated SE_BACKUP_NAME token.
      (void)TerminateProcess(GetCurrentProcess(), (UINT)STATUS_ACCESS_DENIED);
    }
  }
}

NTSTATUS MirrorBeginImpersonation(_In_opt_ HANDLE Token,
                                  _Out_ PMIRROR_IMPERSONATION State) {
  State->Active = FALSE;
  if (!g_ImpersonateCallerUser) {
    return STATUS_SUCCESS;
  }
  if (Token == NULL || Token == INVALID_HANDLE_VALUE) {
    MirrorDbgPrint(L"\tCaller impersonation token is invalid\n");
    return STATUS_ACCESS_DENIED;
  }
  if (!ImpersonateLoggedOnUser(Token)) {
    MirrorDbgPrint(L"\tImpersonateLoggedOnUser failed: %lu\n", GetLastError());
    return STATUS_ACCESS_DENIED;
  }
  State->Active = TRUE;
  return STATUS_SUCCESS;
}

VOID MirrorEndImpersonation(_Inout_ PMIRROR_IMPERSONATION State) {
  if (!State->Active) {
    return;
  }
  State->Active = FALSE;
  MirrorClearThreadToken();
}

NTSTATUS MirrorWin32ErrorToFailureStatus(_In_ DWORD Error) {
  NTSTATUS status = DokanNtStatusFromWin32(Error);
  return NT_SUCCESS(status) ? STATUS_ACCESS_DENIED : status;
}

ULONG MirrorGetObjectAttributesFlags(void) {
  // dokan3.sys keys FCBs by mount-wide DOKAN_OPTION_CASE_SENSITIVE, so mirror
  // follows g_CaseSensitive instead of per-create DokanFileInfo->CaseSensitive.
  // Under /p, ignore any per-LUID caller DosDevices map so \??\<root> always
  // resolves in the global/process device map.
  ULONG objAttrs = g_CaseSensitive ? 0 : OBJ_CASE_INSENSITIVE;
  if (g_ImpersonateCallerUser) {
    objAttrs |= OBJ_IGNORE_IMPERSONATED_DEVICEMAP;
  }
  return objAttrs;
}

NTSTATUS MirrorNtOpenExistingHandle(_In_ LPCWSTR FileName,
                                    _In_ ACCESS_MASK DesiredAccess,
                                    _In_ ULONG ShareAccess,
                                    _In_ ULONG CreateOptions,
                                    _In_ BOOL UseIdentificationQos,
                                    _Out_ PHANDLE OutHandle) {
  *OutHandle = INVALID_HANDLE_VALUE;

  MIRROR_NT_PATH ntPath;
  NTSTATUS status = MirrorBuildNtPath(&ntPath, FileName);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  DesiredAccess |= SYNCHRONIZE;
  if ((CreateOptions & FILE_SYNCHRONOUS_IO_ALERT) == 0) {
    CreateOptions |= FILE_SYNCHRONOUS_IO_NONALERT;
  }

  OBJECT_ATTRIBUTES oa;
  InitializeObjectAttributes(&oa, &ntPath.Us, MirrorGetObjectAttributesFlags(),
                             NULL, NULL);
  SECURITY_QUALITY_OF_SERVICE sqos;
  if (UseIdentificationQos) {
    // Cap impersonation level on non-impersonated process-token / backup opens
    // so any caller-controlled reparse chain to a named pipe or server
    // endpoint cannot impersonate the mirror process token.
    ZeroMemory(&sqos, sizeof(sqos));
    sqos.Length = (DWORD)sizeof(sqos);
    sqos.ImpersonationLevel = SecurityIdentification;
    sqos.ContextTrackingMode = SECURITY_DYNAMIC_TRACKING;
    sqos.EffectiveOnly = FALSE;
    oa.SecurityQualityOfService = &sqos;
  }

  IO_STATUS_BLOCK iosb;
  ZeroMemory(&iosb, sizeof(iosb));
  HANDLE handle = INVALID_HANDLE_VALUE;
  status = NtCreateFile(&handle, DesiredAccess, &oa, &iosb, NULL, 0,
                        ShareAccess, FILE_OPEN, CreateOptions, NULL, 0);
  MirrorFreeNtPath(&ntPath);
  if (NT_SUCCESS(status)) {
    if (MirrorIsValidHandle(handle)) {
      *OutHandle = handle;
    } else {
      status = STATUS_INVALID_HANDLE;
    }
  }
  return status;
}

NTSTATUS MirrorQueryFileIdentity(_In_ HANDLE Handle,
                                 _Out_ PMIRROR_NT_FILE_ID_INFORMATION OutId) {
  ZeroMemory(OutId, sizeof(*OutId));
  IO_STATUS_BLOCK iosb;
  ZeroMemory(&iosb, sizeof(iosb));
  NTSTATUS status = NtQueryInformationFile(
      Handle, &iosb, OutId, sizeof(*OutId),
      (FILE_INFORMATION_CLASS)MIRROR_FILE_ID_INFORMATION);
  if (!NT_SUCCESS(status)) {
    ZeroMemory(OutId, sizeof(*OutId));
    return status;
  }
  if (iosb.Information < sizeof(*OutId)) {
    ZeroMemory(OutId, sizeof(*OutId));
    return STATUS_INFO_LENGTH_MISMATCH;
  }
  return STATUS_SUCCESS;
}

NTSTATUS MirrorQueryGrantedAccess(_In_ HANDLE Handle,
                                  _Out_ ACCESS_MASK* OutGrantedAccess) {
  *OutGrantedAccess = 0;
  IO_STATUS_BLOCK iosb;
  ZeroMemory(&iosb, sizeof(iosb));
  MIRROR_NT_FILE_ACCESS_INFORMATION accessInfo;
  ZeroMemory(&accessInfo, sizeof(accessInfo));
  NTSTATUS status = NtQueryInformationFile(
      Handle, &iosb, &accessInfo, sizeof(accessInfo),
      (FILE_INFORMATION_CLASS)MIRROR_FILE_ACCESS_INFORMATION);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  if (iosb.Information < sizeof(accessInfo)) {
    return STATUS_INFO_LENGTH_MISMATCH;
  }
  *OutGrantedAccess = accessInfo.AccessFlags;
  return STATUS_SUCCESS;
}

BOOL MirrorVerifyFileIdentity(
    _In_ HANDLE Handle, _In_ const MIRROR_NT_FILE_ID_INFORMATION* Expected) {
  MIRROR_NT_FILE_ID_INFORMATION actual;
  if (!NT_SUCCESS(MirrorQueryFileIdentity(Handle, &actual))) {
    return FALSE;
  }
  return actual.VolumeSerialNumber == Expected->VolumeSerialNumber &&
         memcmp(actual.FileId.Identifier, Expected->FileId.Identifier,
                sizeof(actual.FileId.Identifier)) == 0;
}

NTSTATUS MirrorOpenScopedBackupReadHandle(
    _In_ LPCWSTR FileName,
    _In_ const MIRROR_NT_FILE_ID_INFORMATION* ExpectedIdentity,
    _Out_ PHANDLE OutHandle) {
  *OutHandle = INVALID_HANDLE_VALUE;

  LUID backupLuid;
  if (!LookupPrivilegeValueW(NULL, SE_BACKUP_NAME, &backupLuid)) {
    return MirrorWin32ErrorToFailureStatus(GetLastError());
  }

  HANDLE procToken = NULL;
  HANDLE impToken = NULL;
  HANDLE handle = INVALID_HANDLE_VALUE;
  BOOL threadTokenSet = FALSE;
  NTSTATUS status = STATUS_ACCESS_DENIED;

  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY,
                        &procToken)) {
    return MirrorWin32ErrorToFailureStatus(GetLastError());
  }

  if (!DuplicateTokenEx(
          procToken, TOKEN_IMPERSONATE | TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY,
          NULL, SecurityImpersonation, TokenImpersonation, &impToken)) {
    status = MirrorWin32ErrorToFailureStatus(GetLastError());
    goto cleanup;
  }

  TOKEN_PRIVILEGES priv;
  priv.PrivilegeCount = 1;
  priv.Privileges[0].Luid = backupLuid;
  priv.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  SetLastError(ERROR_SUCCESS);
  BOOL adjusted =
      AdjustTokenPrivileges(impToken, FALSE, &priv, sizeof(priv), NULL, NULL);
  DWORD adjErr = GetLastError();
  if (!adjusted || adjErr != ERROR_SUCCESS) {
    // DokanNtStatusFromWin32(ERROR_NOT_ALL_ASSIGNED) maps to informational
    // STATUS_NOT_ALL_ASSIGNED (0x00000106), which passes NT_SUCCESS(); report
    // STATUS_PRIVILEGE_NOT_HELD instead.
    if (adjErr == ERROR_NOT_ALL_ASSIGNED) {
      status = STATUS_PRIVILEGE_NOT_HELD;
    } else {
      status = MirrorWin32ErrorToFailureStatus(adjErr);
    }
    goto cleanup;
  }

  if (!SetThreadToken(NULL, impToken)) {
    status = MirrorWin32ErrorToFailureStatus(GetLastError());
    goto cleanup;
  }
  threadTokenSet = TRUE;

  status = MirrorNtOpenExistingHandle(
      FileName, FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      FILE_OPEN_FOR_BACKUP_INTENT | FILE_SYNCHRONOUS_IO_NONALERT,
      /*UseIdentificationQos=*/TRUE, &handle);

cleanup:
  if (threadTokenSet) {
    MirrorClearThreadToken();
  }
  if (impToken != NULL) {
    CloseHandle(impToken);
  }
  if (procToken != NULL) {
    CloseHandle(procToken);
  }

  if (!NT_SUCCESS(status)) {
    return status;
  }
  if (!MirrorVerifyFileIdentity(handle, ExpectedIdentity)) {
    MirrorDbgPrint(
        L"\tBackup paging handle identity mismatch; denying access\n");
    NtClose(handle);
    return STATUS_ACCESS_DENIED;
  }
  *OutHandle = handle;
  return STATUS_SUCCESS;
}
