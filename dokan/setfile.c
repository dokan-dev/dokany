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

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "dokani.h"
#include "fileinfo.h"

#define DOKAN_VALID_FILE_DISPOSITION_EX_FLAGS                                  \
  (FILE_DISPOSITION_DELETE | FILE_DISPOSITION_POSIX_SEMANTICS |                \
   FILE_DISPOSITION_FORCE_IMAGE_SECTION_CHECK | FILE_DISPOSITION_ON_CLOSE |    \
   FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE)

#define DOKAN_VALID_FILE_RENAME_EX_FLAGS                         \
  (FILE_RENAME_REPLACE_IF_EXISTS | FILE_RENAME_POSIX_SEMANTICS | \
   FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE |                  \
   FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE |            \
   FILE_RENAME_NO_INCREASE_AVAILABLE_SPACE |                     \
   FILE_RENAME_NO_DECREASE_AVAILABLE_SPACE |                     \
   FILE_RENAME_IGNORE_READONLY_ATTRIBUTE |                       \
   FILE_RENAME_FORCE_RESIZE_TARGET_SR | FILE_RENAME_FORCE_RESIZE_SOURCE_SR)

C_ASSERT(DOKAN_VALID_FILE_RENAME_EX_FLAGS == 0x000001FFUL);

static BOOL DokanValidateAllocationResult(
    _In_ const DOKAN_MUTATION_RESULT *Result) {
  if (Result->StructSize != (ULONG)sizeof(*Result) ||
      (Result->Flags & ~DOKAN_MUTATION_RESULT_HAS_SIZES) != 0u ||
      Result->Outcome != 0u || Result->NotifyFilter != 0u) {
    return FALSE;
  }
  if ((Result->Flags & DOKAN_MUTATION_RESULT_HAS_SIZES) != 0u) {
    return Result->EndOfFile.QuadPart >= 0 &&
           Result->AllocationSize.QuadPart >= 0;
  }
  return Result->EndOfFile.QuadPart == 0 &&
         Result->AllocationSize.QuadPart == 0;
}

static NTSTATUS DokanSetAllocationInformation(PEVENT_CONTEXT EventContext,
                                              LPCWSTR FileName,
                                              PDOKAN_FILE_INFO FileInfo,
                                              PDOKAN_OPERATIONS DokanOperations,
                                              PEVENT_INFORMATION EventResult) {
  PFILE_ALLOCATION_INFORMATION allocInfo = (PFILE_ALLOCATION_INFORMATION)(
      (PCHAR)EventContext + EventContext->Operation.SetFile.BufferOffset);

  if (FileInfo->IsDirectory) {
    return STATUS_INVALID_PARAMETER;
  }

  // A file's allocation size and end-of-file position are independent of each
  // other, except that end-of-file must remain <= the effective allocation
  // size; backends may round AllocSize up to their allocation unit and report
  // the effective pair via DOKAN_MUTATION_RESULT_HAS_SIZES.
  if (!DokanOperations->SetAllocationSize) {
    return STATUS_NOT_IMPLEMENTED;
  }

  DOKAN_MUTATION_RESULT result;
  RtlZeroMemory(&result, sizeof(result));
  result.StructSize = (ULONG)sizeof(result);
  NTSTATUS status = DokanOperations->SetAllocationSize(
      FileName, allocInfo->AllocationSize.QuadPart, &result, FileInfo);
  // Reject STATUS_PENDING (reserved for future async completion, #1386) and any
  // other non-zero NT_SUCCESS status so unvalidated replies cannot reach the
  // kernel's NT_SUCCESS completion path.
  if (NT_SUCCESS(status) && status != STATUS_SUCCESS) {
    return STATUS_INVALID_PARAMETER;
  }
  if (status != STATUS_SUCCESS) {
    return status;
  }
  if (!DokanValidateAllocationResult(&result)) {
    return STATUS_INVALID_PARAMETER;
  }
  if ((result.Flags & DOKAN_MUTATION_RESULT_HAS_SIZES) != 0u) {
    EventResult->Operation.SetFile.Flags = DOKAN_SETFILE_REPLY_HAS_SIZES;
    EventResult->Operation.SetFile.EndOfFile = result.EndOfFile;
    EventResult->Operation.SetFile.AllocationSize = result.AllocationSize;
  }
  return STATUS_SUCCESS;
}

