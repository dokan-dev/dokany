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
#include "fileinfo.h"

NTSTATUS DOKAN_CALLBACK DokanGetDiskFreeSpace(PULONGLONG FreeBytesAvailable,
                                              PULONGLONG TotalNumberOfBytes,
                                              PULONGLONG TotalNumberOfFreeBytes,
                                              PDOKAN_FILE_INFO DokanFileInfo) {
  UNREFERENCED_PARAMETER(DokanFileInfo);

  *FreeBytesAvailable = 512 * 1024 * 1024;
  *TotalNumberOfBytes = 1024 * 1024 * 1024;
  *TotalNumberOfFreeBytes = 512 * 1024 * 1024;

  return STATUS_SUCCESS;
}

NTSTATUS DOKAN_CALLBACK DokanGetDefaultVolumeInformation(
    LPWSTR VolumeNameBuffer, DWORD VolumeNameSize, LPDWORD VolumeSerialNumber,
    LPDWORD MaximumComponentLength, LPDWORD FileSystemFlags,
    LPWSTR FileSystemNameBuffer, DWORD FileSystemNameSize,
    PDOKAN_FILE_INFO DokanFileInfo) {
  UNREFERENCED_PARAMETER(DokanFileInfo);

  wcscpy_s(VolumeNameBuffer, VolumeNameSize, L"DOKAN");
  *VolumeSerialNumber = 0x19831116;
  *MaximumComponentLength = 256;
  *FileSystemFlags = FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES |
                     FILE_SUPPORTS_REMOTE_STORAGE | FILE_UNICODE_ON_DISK;

  wcscpy_s(FileSystemNameBuffer, FileSystemNameSize, L"NTFS");

  return STATUS_SUCCESS;
}

VOID DokanCacheVolumeSerialNumber(PDOKAN_INSTANCE DokanInstance,
                                  ULONG VolumeSerialNumber) {
  if (DokanInstance == NULL) {
    return;
  }
  InterlockedExchange(&DokanInstance->CachedVolumeSerialNumber,
                      (LONG)VolumeSerialNumber);
  InterlockedExchange(&DokanInstance->VolumeSerialCached, 1);
}

NTSTATUS DokanGetVolumeInformation(
    PDOKAN_INSTANCE DokanInstance, PDOKAN_OPERATIONS DokanOperations,
    LPWSTR VolumeNameBuffer, DWORD VolumeNameSize, LPDWORD VolumeSerialNumber,
    LPDWORD MaximumComponentLength, LPDWORD FileSystemFlags,
    LPWSTR FileSystemNameBuffer, DWORD FileSystemNameSize,
    PDOKAN_FILE_INFO DokanFileInfo) {
  NTSTATUS status = STATUS_NOT_IMPLEMENTED;

  RtlZeroMemory(VolumeNameBuffer, VolumeNameSize * sizeof(WCHAR));
  RtlZeroMemory(FileSystemNameBuffer, FileSystemNameSize * sizeof(WCHAR));

  if (DokanOperations->GetVolumeInformation) {
    status = DokanOperations->GetVolumeInformation(
        VolumeNameBuffer, VolumeNameSize, VolumeSerialNumber,
        MaximumComponentLength, FileSystemFlags, FileSystemNameBuffer,
        FileSystemNameSize, DokanFileInfo);
  }

  if (status == STATUS_NOT_IMPLEMENTED) {
    status = DokanGetDefaultVolumeInformation(
        VolumeNameBuffer, VolumeNameSize, VolumeSerialNumber,
        MaximumComponentLength, FileSystemFlags, FileSystemNameBuffer,
        FileSystemNameSize, DokanFileInfo);
  }

  if (status == STATUS_SUCCESS && DokanInstance != NULL &&
      VolumeSerialNumber != NULL) {
    DokanCacheVolumeSerialNumber(DokanInstance, *VolumeSerialNumber);
  }

  return status;
}

