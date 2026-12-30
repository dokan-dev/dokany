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
#include <sddl.h>
/*
 * DefaultGetFileSecurity build a sddl of the current process user
 * with authenticate user rights for context menu. (New Folder, ...)
 * TODO - Only calculate the user's group sid once
 */
NTSTATUS DefaultGetFileSecurity(LPCWSTR FileName,
                                PSECURITY_INFORMATION SecurityInformation,
                                PSECURITY_DESCRIPTOR SecurityDescriptor,
                                ULONG BufferLength, PULONG LengthNeeded,
                                PDOKAN_FILE_INFO DokanFileInfo) {
  WCHAR buffer[1024];
  WCHAR finalBuffer[2048];
  PTOKEN_USER userToken = NULL;
  PTOKEN_GROUPS groupsToken = NULL;
  HANDLE tokenHandle = NULL;
  LPTSTR userSidString = NULL;
  LPTSTR groupSidString = NULL;
  PSECURITY_DESCRIPTOR SecurityDescriptorTmp = NULL;
  LPTSTR pStringBuffer = NULL;
  ULONG Size = 0;
  DWORD returnLength = 0;
  NTSTATUS status = STATUS_NOT_IMPLEMENTED;

  UNREFERENCED_PARAMETER(FileName);

  if (OpenProcessToken(GetCurrentProcess(), TOKEN_READ, &tokenHandle) ==
      FALSE) {
    DbgPrint("  OpenProcessToken failed: %d\n", GetLastError());
    goto cleanup;
  }

  if (!GetTokenInformation(tokenHandle, TokenUser, buffer, sizeof(buffer),
                           &returnLength)) {
    DbgPrint("  GetTokenInformation failed: %d\n", GetLastError());
    goto cleanup;
  }

  userToken = (PTOKEN_USER)buffer;
  if (!ConvertSidToStringSid(userToken->User.Sid, &userSidString)) {
    DbgPrint("  ConvertSidToStringSid failed: %d\n", GetLastError());
    goto cleanup;
  }

  if (!GetTokenInformation(tokenHandle, TokenGroups, buffer, sizeof(buffer),
                           &returnLength)) {
    DbgPrint("  GetTokenInformation failed: %d\n", GetLastError());
    goto cleanup;
  }

  groupsToken = (PTOKEN_GROUPS)buffer;
  if (groupsToken->GroupCount > 0) {
    if (!ConvertSidToStringSid(groupsToken->Groups[0].Sid, &groupSidString)) {
      DbgPrint("  ConvertSidToStringSid failed: %d\n", GetLastError());
      goto cleanup;
    }
    swprintf_s(buffer, 1024, L"O:%lsG:%ls", userSidString, groupSidString);
  } else {
    swprintf_s(buffer, 1024, L"O:%ls", userSidString);
  }

  // Authenticated users rights
  if (DokanFileInfo->IsDirectory) {
    swprintf_s(finalBuffer, 2048, L"%lsD:PAI(A;OICI;FA;;;AU)", buffer);
  } else {
    swprintf_s(finalBuffer, 2048, L"%lsD:AI(A;ID;FA;;;AU)", buffer);
  }

  if (!ConvertStringSecurityDescriptorToSecurityDescriptor(
          finalBuffer, SDDL_REVISION_1, &SecurityDescriptorTmp, &Size)) {
    goto cleanup;
  }

  if (!ConvertSecurityDescriptorToStringSecurityDescriptor(
          SecurityDescriptorTmp, SDDL_REVISION_1, *SecurityInformation,
          &pStringBuffer, NULL)) {
    goto cleanup;
  }

  LocalFree(SecurityDescriptorTmp);
  SecurityDescriptorTmp = NULL;
  Size = 0;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptor(
          pStringBuffer, SDDL_REVISION_1, &SecurityDescriptorTmp, &Size)) {
    goto cleanup;
  }

  *LengthNeeded = Size;
  if (Size > BufferLength) {
    status = STATUS_BUFFER_OVERFLOW;
    goto cleanup;
  }

  memcpy(SecurityDescriptor, SecurityDescriptorTmp, Size);
  status = STATUS_SUCCESS;

cleanup:
  if (pStringBuffer != NULL) {
    LocalFree(pStringBuffer);
  }
  if (SecurityDescriptorTmp != NULL) {
    LocalFree(SecurityDescriptorTmp);
  }
  if (groupSidString != NULL) {
    LocalFree(groupSidString);
  }
  if (userSidString != NULL) {
    LocalFree(userSidString);
  }
  if (tokenHandle != NULL) {
    CloseHandle(tokenHandle);
  }
  return status;
}

