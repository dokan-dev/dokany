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

#include <stddef.h>

// InterlockedExchange64 / InterlockedCompareExchange64 require 8-byte alignment
// on all architectures (including Win32, where NewDokanInstance uses malloc).
C_ASSERT((offsetof(DOKAN_INSTANCE, CachedVolumeSerialNumber) % 8u) == 0u);
C_ASSERT(MEMORY_ALLOCATION_ALIGNMENT >= 8u);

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

static VOID DokanInitVolumeInformation(
    _Out_ PDOKAN_VOLUME_INFORMATION VolumeInfo,
    _Out_writes_opt_(VolumeNameSize) WCHAR *VolumeNameBuffer,
    _In_ ULONG VolumeNameSize,
    _Out_writes_opt_(FileSystemNameSize) WCHAR *FileSystemNameBuffer,
    _In_ ULONG FileSystemNameSize) {
  if (VolumeNameBuffer != NULL && VolumeNameSize > 0u) {
    RtlZeroMemory(VolumeNameBuffer, (size_t)VolumeNameSize * sizeof(WCHAR));
  }
  if (FileSystemNameBuffer != NULL && FileSystemNameSize > 0u) {
    RtlZeroMemory(FileSystemNameBuffer,
                  (size_t)FileSystemNameSize * sizeof(WCHAR));
  }
  RtlZeroMemory(VolumeInfo, sizeof(*VolumeInfo));
  VolumeInfo->StructSize = (ULONG)sizeof(*VolumeInfo);
  VolumeInfo->VolumeNameBuffer = VolumeNameBuffer;
  VolumeInfo->VolumeNameSize = VolumeNameSize;
  VolumeInfo->FileSystemNameBuffer = FileSystemNameBuffer;
  VolumeInfo->FileSystemNameSize = FileSystemNameSize;
}

static BOOL DokanIsNulTerminatedBuffer(_In_reads_opt_(Capacity)
                                           const WCHAR *Buffer,
                                       _In_ ULONG Capacity) {
  if (Buffer == NULL) {
    return Capacity == 0u;
  }
  if (Capacity == 0u) {
    return FALSE;
  }
  return wcsnlen(Buffer, (size_t)Capacity) < (size_t)Capacity;
}

static BOOL DokanValidateVolumeInformation(
    _In_ const DOKAN_VOLUME_INFORMATION *VolumeInfo,
    _In_reads_opt_(ExpectedVolumeNameSize)
        const WCHAR *ExpectedVolumeNameBuffer,
    _In_ ULONG ExpectedVolumeNameSize,
    _In_reads_opt_(ExpectedFileSystemNameSize)
        const WCHAR *ExpectedFileSystemNameBuffer,
    _In_ ULONG ExpectedFileSystemNameSize) {
  if (VolumeInfo->StructSize != (ULONG)sizeof(*VolumeInfo)) {
    return FALSE;
  }
  if ((VolumeInfo->Flags & ~DOKAN_VOLUME_INFO_HAS_CREATION_TIME) != 0u) {
    return FALSE;
  }
  if ((VolumeInfo->Flags & DOKAN_VOLUME_INFO_HAS_CREATION_TIME) == 0u &&
      VolumeInfo->VolumeCreationTime.QuadPart != 0) {
    return FALSE;
  }
  if (!DokanIsZeroByteRange(VolumeInfo->Reserved0, 0u,
                            sizeof(VolumeInfo->Reserved0))) {
    return FALSE;
  }
  if (VolumeInfo->VolumeNameBuffer != ExpectedVolumeNameBuffer ||
      VolumeInfo->VolumeNameSize != ExpectedVolumeNameSize ||
      VolumeInfo->FileSystemNameBuffer != ExpectedFileSystemNameBuffer ||
      VolumeInfo->FileSystemNameSize != ExpectedFileSystemNameSize) {
    return FALSE;
  }
  return DokanIsNulTerminatedBuffer(ExpectedVolumeNameBuffer,
                                    ExpectedVolumeNameSize) &&
         DokanIsNulTerminatedBuffer(ExpectedFileSystemNameBuffer,
                                    ExpectedFileSystemNameSize);
}

static NTSTATUS DOKAN_CALLBACK
DokanGetDefaultVolumeInformation(_Inout_ DOKAN_VOLUME_INFORMATION *VolumeInfo,
                                 _In_ const DOKAN_FILE_INFO *DokanFileInfo) {
  UNREFERENCED_PARAMETER(DokanFileInfo);

  if (VolumeInfo->VolumeNameBuffer != NULL && VolumeInfo->VolumeNameSize > 0u) {
    wcsncpy_s(VolumeInfo->VolumeNameBuffer, VolumeInfo->VolumeNameSize,
              L"DOKAN", _TRUNCATE);
  }
  VolumeInfo->VolumeSerialNumber = 0x19831116ULL;
  VolumeInfo->MaximumComponentLength = 256u;
  VolumeInfo->FileSystemFlags =
      FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES |
      FILE_SUPPORTS_REMOTE_STORAGE | FILE_UNICODE_ON_DISK;

  if (VolumeInfo->FileSystemNameBuffer != NULL &&
      VolumeInfo->FileSystemNameSize > 0u) {
    wcsncpy_s(VolumeInfo->FileSystemNameBuffer, VolumeInfo->FileSystemNameSize,
              L"NTFS", _TRUNCATE);
  }

  return STATUS_SUCCESS;
}

