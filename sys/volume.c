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

#include "dokan.h"
#include "core/volume_label.h"
#include "util/irp_buffer_helper.h"

// Maps a DokanCorePlanFsVarStringOutput result to an NTSTATUS and, on fit or
// overflow, zeroes [0, Plan->information) via PrepareOutputWithSize so every
// returned byte (including struct alignment padding) is initialized.
// Sets *OutBuffer to non-NULL and IoStatus.Information to Plan->information
// only on STATUS_SUCCESS or STATUS_BUFFER_OVERFLOW; otherwise sets *OutBuffer
// to NULL and IoStatus.Information to 0.
static NTSTATUS DokanPreparePlannedFsOutput(
    _Inout_ PIRP Irp, _In_ DOKAN_CORE_FS_VAR_STRING_STATUS PlanStatus,
    _In_ const DOKAN_CORE_FS_VAR_STRING_PLAN *Plan,
    _Outptr_result_maybenull_ PVOID *OutBuffer) {
  *OutBuffer = NULL;
  if (PlanStatus == DokanCoreFsVarStringTooSmall) {
    Irp->IoStatus.Information = 0;
    return STATUS_BUFFER_TOO_SMALL;
  }
  if (PlanStatus != DokanCoreFsVarStringOk &&
      PlanStatus != DokanCoreFsVarStringOverflow) {
    Irp->IoStatus.Information = 0;
    return STATUS_INVALID_PARAMETER;
  }

  PVOID buffer = PrepareOutputWithSize(Irp, (ULONG)Plan->information,
                                       /*SetInformationOnFailure=*/FALSE);
  if (buffer == NULL) {
    Irp->IoStatus.Information = 0;
    return STATUS_INVALID_PARAMETER;
  }

  *OutBuffer = buffer;
  if (PlanStatus == DokanCoreFsVarStringOverflow) {
    return STATUS_BUFFER_OVERFLOW;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS DokanQueryPreStartVolumeInformation(
    _Inout_ PREQUEST_CONTEXT RequestContext) {
  _Static_assert(sizeof(WCHAR) == sizeof(uint16_t),
                 "VOLUME_LABEL requires 16-bit WCHAR");
  _Static_assert(
      sizeof(VOLUME_LABEL) >= sizeof(WCHAR) && sizeof(VOLUME_LABEL) <= MAXULONG,
      "VOLUME_LABEL size out of range");

  DOKAN_LOG_FINE_IRP(RequestContext,
                     "Still no threads for processing available");
  const ULONG nameOffset =
      (ULONG)FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel);
  const ULONG labelBytes = (ULONG)(sizeof(VOLUME_LABEL) - sizeof(WCHAR));
  DOKAN_CORE_FS_VAR_STRING_PLAN plan = {0};
  // NTFS reports the full untruncated VolumeLabelLength on
  // STATUS_BUFFER_OVERFLOW and copies all remaining bytes, including an odd
  // trailing byte of a split UTF-16LE code unit.
  const DOKAN_CORE_FS_VAR_STRING_STATUS planStatus =
      DokanCorePlanFsVarStringOutput(
          (uint32_t)RequestContext->IrpSp->Parameters.QueryVolume.Length,
          (uint32_t)sizeof(FILE_FS_VOLUME_INFORMATION), (uint32_t)nameOffset,
          (uint32_t)labelBytes, /*report_full_length_on_overflow=*/true,
          /*allow_odd_partial_copy=*/true, &plan);

  PVOID buffer = NULL;
  const NTSTATUS status = DokanPreparePlannedFsOutput(
      RequestContext->Irp, planStatus, &plan, &buffer);
  if (buffer == NULL) {
    return status;
  }

  PFILE_FS_VOLUME_INFORMATION fsVolInfo = (PFILE_FS_VOLUME_INFORMATION)buffer;
  fsVolInfo->VolumeCreationTime.QuadPart = 0;
  fsVolInfo->VolumeSerialNumber = 0x19831116;
  fsVolInfo->VolumeLabelLength = (ULONG)plan.declared_length;
  /* We don't support ObjectId */
  fsVolInfo->SupportsObjects = FALSE;
  if (plan.copy_bytes > 0u) {
    RtlCopyMemory((PUCHAR)buffer + nameOffset, VOLUME_LABEL, plan.copy_bytes);
  }
  return status;
}

static NTSTATUS DokanQueryPreStartAttributeInformation(
    _Inout_ PREQUEST_CONTEXT RequestContext) {
  static const WCHAR kDefaultFsName[] = L"NTFS";

  DOKAN_LOG_FINE_IRP(RequestContext,
                     "Still no threads for processing available");
  const ULONG nameOffset =
      (ULONG)FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName);
  const ULONG fsNameBytes = (ULONG)(sizeof(kDefaultFsName) - sizeof(WCHAR));
  DOKAN_CORE_FS_VAR_STRING_PLAN plan = {0};
  // NTFS copies all remaining bytes (including an odd trailing byte of a split
  // UTF-16LE code unit) and reports the copied byte count in
  // FileSystemNameLength on STATUS_BUFFER_OVERFLOW.
  const DOKAN_CORE_FS_VAR_STRING_STATUS planStatus =
      DokanCorePlanFsVarStringOutput(
          (uint32_t)RequestContext->IrpSp->Parameters.QueryVolume.Length,
          (uint32_t)sizeof(FILE_FS_ATTRIBUTE_INFORMATION), (uint32_t)nameOffset,
          (uint32_t)fsNameBytes, /*report_full_length_on_overflow=*/false,
          /*allow_odd_partial_copy=*/true, &plan);

  PVOID buffer = NULL;
  const NTSTATUS status = DokanPreparePlannedFsOutput(
      RequestContext->Irp, planStatus, &plan, &buffer);
  if (buffer == NULL) {
    return status;
  }

  PFILE_FS_ATTRIBUTE_INFORMATION fsAttrInfo =
      (PFILE_FS_ATTRIBUTE_INFORMATION)buffer;
  fsAttrInfo->FileSystemAttributes = FILE_SUPPORTS_HARD_LINKS |
                                     FILE_CASE_SENSITIVE_SEARCH |
                                     FILE_CASE_PRESERVED_NAMES;
  if (IS_DEVICE_READ_ONLY(RequestContext->DeviceObject)) {
    fsAttrInfo->FileSystemAttributes |= FILE_READ_ONLY_VOLUME;
  }
  // Match NTFS [MS-FSCC] 2.5.1 maximum component length (255 UTF-16 units).
  fsAttrInfo->MaximumComponentNameLength = 255;
  fsAttrInfo->FileSystemNameLength = (ULONG)plan.declared_length;
  if (plan.copy_bytes > 0u) {
    RtlCopyMemory((PUCHAR)buffer + nameOffset, kDefaultFsName, plan.copy_bytes);
  }
  return status;
}