VOID DispatchQuerySecurity(PDOKAN_IO_EVENT IoEvent) {
  NTSTATUS status = STATUS_NOT_IMPLEMENTED;
  ULONG lengthNeeded = 0;

  PDOKAN_SHARED_FILENAME fileName = DokanAcquireEventFileNameOrFail(IoEvent);
  if (fileName == NULL) {
    return;
  }

  ULONG requestedLength =
      IoEvent->EventContext->Operation.Security.BufferLength;
  if (!DokanPrepareDispatchResult(IoEvent, requestedLength,
                                  /*UseExtraMemoryPool=*/FALSE,
                                  /*ClearNonPoolBuffer=*/TRUE, fileName)) {
    return;
  }

  size_t allocBufferSize = IOEVENT_RESULT_BUFFER_SIZE(IoEvent);
  ULONG bufferLength = requestedLength < allocBufferSize
                           ? requestedLength
                           : (ULONG)allocBufferSize;

  DbgPrint("###GetFileSecurity file handle = 0x%p, eventID = %04d, event Info "
           "= 0x%p\n",
           IoEvent->DokanOpenInfo,
           IoEvent->DokanOpenInfo != NULL ? IoEvent->DokanOpenInfo->EventId
                                          : -1,
           IoEvent);

  if (IoEvent->DokanInstance->DokanOperations->GetFileSecurity) {
    status = IoEvent->DokanInstance->DokanOperations->GetFileSecurity(
        fileName->Buffer,
        &IoEvent->EventContext->Operation.Security.SecurityInformation,
        &IoEvent->EventResult->Buffer, bufferLength, &lengthNeeded,
        &IoEvent->DokanFileInfo);
  }

  if (status == STATUS_NOT_IMPLEMENTED) {
    status = DefaultGetFileSecurity(
        fileName->Buffer,
        &IoEvent->EventContext->Operation.Security.SecurityInformation,
        &IoEvent->EventResult->Buffer, bufferLength, &lengthNeeded,
        &IoEvent->DokanFileInfo);
  }

  IoEvent->EventResult->Status = status;
  IoEvent->EventResult->BufferLength = 0;
  IoEvent->EventResult->Operation.Security.LengthNeeded = 0;

  if (status == STATUS_BUFFER_OVERFLOW ||
      (status == STATUS_SUCCESS && bufferLength < lengthNeeded)) {
    // Filesystem applications should return STATUS_BUFFER_OVERFLOW when the
    // caller buffer is too small; normalize before sending because the driver
    // rejects STATUS_SUCCESS replies whose BufferLength exceeds the caller
    // buffer.
    IoEvent->EventResult->Status = STATUS_BUFFER_OVERFLOW;
    IoEvent->EventResult->Operation.Security.LengthNeeded = lengthNeeded;
  } else if (status == STATUS_SUCCESS) {
    IoEvent->EventResult->BufferLength = lengthNeeded;
  }

  DokanFilenameStringRelease(fileName);
  EventCompletion(IoEvent);
}

VOID DispatchSetSecurity(PDOKAN_IO_EVENT IoEvent) {
  NTSTATUS status = STATUS_NOT_IMPLEMENTED;
  PSECURITY_DESCRIPTOR securityDescriptor;

  PDOKAN_SHARED_FILENAME fileName = DokanAcquireEventFileNameOrFail(IoEvent);
  if (fileName == NULL) {
    return;
  }

  if (!DokanPrepareDispatchResult(IoEvent, 0, /*UseExtraMemoryPool=*/FALSE,
                                  /*ClearNonPoolBuffer=*/TRUE, fileName)) {
    return;
  }

  DbgPrint(
      "###SetSecurity file handle = 0x%p, eventID = %04d, event Info = 0x%p\n",
      IoEvent->DokanOpenInfo,
      IoEvent->DokanOpenInfo != NULL ? IoEvent->DokanOpenInfo->EventId : -1,
      IoEvent);

  const ULONG sdOffset =
      IoEvent->EventContext->Operation.SetSecurity.BufferOffset;
  const ULONG sdLength =
      IoEvent->EventContext->Operation.SetSecurity.BufferLength;
  const VOID *sdRaw = NULL;
  if (sdLength < (ULONG)sizeof(SECURITY_DESCRIPTOR_RELATIVE) ||
      !DokanResolveEventContextSlice(IoEvent->EventContext, sdOffset, sdLength,
                                     (ULONG)sizeof(ULONG), &sdRaw) ||
      sdRaw == NULL) {
    status = STATUS_INVALID_PARAMETER;
  } else {
    SECURITY_DESCRIPTOR_RELATIVE sdHeader;
    RtlCopyMemory(&sdHeader, sdRaw, sizeof(sdHeader));
    if ((sdHeader.Control & SE_SELF_RELATIVE) == 0) {
      status = STATUS_INVALID_PARAMETER;
    } else if (IoEvent->DokanInstance->DokanOperations->SetFileSecurity) {
      securityDescriptor =
          (PSECURITY_DESCRIPTOR)((PCHAR)IoEvent->EventContext + sdOffset);
      status = IoEvent->DokanInstance->DokanOperations->SetFileSecurity(
          fileName->Buffer,
          &IoEvent->EventContext->Operation.SetSecurity.SecurityInformation,
          securityDescriptor, sdLength, &IoEvent->DokanFileInfo);
    }
  }

  IoEvent->EventResult->Status = status;
  IoEvent->EventResult->BufferLength = 0;

  DokanFilenameStringRelease(fileName);
  EventCompletion(IoEvent);
}