VOID DokanCacheVolumeSerialNumber(PDOKAN_INSTANCE DokanInstance,
                                  ULONG64 VolumeSerialNumber) {
  if (DokanInstance == NULL) {
    return;
  }
  InterlockedExchange64(&DokanInstance->CachedVolumeSerialNumber,
                        (LONG64)VolumeSerialNumber);
  InterlockedExchange(&DokanInstance->VolumeSerialCached, 1);
}

static NTSTATUS DokanGetVolumeInformation(
    _In_ PDOKAN_INSTANCE DokanInstance,
    _Out_ PDOKAN_VOLUME_INFORMATION VolumeInfo,
    _Out_writes_opt_(VolumeNameSize) WCHAR *VolumeNameBuffer,
    _In_ ULONG VolumeNameSize,
    _Out_writes_opt_(FileSystemNameSize) WCHAR *FileSystemNameBuffer,
    _In_ ULONG FileSystemNameSize, _In_ const DOKAN_FILE_INFO *DokanFileInfo) {
  if ((VolumeNameBuffer == NULL) != (VolumeNameSize == 0u) ||
      (FileSystemNameBuffer == NULL) != (FileSystemNameSize == 0u)) {
    RtlZeroMemory(VolumeInfo, sizeof(*VolumeInfo));
    return STATUS_INVALID_PARAMETER;
  }

  DokanInitVolumeInformation(VolumeInfo, VolumeNameBuffer, VolumeNameSize,
                             FileSystemNameBuffer, FileSystemNameSize);

  NTSTATUS status = STATUS_NOT_IMPLEMENTED;
  if (DokanInstance->DokanOperations != NULL &&
      DokanInstance->DokanOperations->GetVolumeInformation != NULL) {
    status = DokanInstance->DokanOperations->GetVolumeInformation(
        VolumeInfo, DokanFileInfo);
  }

  if (status == STATUS_NOT_IMPLEMENTED) {
    // Re-initialize so partial writes from a callback returning
    // STATUS_NOT_IMPLEMENTED cannot leak into the default reply.
    DokanInitVolumeInformation(VolumeInfo, VolumeNameBuffer, VolumeNameSize,
                               FileSystemNameBuffer, FileSystemNameSize);
    status = DokanGetDefaultVolumeInformation(VolumeInfo, DokanFileInfo);
  }

  // Reject STATUS_PENDING (reserved for future async completion, #1386), any
  // other non-zero NT_SUCCESS status, and STATUS_BUFFER_OVERFLOW (an
  // output-bearing warning synthesized by DokanFs*Information; a zero-length
  // overflow reply is rejected by sys/volume.c) so unvalidated replies cannot
  // reach the kernel's completion path.
  if ((NT_SUCCESS(status) && status != STATUS_SUCCESS) ||
      status == STATUS_BUFFER_OVERFLOW) {
    return STATUS_INVALID_PARAMETER;
  }
  if (status != STATUS_SUCCESS) {
    return status;
  }
  if (!DokanValidateVolumeInformation(VolumeInfo, VolumeNameBuffer,
                                      VolumeNameSize, FileSystemNameBuffer,
                                      FileSystemNameSize)) {
    return STATUS_INVALID_PARAMETER;
  }

  DokanCacheVolumeSerialNumber(DokanInstance, VolumeInfo->VolumeSerialNumber);
  return STATUS_SUCCESS;
}