NTSTATUS
DokanSetBasicInformation(PEVENT_CONTEXT EventContext, LPCWSTR FileName,
                         PDOKAN_FILE_INFO FileInfo,
                         PDOKAN_OPERATIONS DokanOperations) {
  PFILE_BASIC_INFORMATION basicInfo = (PFILE_BASIC_INFORMATION)(
      (PCHAR)EventContext + EventContext->Operation.SetFile.BufferOffset);

  if (basicInfo->CreationTime.QuadPart < -2 ||
      basicInfo->LastAccessTime.QuadPart < -2 ||
      basicInfo->LastWriteTime.QuadPart < -2 ||
      basicInfo->ChangeTime.QuadPart < -2) {
    return STATUS_INVALID_PARAMETER;
  }

  if (FileInfo->IsDirectory &&
      (basicInfo->FileAttributes & FILE_ATTRIBUTE_TEMPORARY) != 0) {
    return STATUS_INVALID_PARAMETER;
  }

  if (!DokanOperations->SetFileBasicInformation) {
    return STATUS_NOT_IMPLEMENTED;
  }

  // Copy field by field: DOKAN_BASIC_INFORMATION places StructSize at offset 0
  // and FileAttributes at offset 4, unlike WDK FILE_BASIC_INFORMATION.
  DOKAN_BASIC_INFORMATION dokanBasicInfo;
  ZeroMemory(&dokanBasicInfo, sizeof(dokanBasicInfo));
  dokanBasicInfo.StructSize = (ULONG)sizeof(dokanBasicInfo);
  dokanBasicInfo.FileAttributes = basicInfo->FileAttributes;
  dokanBasicInfo.CreationTime = basicInfo->CreationTime;
  dokanBasicInfo.LastAccessTime = basicInfo->LastAccessTime;
  dokanBasicInfo.LastWriteTime = basicInfo->LastWriteTime;
  dokanBasicInfo.ChangeTime = basicInfo->ChangeTime;

  return DokanOperations->SetFileBasicInformation(FileName, &dokanBasicInfo,
                                                  FileInfo);
}

NTSTATUS
DokanSetDispositionInformation(PEVENT_CONTEXT EventContext, LPCWSTR FileName,
                               PDOKAN_FILE_INFO FileInfo,
                               PDOKAN_OPERATIONS DokanOperations) {
  ULONG dispositionFlags = 0;
  BOOLEAN DeleteFileFlag = FALSE;
  NTSTATUS result;

  switch (EventContext->Operation.SetFile.FileInformationClass) {
  case FileDispositionInformation: {
    PFILE_DISPOSITION_INFORMATION dispositionInfo =
        (PFILE_DISPOSITION_INFORMATION)(
            (PCHAR)EventContext + EventContext->Operation.SetFile.BufferOffset);
    dispositionFlags = dispositionInfo->DeleteFile
                           ? FILE_DISPOSITION_DELETE
                           : FILE_DISPOSITION_DO_NOT_DELETE;
  } break;
  case FileDispositionInformationEx: {
    PFILE_DISPOSITION_INFORMATION_EX dispositionexInfo =
        (PFILE_DISPOSITION_INFORMATION_EX)(
            (PCHAR)EventContext + EventContext->Operation.SetFile.BufferOffset);
    dispositionFlags = dispositionexInfo->Flags;
    if ((dispositionFlags & ~(ULONG)DOKAN_VALID_FILE_DISPOSITION_EX_FLAGS) !=
        0) {
      return STATUS_NOT_SUPPORTED;
    }
  } break;
  default:
    return STATUS_INVALID_PARAMETER;
  }

  DeleteFileFlag = (dispositionFlags & FILE_DISPOSITION_DELETE) ? TRUE : FALSE;

  if (!DokanOperations->SetFileDisposition) {
    return STATUS_NOT_IMPLEMENTED;
  }

  if (DokanOperations->GetFileInformation && DeleteFileFlag &&
      (dispositionFlags & FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE) == 0) {
    DOKAN_FILE_INFORMATION dokanFileInfo;
    DOKAN_FILE_INFO nestedFileInfo = *FileInfo;
    ZeroMemory(&dokanFileInfo, sizeof(DOKAN_FILE_INFORMATION));
    dokanFileInfo.StructSize = (ULONG)sizeof(DOKAN_FILE_INFORMATION);
    nestedFileInfo.Flags |= DOKAN_FILE_INFO_FLAG_NESTED;
    result = DokanOperations->GetFileInformation(FileName, &dokanFileInfo,
                                                 &nestedFileInfo);

    if (result == STATUS_SUCCESS &&
        !DokanValidateFileInformation(&dokanFileInfo)) {
      return STATUS_INVALID_PARAMETER;
    }
    if (result == STATUS_SUCCESS &&
        (dokanFileInfo.FileAttributes & FILE_ATTRIBUTE_READONLY) != 0) {
      return STATUS_CANNOT_DELETE;
    }
  }

  FileInfo->DeletePending = DeleteFileFlag;
  return DokanOperations->SetFileDisposition(FileName, dispositionFlags,
                                             FileInfo);
}