NTSTATUS
DokanDispatchQueryVolumeInformation(__in PREQUEST_CONTEXT RequestContext) {
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PFILE_OBJECT fileObject;
  PDokanCCB ccb;

  if (!RequestContext->Vcb) {
    return STATUS_INVALID_PARAMETER;
  }

  fileObject = RequestContext->IrpSp->FileObject;
  DOKAN_LOG_FINE_IRP(
      RequestContext, "FileObject=%p FsInfoClass=%s", fileObject,
      DokanGetFsInformationClassStr(
          RequestContext->IrpSp->Parameters.QueryVolume.FsInformationClass));

  if (fileObject == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  ULONGLONG freeBytesAvailable = 512 * 1024 * 1024;
  ULONGLONG totalBytes = 1024 * 1024 * 1024;

  // TODO: The block below returns hard coded defaults to
  // filter drivers that make requests during mount. We should either
  // eliminate the need for this or pass real defaults in the mount options.
  switch (RequestContext->IrpSp->Parameters.QueryVolume.FsInformationClass) {
    case FileFsVolumeInformation: {
      if (DokanHasEventWait(RequestContext->Vcb)) {
        break;
      }
      return DokanQueryPreStartVolumeInformation(RequestContext);
    }

    case FileFsSizeInformation: {
      if (DokanHasEventWait(RequestContext->Vcb)) {
        break;
      }

      DOKAN_LOG_FINE_IRP(RequestContext, "Still no threads for processing available");
      PFILE_FS_SIZE_INFORMATION sizeInfo;

      if (!PREPARE_OUTPUT(RequestContext->Irp, sizeInfo,
                          /*SetInformationOnFailure=*/FALSE)) {
        return STATUS_BUFFER_OVERFLOW;
      }

      sizeInfo->TotalAllocationUnits.QuadPart =
          totalBytes / DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE;
      sizeInfo->AvailableAllocationUnits.QuadPart =
          freeBytesAvailable / DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE;
      sizeInfo->SectorsPerAllocationUnit =
          DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE / DOKAN_DEFAULT_SECTOR_SIZE;
      sizeInfo->BytesPerSector = DOKAN_DEFAULT_SECTOR_SIZE;
      return STATUS_SUCCESS;
    }

    case FileFsDeviceInformation: {
      PFILE_FS_DEVICE_INFORMATION device;
      device = (PFILE_FS_DEVICE_INFORMATION)
                   RequestContext->Irp->AssociatedIrp.SystemBuffer;
      if (RequestContext->IrpSp->Parameters.QueryVolume.Length <
          sizeof(FILE_FS_DEVICE_INFORMATION)) {
        RequestContext->Irp->IoStatus.Information =
            sizeof(FILE_FS_DEVICE_INFORMATION);
        return STATUS_BUFFER_TOO_SMALL;
      }
      if (device == NULL) {
        RequestContext->Irp->IoStatus.Information = 0;
        return STATUS_INVALID_PARAMETER;
      }
      device->DeviceType = RequestContext->Dcb->DeviceType;
      device->Characteristics = RequestContext->Dcb->DeviceCharacteristics;
      RequestContext->Irp->IoStatus.Information =
          sizeof(FILE_FS_DEVICE_INFORMATION);
      return STATUS_SUCCESS;
    }

    case FileFsAttributeInformation: {
      if (DokanHasEventWait(RequestContext->Vcb)) {
        break;
      }
      return DokanQueryPreStartAttributeInformation(RequestContext);
    }

    case FileFsFullSizeInformation: {
      if (DokanHasEventWait(RequestContext->Vcb)) {
        break;
      }

      DOKAN_LOG_FINE_IRP(RequestContext, "Still no threads for processing available");
      PFILE_FS_FULL_SIZE_INFORMATION sizeInfo;
      if (!PREPARE_OUTPUT(RequestContext->Irp, sizeInfo,
                          /*SetInformationOnFailure=*/FALSE)) {
        return STATUS_BUFFER_OVERFLOW;
      }

      sizeInfo->TotalAllocationUnits.QuadPart =
          totalBytes / DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE;
      sizeInfo->CallerAvailableAllocationUnits.QuadPart =
          freeBytesAvailable / DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE;
      sizeInfo->ActualAvailableAllocationUnits =
          sizeInfo->CallerAvailableAllocationUnits;
      sizeInfo->SectorsPerAllocationUnit =
          DOKAN_DEFAULT_ALLOCATION_UNIT_SIZE / DOKAN_DEFAULT_SECTOR_SIZE;
      sizeInfo->BytesPerSector = DOKAN_DEFAULT_SECTOR_SIZE;
      return STATUS_SUCCESS;
    }
  }

  if (RequestContext->IrpSp->Parameters.QueryVolume.FsInformationClass ==
          FileFsVolumeInformation ||
      RequestContext->IrpSp->Parameters.QueryVolume.FsInformationClass ==
          FileFsSizeInformation ||
      RequestContext->IrpSp->Parameters.QueryVolume.FsInformationClass ==
          FileFsAttributeInformation ||
      RequestContext->IrpSp->Parameters.QueryVolume.FsInformationClass ==
          FileFsFullSizeInformation) {
    ULONG eventLength = sizeof(EVENT_CONTEXT);
    PEVENT_CONTEXT eventContext;

    ccb = fileObject->FsContext2;
    if (ccb && !DokanCheckCCB(RequestContext, fileObject->FsContext2)) {
      return STATUS_INVALID_PARAMETER;
    }

    // this memory must be freed in this {}
    eventContext = AllocateEventContext(RequestContext, eventLength, NULL);

    if (eventContext == NULL) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }

    if (ccb) {
      eventContext->Context = ccb->UserContext;
      eventContext->FileFlags = DokanCCBFlagsGet(ccb);
    }

    eventContext->Operation.Volume.FsInformationClass =
        RequestContext->IrpSp->Parameters.QueryVolume.FsInformationClass;

    // the length which can be returned to user-mode
    eventContext->Operation.Volume.BufferLength =
        RequestContext->IrpSp->Parameters.QueryVolume.Length;

    return DokanRegisterPendingIrp(RequestContext, eventContext);
  }

  return status;
}