NTSTATUS DokanGetCachedVolumeSerialNumber(PDOKAN_IO_EVENT IoEvent,
                                          PULONG VolumeSerialNumber) {
  if (VolumeSerialNumber == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  *VolumeSerialNumber = 0;
  if (IoEvent == NULL || IoEvent->DokanInstance == NULL ||
      IoEvent->DokanInstance->DokanOperations == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  PDOKAN_INSTANCE dokanInstance = IoEvent->DokanInstance;
  if (InterlockedCompareExchange(&dokanInstance->VolumeSerialCached, 0, 0) !=
      0) {
    *VolumeSerialNumber = (ULONG)InterlockedCompareExchange(
        &dokanInstance->CachedVolumeSerialNumber, 0, 0);
    return STATUS_SUCCESS;
  }

  WCHAR volumeName[MAX_PATH];
  DWORD volumeSerial = 0;
  DWORD maxComLength = 0;
  DWORD fsFlags = 0;
  WCHAR fsName[MAX_PATH];
  DOKAN_FILE_INFO localFileInfo;
  RtlZeroMemory(&localFileInfo, sizeof(localFileInfo));
  localFileInfo.StructSize = sizeof(localFileInfo);
  localFileInfo.Flags = DOKAN_FILE_INFO_FLAG_NESTED;
  localFileInfo.DokanContext = IoEvent->DokanFileInfo.DokanContext;
  localFileInfo.ProcessId = IoEvent->DokanFileInfo.ProcessId;
  localFileInfo.DokanOptions = dokanInstance->DokanOptions;

  NTSTATUS status = DokanGetVolumeInformation(
      dokanInstance, dokanInstance->DokanOperations, volumeName,
      (DWORD)ARRAYSIZE(volumeName), &volumeSerial, &maxComLength, &fsFlags,
      fsName, (DWORD)ARRAYSIZE(fsName), &localFileInfo);
  if (status != STATUS_SUCCESS) {
    return status;
  }

  *VolumeSerialNumber = volumeSerial;
  return STATUS_SUCCESS;
}

NTSTATUS
DokanFsVolumeInformation(PEVENT_INFORMATION EventInfo,
                         PEVENT_CONTEXT EventContext, PDOKAN_FILE_INFO FileInfo,
                         PDOKAN_INSTANCE DokanInstance) {
  WCHAR volumeName[MAX_PATH];
  DWORD volumeSerial = 0;
  DWORD maxComLength = 0;
  DWORD fsFlags = 0;
  WCHAR fsName[MAX_PATH];
  ULONG remainingLength;
  ULONG labelBytes;
  ULONG bytesToCopy;
  NTSTATUS status = STATUS_NOT_IMPLEMENTED;
  NTSTATUS replyStatus = STATUS_SUCCESS;

  PUCHAR payload = (PUCHAR)EventInfo + FIELD_OFFSET(EVENT_INFORMATION, Buffer);
  PFILE_FS_VOLUME_INFORMATION volumeInfo = (PFILE_FS_VOLUME_INFORMATION)payload;

  remainingLength = EventContext->Operation.Volume.BufferLength;

  if (remainingLength < sizeof(FILE_FS_VOLUME_INFORMATION)) {
    EventInfo->BufferLength = 0;
    return STATUS_BUFFER_OVERFLOW;
  }

  status = DokanGetVolumeInformation(
      DokanInstance, DokanInstance->DokanOperations,
      volumeName,                         // VolumeNameBuffer
      sizeof(volumeName) / sizeof(WCHAR), // VolumeNameSize
      &volumeSerial,                      // VolumeSerialNumber
      &maxComLength,                      // MaximumComponentLength
      &fsFlags,                           // FileSystemFlags
      fsName,                             // FileSystemNameBuffer
      sizeof(fsName) / sizeof(WCHAR),     // FileSystemNameSize
      FileInfo);

  volumeInfo->VolumeCreationTime.QuadPart = 0;
  volumeInfo->VolumeSerialNumber = volumeSerial;
  volumeInfo->SupportsObjects = FALSE;

  const ULONG headerSize =
      (ULONG)FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel[0]);
  remainingLength -= headerSize;

  // NTFS reports the full untruncated VolumeLabelLength on
  // STATUS_BUFFER_OVERFLOW and copies all remaining bytes, including an odd
  // trailing byte of a split UTF-16LE code unit.
  labelBytes =
      (ULONG)(wcsnlen(volumeName, ARRAYSIZE(volumeName)) * sizeof(WCHAR));
  bytesToCopy = labelBytes;
  if (remainingLength < bytesToCopy) {
    bytesToCopy = remainingLength;
    replyStatus = STATUS_BUFFER_OVERFLOW;
  }

  volumeInfo->VolumeLabelLength = labelBytes;
  if (bytesToCopy > 0) {
    RtlCopyMemory(payload + headerSize, volumeName, bytesToCopy);
  }

  EventInfo->BufferLength = headerSize + bytesToCopy;

  return replyStatus;
}

NTSTATUS
DokanFsSizeInformation(PEVENT_INFORMATION EventInfo,
                       PEVENT_CONTEXT EventContext, PDOKAN_FILE_INFO FileInfo,
                       PDOKAN_OPERATIONS DokanOperations) {
  ULONGLONG freeBytesAvailable = 0;
  ULONGLONG totalBytes = 0;
  ULONGLONG freeBytes = 0;
  NTSTATUS status = STATUS_NOT_IMPLEMENTED;

  ULONG allocationUnitSize = FileInfo->DokanOptions->AllocationUnitSize;
  ULONG sectorSize = FileInfo->DokanOptions->SectorSize;

  PFILE_FS_SIZE_INFORMATION sizeInfo =
      (PFILE_FS_SIZE_INFORMATION)EventInfo->Buffer;

  if (EventContext->Operation.Volume.BufferLength <
      sizeof(FILE_FS_SIZE_INFORMATION)) {
    EventInfo->BufferLength = 0;
    return STATUS_BUFFER_OVERFLOW;
  }

  if (DokanOperations->GetDiskFreeSpace) {
    status = DokanOperations->GetDiskFreeSpace(
        &freeBytesAvailable, // FreeBytesAvailable
        &totalBytes,         // TotalNumberOfBytes
        &freeBytes,          // TotalNumberOfFreeBytes
        FileInfo);
  }

  if (status == STATUS_NOT_IMPLEMENTED) {
    status = DokanGetDiskFreeSpace(&freeBytesAvailable, // FreeBytesAvailable
                                   &totalBytes,         // TotalNumberOfBytes
                                   &freeBytes, // TotalNumberOfFreeBytes
                                   FileInfo);
  }

  if (status != STATUS_SUCCESS) {
    return status;
  }

  sizeInfo->TotalAllocationUnits.QuadPart =
      totalBytes / allocationUnitSize;
  sizeInfo->AvailableAllocationUnits.QuadPart =
      freeBytesAvailable / allocationUnitSize;
  sizeInfo->SectorsPerAllocationUnit =
	  allocationUnitSize / sectorSize;
  sizeInfo->BytesPerSector = sectorSize;

  EventInfo->BufferLength = sizeof(FILE_FS_SIZE_INFORMATION);

  return STATUS_SUCCESS;
}

NTSTATUS
DokanFsAttributeInformation(PEVENT_INFORMATION EventInfo,
                            PEVENT_CONTEXT EventContext,
                            PDOKAN_FILE_INFO FileInfo,
                            PDOKAN_INSTANCE DokanInstance) {
  WCHAR volumeName[MAX_PATH];
  DWORD volumeSerial = 0;
  DWORD maxComLength = 0;
  DWORD fsFlags = 0;
  WCHAR fsName[MAX_PATH];
  ULONG remainingLength;
  ULONG bytesToCopy;
  NTSTATUS status = STATUS_NOT_IMPLEMENTED;

  PUCHAR payload = (PUCHAR)EventInfo + FIELD_OFFSET(EVENT_INFORMATION, Buffer);
  PFILE_FS_ATTRIBUTE_INFORMATION attrInfo =
      (PFILE_FS_ATTRIBUTE_INFORMATION)payload;

  remainingLength = EventContext->Operation.Volume.BufferLength;

  if (remainingLength < sizeof(FILE_FS_ATTRIBUTE_INFORMATION)) {
    EventInfo->BufferLength = 0;
    return STATUS_BUFFER_OVERFLOW;
  }

  status = DokanGetVolumeInformation(
      DokanInstance, DokanInstance->DokanOperations,
      volumeName,                         // VolumeNameBuffer
      sizeof(volumeName) / sizeof(WCHAR), // VolumeNameSize
      &volumeSerial,                      // VolumeSerialNumber
      &maxComLength,                      // MaximumComponentLength
      &fsFlags,                           // FileSystemFlags
      fsName,                             // FileSystemNameBuffer
      sizeof(fsName) / sizeof(WCHAR),     // FileSystemNameSize
      FileInfo);

  if (status != STATUS_SUCCESS) {
    return status;
  }

  attrInfo->FileSystemAttributes = fsFlags;
  attrInfo->MaximumComponentNameLength = maxComLength;

  const ULONG headerSize =
      (ULONG)FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName[0]);
  remainingLength -= headerSize;

  // NTFS copies all remaining bytes (including an odd trailing byte of a split
  // UTF-16LE code unit) and reports the copied byte count in
  // FileSystemNameLength on STATUS_BUFFER_OVERFLOW.
  bytesToCopy = (ULONG)(wcsnlen(fsName, ARRAYSIZE(fsName)) * sizeof(WCHAR));
  if (remainingLength < bytesToCopy) {
    bytesToCopy = remainingLength;
    status = STATUS_BUFFER_OVERFLOW;
  }

  attrInfo->FileSystemNameLength = bytesToCopy;
  if (bytesToCopy > 0) {
    RtlCopyMemory(payload + headerSize, fsName, bytesToCopy);
  }

  EventInfo->BufferLength = headerSize + bytesToCopy;

  return status;
}