NTSTATUS
DokanSetEndOfFileInformation(PEVENT_CONTEXT EventContext, LPCWSTR FileName,
                             PDOKAN_FILE_INFO FileInfo,
                             PDOKAN_OPERATIONS DokanOperations) {
  PFILE_END_OF_FILE_INFORMATION endInfo = (PFILE_END_OF_FILE_INFORMATION)(
      (PCHAR)EventContext + EventContext->Operation.SetFile.BufferOffset);

  if (FileInfo->IsDirectory) {
    return STATUS_INVALID_PARAMETER;
  }

  if (!DokanOperations->SetEndOfFile) {
    return STATUS_NOT_IMPLEMENTED;
  }

  return DokanOperations->SetEndOfFile(FileName, endInfo->EndOfFile.QuadPart,
                                       FileInfo);
}

NTSTATUS
DokanSetRenameInformation(PEVENT_CONTEXT EventContext, LPCWSTR FileName,
                          PDOKAN_FILE_INFO FileInfo,
                          PDOKAN_OPERATIONS DokanOperations,
                          PWCHAR *OutNewFileName) {
  PDOKAN_RENAME_INFORMATION renameInfo = (PDOKAN_RENAME_INFORMATION)(
      (PCHAR)EventContext + EventContext->Operation.SetFile.BufferOffset);
  NTSTATUS status = STATUS_NOT_IMPLEMENTED;
  PWCHAR newFileName = NULL;

  *OutNewFileName = NULL;

  // Defense-in-depth mirror of DokanCoreValidateRenameExFlags in dokan3.sys.
  // Do not gate the storage-reserve resize bits (0x1B0) on caller
  // SeManageVolumePrivilege here: NTFS accepts them outside storage-reserve
  // areas without it, and DokanOpenInfo->HasManageVolumePrivilege is only
  // captured for non-directory write opens when SetValidDataLength is set.
  ULONG renameFlags = 0;
  if (EventContext->Operation.SetFile.FileInformationClass ==
      FileRenameInformationEx) {
    renameFlags = renameInfo->Flags;
    if ((renameFlags & ~(ULONG)DOKAN_VALID_FILE_RENAME_EX_FLAGS) != 0) {
      return STATUS_NOT_SUPPORTED;
    }
  } else {
    renameFlags =
        renameInfo->ReplaceIfExists ? FILE_RENAME_REPLACE_IF_EXISTS : 0;
  }

  if (DokanIsVolumeRootPath(FileName)) {
    return STATUS_ACCESS_DENIED;
  }

  if (!DokanOperations->MoveFile) {
    return STATUS_NOT_IMPLEMENTED;
  }

  if ((size_t)renameInfo->FileNameLength > SIZE_MAX - sizeof(WCHAR)) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  newFileName =
      (PWCHAR)malloc((size_t)renameInfo->FileNameLength + sizeof(WCHAR));
  if (newFileName == NULL)
    return STATUS_INSUFFICIENT_RESOURCES;
  RtlCopyMemory(newFileName, renameInfo->FileName, renameInfo->FileNameLength);
  newFileName[renameInfo->FileNameLength / sizeof(WCHAR)] = L'\0';

  status =
      DokanOperations->MoveFile(FileName, newFileName, renameFlags, FileInfo);
  if (status == STATUS_SUCCESS) {
    *OutNewFileName = newFileName;
  } else {
    free(newFileName);
  }
  return status;
}