VOID DokanCompleteQueryVolumeInformation(__in PREQUEST_CONTEXT RequestContext,
                                         __in PEVENT_INFORMATION EventInfo) {
  ULONG bufferLen = 0;
  PVOID buffer = NULL;

  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p",
                     RequestContext->IrpSp->FileObject);

  // buffer which is used to copy VolumeInfo
  buffer = RequestContext->Irp->AssociatedIrp.SystemBuffer;

  // available buffer size to inform
  bufferLen = RequestContext->IrpSp->Parameters.QueryVolume.Length;

  // if buffer is invalid or short of length
  if (bufferLen == 0 || buffer == NULL || bufferLen < EventInfo->BufferLength) {
    RequestContext->Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
    return;
  }

  // copy the information from user-mode to specified buffer
  ASSERT(buffer != NULL);

  RtlZeroMemory(buffer, bufferLen);
  if (EventInfo->BufferLength > 0) {
    RtlCopyMemory(buffer, EventInfo->Buffer, EventInfo->BufferLength);
  }

  ULONG writtenLength = EventInfo->BufferLength;
  NTSTATUS status = EventInfo->Status;
  const BOOLEAN hasValidOutput = NT_SUCCESS(EventInfo->Status) ||
                                 EventInfo->Status == STATUS_BUFFER_OVERFLOW;

  // If this is an attribute request and the volume
  // is write protected, ensure read-only flag is present
  const ULONG attrHeaderSize =
      FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName[0]);
  if (RequestContext->IrpSp->Parameters.QueryVolume.FsInformationClass ==
          FileFsAttributeInformation &&
      IS_DEVICE_READ_ONLY(RequestContext->IrpSp->DeviceObject) &&
      hasValidOutput && writtenLength >= attrHeaderSize) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Adding FILE_READ_ONLY_VOLUME flag to attributes");
    PFILE_FS_ATTRIBUTE_INFORMATION attrInfo =
        (PFILE_FS_ATTRIBUTE_INFORMATION)buffer;
    attrInfo->FileSystemAttributes |= FILE_READ_ONLY_VOLUME;
  }

  const ULONG volumeHeaderSize =
      FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel[0]);
  if (RequestContext->IrpSp->Parameters.QueryVolume.FsInformationClass ==
          FileFsVolumeInformation &&
      hasValidOutput && bufferLen >= volumeHeaderSize &&
      writtenLength >= volumeHeaderSize) {
    KeEnterCriticalRegion();
    ExAcquireResourceSharedLite(&RequestContext->Dcb->Resource, TRUE);
    if (RequestContext->Dcb->VolumeLabel != NULL) {
      PFILE_FS_VOLUME_INFORMATION volumeInfo =
          (PFILE_FS_VOLUME_INFORMATION)buffer;
      ULONG remainingLength = bufferLen - volumeHeaderSize;
      size_t labelBytes =
          wcslen(RequestContext->Dcb->VolumeLabel) * sizeof(WCHAR);
      ULONG bytesToCopy = (labelBytes > remainingLength)
                              ? (remainingLength & ~(ULONG)(sizeof(WCHAR) - 1))
                              : (ULONG)labelBytes;

      if (remainingLength > 0) {
        RtlZeroMemory(volumeInfo->VolumeLabel, remainingLength);
      }
      volumeInfo->VolumeLabelLength = bytesToCopy;
      if (bytesToCopy > 0) {
        RtlCopyMemory(volumeInfo->VolumeLabel, RequestContext->Dcb->VolumeLabel,
                      bytesToCopy);
      }
      writtenLength = volumeHeaderSize + bytesToCopy;
      status = (labelBytes > remainingLength) ? STATUS_BUFFER_OVERFLOW
                                              : STATUS_SUCCESS;
    }
    ExReleaseResourceLite(&RequestContext->Dcb->Resource);
    KeLeaveCriticalRegion();
  }

  // the written length
  RequestContext->Irp->IoStatus.Information = writtenLength;
  RequestContext->Irp->IoStatus.Status = status;
}