NTSTATUS
DokanFsFullSizeInformation(PEVENT_INFORMATION EventInfo,
                           PEVENT_CONTEXT EventContext,
                           PDOKAN_FILE_INFO FileInfo,
                           PDOKAN_OPERATIONS DokanOperations) {
  ULONGLONG freeBytesAvailable = 0;
  ULONGLONG totalBytes = 0;
  ULONGLONG freeBytes = 0;
  NTSTATUS status = STATUS_NOT_IMPLEMENTED;

  ULONG allocationUnitSize = FileInfo->DokanOptions->AllocationUnitSize;
  ULONG sectorSize = FileInfo->DokanOptions->SectorSize;

  PFILE_FS_FULL_SIZE_INFORMATION sizeInfo =
      (PFILE_FS_FULL_SIZE_INFORMATION)EventInfo->Buffer;

  if (EventContext->Operation.Volume.BufferLength <
      sizeof(FILE_FS_FULL_SIZE_INFORMATION)) {
    EventInfo->BufferLength = 0;
    return STATUS_BUFFER_OVERFLOW;
  }

  if (DokanOperations->GetDiskFreeSpace) {
    status = DokanOperations->GetDiskFreeSpace(
        &freeBytesAvailable, // FreeBytesAvailable
        &totalBytes,         // TotalNumberOfBytes
        &freeBytes,          // TotalNumberOfFreeBytes
        FileInfo);
  }

  if (status == STATUS_NOT_IMPLEMENTED) {
    status = DokanGetDiskFreeSpace(&freeBytesAvailable, // FreeBytesAvailable
                                   &totalBytes,         // TotalNumberOfBytes
                                   &freeBytes, // TotalNumberOfFreeBytes
                                   FileInfo);
  }

  if (status != STATUS_SUCCESS) {
    return status;
  }

  sizeInfo->TotalAllocationUnits.QuadPart =
      totalBytes / allocationUnitSize;
  sizeInfo->ActualAvailableAllocationUnits.QuadPart =
      freeBytes / allocationUnitSize;
  sizeInfo->CallerAvailableAllocationUnits.QuadPart =
      freeBytesAvailable / allocationUnitSize;
  sizeInfo->SectorsPerAllocationUnit =
	  allocationUnitSize / sectorSize;
  sizeInfo->BytesPerSector = sectorSize;

  EventInfo->BufferLength = sizeof(FILE_FS_FULL_SIZE_INFORMATION);

  return STATUS_SUCCESS;
}