NTSTATUS
DokanSetValidDataLengthInformation(PDOKAN_IO_EVENT IoEvent, LPCWSTR FileName) {
  PEVENT_CONTEXT eventContext = IoEvent->EventContext;
  PDOKAN_FILE_INFO fileInfo = &IoEvent->DokanFileInfo;
  PDOKAN_OPERATIONS dokanOperations = IoEvent->DokanInstance->DokanOperations;
  PFILE_VALID_DATA_LENGTH_INFORMATION validInfo =
      (PFILE_VALID_DATA_LENGTH_INFORMATION)((PCHAR)eventContext +
                                            eventContext->Operation.SetFile
                                                .BufferOffset);

  if (fileInfo->IsDirectory || validInfo->ValidDataLength.QuadPart < 0) {
    return STATUS_INVALID_PARAMETER;
  }

  if (!dokanOperations->SetValidDataLength) {
    return STATUS_NOT_IMPLEMENTED;
  }

  if (!IoEvent->DokanOpenInfo ||
      !IoEvent->DokanOpenInfo->HasManageVolumePrivilege) {
    return STATUS_PRIVILEGE_NOT_HELD;
  }

  return dokanOperations->SetValidDataLength(
      FileName, validInfo->ValidDataLength.QuadPart, fileInfo);
}

static BOOL ValidateSetFilePayload(_In_ const EVENT_CONTEXT *EventContext) {
  const ULONG infoClass = EventContext->Operation.SetFile.FileInformationClass;
  const ULONG bufOffset = EventContext->Operation.SetFile.BufferOffset;
  const ULONG bufLength = EventContext->Operation.SetFile.BufferLength;
  ULONG minLength = 0u;
  ULONG alignment = 1u;

  switch (infoClass) {
    case FileAllocationInformation:
      minLength = (ULONG)sizeof(FILE_ALLOCATION_INFORMATION);
      alignment = (ULONG) _Alignof(FILE_ALLOCATION_INFORMATION);
      break;
    case FileBasicInformation:
      minLength = (ULONG)sizeof(FILE_BASIC_INFORMATION);
      alignment = (ULONG) _Alignof(FILE_BASIC_INFORMATION);
      break;
    case FileDispositionInformation:
      minLength = (ULONG)sizeof(FILE_DISPOSITION_INFORMATION);
      alignment = (ULONG) _Alignof(FILE_DISPOSITION_INFORMATION);
      break;
    case FileDispositionInformationEx:
      minLength = (ULONG)sizeof(FILE_DISPOSITION_INFORMATION_EX);
      alignment = (ULONG) _Alignof(FILE_DISPOSITION_INFORMATION_EX);
      break;
    case FileEndOfFileInformation:
      minLength = (ULONG)sizeof(FILE_END_OF_FILE_INFORMATION);
      alignment = (ULONG) _Alignof(FILE_END_OF_FILE_INFORMATION);
      break;
    case FileRenameInformation:
    case FileRenameInformationEx:
      minLength = (ULONG)FIELD_OFFSET(DOKAN_RENAME_INFORMATION, FileName);
      alignment = (ULONG) _Alignof(DOKAN_RENAME_INFORMATION);
      break;
    case FileValidDataLengthInformation:
      minLength = (ULONG)sizeof(FILE_VALID_DATA_LENGTH_INFORMATION);
      alignment = (ULONG) _Alignof(FILE_VALID_DATA_LENGTH_INFORMATION);
      break;
    default:
      break;
  }

  const VOID *payload = NULL;
  if (!DokanResolveEventContextSlice(EventContext, bufOffset, bufLength,
                                     alignment, &payload) ||
      bufLength < minLength) {
    return FALSE;
  }
  if (infoClass == FileRenameInformation ||
      infoClass == FileRenameInformationEx) {
    if (payload == NULL) {
      return FALSE;
    }
    ULONG renameNameLen = 0u;
    RtlCopyMemory(&renameNameLen,
                  (const UCHAR *)payload +
                      offsetof(DOKAN_RENAME_INFORMATION, FileNameLength),
                  sizeof(renameNameLen));
    if ((renameNameLen & 1u) != 0u || renameNameLen > bufLength - minLength) {
      return FALSE;
    }
  }
  return TRUE;
}