NTSTATUS DokanGetCachedVolumeSerialNumber(PDOKAN_IO_EVENT IoEvent,
                                          PULONG64 VolumeSerialNumber) {
  if (VolumeSerialNumber == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  *VolumeSerialNumber = 0ULL;
  if (IoEvent == NULL || IoEvent->DokanInstance == NULL ||
      IoEvent->DokanInstance->DokanOperations == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  PDOKAN_INSTANCE dokanInstance = IoEvent->DokanInstance;
  if (InterlockedCompareExchange(&dokanInstance->VolumeSerialCached, 0, 0) !=
      0) {
    *VolumeSerialNumber = (ULONG64)InterlockedCompareExchange64(
        &dokanInstance->CachedVolumeSerialNumber, 0, 0);
    return STATUS_SUCCESS;
  }

  WCHAR volumeName[MAX_PATH];
  WCHAR fsName[MAX_PATH];
  DOKAN_VOLUME_INFORMATION info;
  DOKAN_FILE_INFO localFileInfo;
  RtlZeroMemory(&localFileInfo, sizeof(localFileInfo));
  localFileInfo.StructSize = sizeof(localFileInfo);
  localFileInfo.Flags = DOKAN_FILE_INFO_FLAG_NESTED;
  localFileInfo.DokanContext = IoEvent->DokanFileInfo.DokanContext;
  localFileInfo.ProcessId = IoEvent->DokanFileInfo.ProcessId;
  localFileInfo.DokanOptions = dokanInstance->DokanOptions;

  NTSTATUS status = DokanGetVolumeInformation(
      dokanInstance, &info, volumeName, (ULONG)ARRAYSIZE(volumeName), fsName,
      (ULONG)ARRAYSIZE(fsName), &localFileInfo);
  if (status != STATUS_SUCCESS) {
    return status;
  }

  *VolumeSerialNumber = info.VolumeSerialNumber;
  return STATUS_SUCCESS;
}

NTSTATUS
DokanFsVolumeInformation(PEVENT_INFORMATION EventInfo,
                         PEVENT_CONTEXT EventContext, PDOKAN_FILE_INFO FileInfo,
                         PDOKAN_INSTANCE DokanInstance) {
  WCHAR volumeName[MAX_PATH];
  WCHAR fsName[MAX_PATH];
  DOKAN_VOLUME_INFORMATION info;
  ULONG remainingLength;
  ULONG labelBytes;
  ULONG bytesToCopy;
  NTSTATUS status;
  NTSTATUS replyStatus = STATUS_SUCCESS;

  PUCHAR payload = (PUCHAR)EventInfo + FIELD_OFFSET(EVENT_INFORMATION, Buffer);
  PFILE_FS_VOLUME_INFORMATION volumeInfo = (PFILE_FS_VOLUME_INFORMATION)payload;

  remainingLength = EventContext->Operation.Volume.BufferLength;

  if (remainingLength < sizeof(FILE_FS_VOLUME_INFORMATION)) {
    EventInfo->BufferLength = 0;
    return STATUS_BUFFER_OVERFLOW;
  }

  status = DokanGetVolumeInformation(DokanInstance, &info, volumeName,
                                     (ULONG)ARRAYSIZE(volumeName), fsName,
                                     (ULONG)ARRAYSIZE(fsName), FileInfo);
  if (status != STATUS_SUCCESS) {
    EventInfo->BufferLength = 0;
    return status;
  }

  const ULONG headerSize =
      (ULONG)FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel[0]);
  // Zero the full fixed header so the 1-byte alignment pad between
  // SupportsObjects (offset 16) and VolumeLabel (offset 18) is always 0.
  RtlZeroMemory(volumeInfo, headerSize);
  // DokanValidateVolumeInformation guarantees VolumeCreationTime is 0 when
  // DOKAN_VOLUME_INFO_HAS_CREATION_TIME is clear.
  volumeInfo->VolumeCreationTime = info.VolumeCreationTime;
  // FILE_FS_VOLUME_INFORMATION carries only the low 32 bits; the full 64-bit
  // serial stays cached on DOKAN_INSTANCE for FILE_ID_INFORMATION.
  volumeInfo->VolumeSerialNumber = (ULONG)info.VolumeSerialNumber;
  volumeInfo->SupportsObjects = (BOOLEAN)(info.SupportsObjects != FALSE);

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
  WCHAR fsName[MAX_PATH];
  DOKAN_VOLUME_INFORMATION info;
  ULONG remainingLength;
  ULONG bytesToCopy;
  NTSTATUS status;

  PUCHAR payload = (PUCHAR)EventInfo + FIELD_OFFSET(EVENT_INFORMATION, Buffer);
  PFILE_FS_ATTRIBUTE_INFORMATION attrInfo =
      (PFILE_FS_ATTRIBUTE_INFORMATION)payload;

  remainingLength = EventContext->Operation.Volume.BufferLength;

  if (remainingLength < sizeof(FILE_FS_ATTRIBUTE_INFORMATION)) {
    EventInfo->BufferLength = 0;
    return STATUS_BUFFER_OVERFLOW;
  }

  status = DokanGetVolumeInformation(DokanInstance, &info, volumeName,
                                     (ULONG)ARRAYSIZE(volumeName), fsName,
                                     (ULONG)ARRAYSIZE(fsName), FileInfo);

  if (status != STATUS_SUCCESS) {
    EventInfo->BufferLength = 0;
    return status;
  }

  attrInfo->FileSystemAttributes = info.FileSystemFlags;
  attrInfo->MaximumComponentNameLength = info.MaximumComponentLength;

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