NTSTATUS
DokanDispatchSetVolumeInformation(__in PREQUEST_CONTEXT RequestContext) {
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PVOID buffer;
  FS_INFORMATION_CLASS fsInformationClass;

  if (!RequestContext->Vcb) {
    return STATUS_INVALID_PARAMETER;
  }

  buffer = RequestContext->Irp->AssociatedIrp.SystemBuffer;
  fsInformationClass =
      RequestContext->IrpSp->Parameters.SetVolume.FsInformationClass;
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p FsInfoClass=%s",
                     RequestContext->IrpSp->FileObject,
                     DokanGetFsInformationClassStr(fsInformationClass));
  switch (fsInformationClass) {
    case FileFsLabelInformation: {
      const ULONG headerSize =
          FIELD_OFFSET(FILE_FS_LABEL_INFORMATION, VolumeLabel);
      const ULONG inputLength =
          RequestContext->IrpSp->Parameters.SetVolume.Length;
      if (buffer == NULL || inputLength < headerSize) {
        return STATUS_INVALID_PARAMETER;
      }

      const ULONG maxLabelBytes = inputLength - headerSize;
      PFILE_FS_LABEL_INFORMATION Info = (PFILE_FS_LABEL_INFORMATION)buffer;
      if (Info->VolumeLabelLength > maxLabelBytes ||
          (Info->VolumeLabelLength % sizeof(WCHAR)) != 0) {
        return STATUS_INVALID_PARAMETER;
      }
      if (Info->VolumeLabelLength > MAXIMUM_VOLUME_LABEL_LENGTH) {
        return STATUS_INVALID_VOLUME_LABEL;
      }

      const ULONG labelChars = Info->VolumeLabelLength / sizeof(WCHAR);
      for (ULONG i = 0; i < labelChars; ++i) {
        if (Info->VolumeLabel[i] == L'\0') {
          return STATUS_INVALID_VOLUME_LABEL;
        }
      }

      PWCHAR newVolumeLabel =
          DokanAllocZero((SIZE_T)Info->VolumeLabelLength + sizeof(WCHAR));
      if (newVolumeLabel == NULL) {
        DOKAN_LOG_FINE_IRP(RequestContext, "Can't allocate VolumeLabel");
        return STATUS_INSUFFICIENT_RESOURCES;
      }

      if (Info->VolumeLabelLength > 0) {
        RtlCopyMemory(newVolumeLabel, Info->VolumeLabel,
                      Info->VolumeLabelLength);
      }

      DOKAN_LOG_FINE_IRP(RequestContext, "Volume label changing to %ws",
                         newVolumeLabel);

      KeEnterCriticalRegion();
      ExAcquireResourceExclusiveLite(&RequestContext->Dcb->Resource, TRUE);
      if (RequestContext->Dcb->VolumeLabel != NULL) {
        DokanFree(RequestContext->Dcb->VolumeLabel);
      }
      RequestContext->Dcb->VolumeLabel = newVolumeLabel;
      ExReleaseResourceLite(&RequestContext->Dcb->Resource);
      KeLeaveCriticalRegion();

      return STATUS_SUCCESS;
    }
    default:
      DOKAN_LOG_FINE_IRP(RequestContext, "Unsupported FsInfoClass %x",
                         fsInformationClass);
  }

  return status;
}