VOID DispatchSetInformation(PDOKAN_IO_EVENT IoEvent) {
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  ULONG fileInformationClass =
      IoEvent->EventContext->Operation.SetFile.FileInformationClass;

  PDOKAN_SHARED_FILENAME fileName = DokanAcquireEventFileNameOrFail(IoEvent);
  if (fileName == NULL) {
    return;
  }

  if (!ValidateSetFilePayload(IoEvent->EventContext)) {
    DokanFilenameStringRelease(fileName);
    DokanCompleteDispatchError(IoEvent, STATUS_INVALID_PARAMETER);
    return;
  }

  if (!DokanPrepareDispatchResult(IoEvent, 0,
                                  /*UseExtraMemoryPool=*/FALSE,
                                  /*ClearNonPoolBuffer=*/TRUE, fileName)) {
    return;
  }

  PWCHAR renamedFileName = NULL;

  DbgPrint(
      "###SetFileInfo file handle = 0x%p, eventID = %04d, FileInformationClass "
      "= %d, event Info = 0x%p\n",
      IoEvent->DokanOpenInfo,
      IoEvent->DokanOpenInfo != NULL ? IoEvent->DokanOpenInfo->EventId : -1,
      fileInformationClass, IoEvent);

  switch (fileInformationClass) {
  case FileAllocationInformation:
    status = DokanSetAllocationInformation(
        IoEvent->EventContext, fileName->Buffer, &IoEvent->DokanFileInfo,
        IoEvent->DokanInstance->DokanOperations, IoEvent->EventResult);
    break;

  case FileBasicInformation:
    status = DokanSetBasicInformation(IoEvent->EventContext, fileName->Buffer,
                                      &IoEvent->DokanFileInfo,
                                      IoEvent->DokanInstance->DokanOperations);
    break;

  case FileDispositionInformation:
  case FileDispositionInformationEx:
    status = DokanSetDispositionInformation(
        IoEvent->EventContext, fileName->Buffer, &IoEvent->DokanFileInfo,
        IoEvent->DokanInstance->DokanOperations);
    break;

  case FileEndOfFileInformation:
    status = DokanSetEndOfFileInformation(
        IoEvent->EventContext, fileName->Buffer, &IoEvent->DokanFileInfo,
        IoEvent->DokanInstance->DokanOperations);
    break;

  case FilePositionInformation:
    // this case is dealt with by the driver
    status = STATUS_NOT_IMPLEMENTED;
    break;

  case FileRenameInformation:
  case FileRenameInformationEx:
    status = DokanSetRenameInformation(
        IoEvent->EventContext, fileName->Buffer, &IoEvent->DokanFileInfo,
        IoEvent->DokanInstance->DokanOperations, &renamedFileName);
    break;

  case FileValidDataLengthInformation:
    status = DokanSetValidDataLengthInformation(IoEvent, fileName->Buffer);
    break;
  default:
    DbgPrint("  unknown FileInformationClass %d\n", fileInformationClass);
    break;
  }

  IoEvent->EventResult->BufferLength = 0;
  IoEvent->EventResult->Status = status;

  if (status == STATUS_SUCCESS &&
      (fileInformationClass == FileRenameInformation ||
       fileInformationClass == FileRenameInformationEx) &&
      renamedFileName != NULL && IoEvent->DokanOpenInfo != NULL &&
      !DokanFilenameTableRename(&IoEvent->DokanInstance->FileNameTable,
                                IoEvent->DokanOpenInfo->NameSlot,
                                renamedFileName)) {
    DokanLogPrintA(
        DOKAN_LOG_LEVEL_WARNING,
        "Dokan Warning: Failed to update cached filename after rename.\n");
  }

  DbgPrint("\tDispatchSetInformation result =  %lx\n", status);

  free(renamedFileName);
  DokanFilenameStringRelease(fileName);
  EventCompletion(IoEvent);
}