VOID DispatchQueryVolumeInformation(PDOKAN_IO_EVENT IoEvent) {
  if (!DokanPrepareDispatchResult(
          IoEvent, IoEvent->EventContext->Operation.Volume.BufferLength,
          /*UseExtraMemoryPool=*/FALSE, /*ClearNonPoolBuffer=*/TRUE, NULL)) {
    return;
  }

  DbgPrint("###QueryVolumeInfo file handle = 0x%p, eventID = %04d, event Info "
           "= 0x%p\n",
           IoEvent->DokanOpenInfo,
           IoEvent->DokanOpenInfo != NULL ? IoEvent->DokanOpenInfo->EventId
                                          : -1,
           IoEvent);

  IoEvent->EventResult->Status = STATUS_INVALID_PARAMETER;

  switch (IoEvent->EventContext->Operation.Volume.FsInformationClass) {
  case FileFsVolumeInformation:
    IoEvent->EventResult->Status = DokanFsVolumeInformation(
        IoEvent->EventResult, IoEvent->EventContext, &IoEvent->DokanFileInfo,
        IoEvent->DokanInstance);
    break;
  case FileFsSizeInformation:
    IoEvent->EventResult->Status = DokanFsSizeInformation(
        IoEvent->EventResult, IoEvent->EventContext, &IoEvent->DokanFileInfo,
                               IoEvent->DokanInstance->DokanOperations);
    break;
  case FileFsAttributeInformation:
    IoEvent->EventResult->Status = DokanFsAttributeInformation(
        IoEvent->EventResult, IoEvent->EventContext, &IoEvent->DokanFileInfo,
        IoEvent->DokanInstance);
    break;
  case FileFsFullSizeInformation:
    IoEvent->EventResult->Status = DokanFsFullSizeInformation(
        IoEvent->EventResult, IoEvent->EventContext, &IoEvent->DokanFileInfo,
        IoEvent->DokanInstance->DokanOperations);
    break;
  default:
    DbgPrint("error unknown volume info %d\n",
             IoEvent->EventContext->Operation.Volume.FsInformationClass);
  }

  EventCompletion(IoEvent);
}
