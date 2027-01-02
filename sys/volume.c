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

static VOID DokanGetPreStartGeometry(_In_ const DokanDCB *Dcb,
                                     _Out_ PULONG OutSectorSize,
                                     _Out_ PULONG OutAllocationUnitSize) {
  ASSERT(Dcb != NULL && Dcb->SectorSize >= DOKAN_MIN_SECTOR_SIZE &&
         Dcb->AllocationUnitSize >= Dcb->SectorSize);
  ULONG sectorSize = (ULONG)DOKAN_DEFAULT_SECTOR_SIZE;
  if (Dcb != NULL && Dcb->SectorSize != 0u) {
    sectorSize = (ULONG)Dcb->SectorSize;
  }
  ULONG allocUnitSize = sectorSize;
  if (Dcb != NULL && Dcb->AllocationUnitSize >= sectorSize) {
    allocUnitSize = Dcb->AllocationUnitSize;
  }
  *OutSectorSize = sectorSize;
  *OutAllocationUnitSize = allocUnitSize;
}

static const ULONGLONG kPreStartFreeBytes = 512ULL * 1024ULL * 1024ULL;
static const ULONGLONG kPreStartTotalBytes = 1024ULL * 1024ULL * 1024ULL;

// Validates and zeroes a fixed-size IRP_MJ_QUERY_VOLUME_INFORMATION output
// buffer. Checks QueryVolume.Length before SystemBuffer so a short request from
// a direct kernel-mode caller (where SystemBuffer may be NULL when Length is 0)
// reports STATUS_BUFFER_TOO_SMALL rather than STATUS_INVALID_PARAMETER. Sets
// *OutBuffer to non-NULL and IoStatus.Information to RequiredSize only on
// STATUS_SUCCESS; otherwise sets *OutBuffer to NULL and IoStatus.Information to
// 0.
static NTSTATUS DokanPrepareFixedFsOutput(
    _In_ const REQUEST_CONTEXT *RequestContext, _In_ ULONG RequiredSize,
    _Outptr_result_maybenull_ PVOID *OutBuffer) {
  *OutBuffer = NULL;
  if (RequestContext->IrpSp->Parameters.QueryVolume.Length < RequiredSize) {
    RequestContext->Irp->IoStatus.Information = 0;
    return STATUS_BUFFER_TOO_SMALL;
  }
  PVOID buffer = PrepareOutputWithSize(RequestContext->Irp, RequiredSize,
                                       /*SetInformationOnFailure=*/FALSE);
  if (buffer == NULL) {
    RequestContext->Irp->IoStatus.Information = 0;
    return STATUS_INVALID_PARAMETER;
  }
  *OutBuffer = buffer;
  return STATUS_SUCCESS;
}

static NTSTATUS DokanQueryPreStartSizeInformation(
    _Inout_ PREQUEST_CONTEXT RequestContext, _In_ BOOLEAN FullSize) {
  DOKAN_LOG_FINE_IRP(RequestContext,
                     "Still no threads for processing available");
  ULONG requiredSize = (ULONG)sizeof(FILE_FS_SIZE_INFORMATION);
  if (FullSize) {
    requiredSize = (ULONG)sizeof(FILE_FS_FULL_SIZE_INFORMATION);
  }
  PVOID buffer = NULL;
  const NTSTATUS status =
      DokanPrepareFixedFsOutput(RequestContext, requiredSize, &buffer);
  if (buffer == NULL) {
    return status;
  }

  ULONG sectorSize = 0;
  ULONG allocUnitSize = 0;
  DokanGetPreStartGeometry(RequestContext->Dcb, &sectorSize, &allocUnitSize);
  const LONGLONG totalUnits = (LONGLONG)(kPreStartTotalBytes / allocUnitSize);
  const LONGLONG freeUnits = (LONGLONG)(kPreStartFreeBytes / allocUnitSize);
  const ULONG sectorsPerUnit = allocUnitSize / sectorSize;

  if (FullSize) {
    PFILE_FS_FULL_SIZE_INFORMATION sizeInfo =
        (PFILE_FS_FULL_SIZE_INFORMATION)buffer;
    sizeInfo->TotalAllocationUnits.QuadPart = totalUnits;
    sizeInfo->CallerAvailableAllocationUnits.QuadPart = freeUnits;
    sizeInfo->ActualAvailableAllocationUnits.QuadPart = freeUnits;
    sizeInfo->SectorsPerAllocationUnit = sectorsPerUnit;
    sizeInfo->BytesPerSector = sectorSize;
  } else {
    PFILE_FS_SIZE_INFORMATION sizeInfo = (PFILE_FS_SIZE_INFORMATION)buffer;
    sizeInfo->TotalAllocationUnits.QuadPart = totalUnits;
    sizeInfo->AvailableAllocationUnits.QuadPart = freeUnits;
    sizeInfo->SectorsPerAllocationUnit = sectorsPerUnit;
    sizeInfo->BytesPerSector = sectorSize;
  }
  return STATUS_SUCCESS;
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
      return DokanQueryPreStartSizeInformation(RequestContext,
                                               /*FullSize=*/FALSE);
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
      return DokanQueryPreStartSizeInformation(RequestContext,
                                               /*FullSize=*/TRUE);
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
      eventContext->FileFlags =
          DokanCCBFlagsGet(ccb) & DOKAN_EVENT_FILE_FLAGS_MASK;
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

typedef struct _DOKAN_QUERY_VOLUME_REPLY_SPEC {
  DOKAN_CORE_VOL_REPLY_KIND Kind;
  ULONG MinStructSize;
  ULONG MinHeaderBytes;
  ULONG NameLengthOffset;
} DOKAN_QUERY_VOLUME_REPLY_SPEC;

static BOOLEAN DokanGetQueryVolumeReplySpec(
    _In_ FS_INFORMATION_CLASS FsInfoClass,
    _Out_ DOKAN_QUERY_VOLUME_REPLY_SPEC *Spec) {
  _Static_assert(sizeof(ULONG) == sizeof(uint32_t),
                 "QueryVolume reply validation requires 32-bit ULONG");
  _Static_assert(
      offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabelLength) + sizeof(ULONG) <=
          offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel),
      "VolumeLabelLength must precede VolumeLabel");
  _Static_assert(offsetof(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemNameLength) +
                         sizeof(ULONG) <=
                     offsetof(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName),
                 "FileSystemNameLength must precede FileSystemName");

  RtlZeroMemory(Spec, sizeof(*Spec));
  switch (FsInfoClass) {
    case FileFsSizeInformation:
      Spec->Kind = DokanCoreVolReplyFixed;
      Spec->MinStructSize = (ULONG)sizeof(FILE_FS_SIZE_INFORMATION);
      Spec->MinHeaderBytes = (ULONG)sizeof(FILE_FS_SIZE_INFORMATION);
      return TRUE;
    case FileFsFullSizeInformation:
      Spec->Kind = DokanCoreVolReplyFixed;
      Spec->MinStructSize = (ULONG)sizeof(FILE_FS_FULL_SIZE_INFORMATION);
      Spec->MinHeaderBytes = (ULONG)sizeof(FILE_FS_FULL_SIZE_INFORMATION);
      return TRUE;
    case FileFsVolumeInformation:
      Spec->Kind = DokanCoreVolReplyVolumeInfo;
      Spec->MinStructSize = (ULONG)sizeof(FILE_FS_VOLUME_INFORMATION);
      Spec->MinHeaderBytes =
          (ULONG)FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel[0]);
      Spec->NameLengthOffset =
          (ULONG)FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabelLength);
      return TRUE;
    case FileFsAttributeInformation:
      Spec->Kind = DokanCoreVolReplyAttributeInfo;
      Spec->MinStructSize = (ULONG)sizeof(FILE_FS_ATTRIBUTE_INFORMATION);
      Spec->MinHeaderBytes =
          (ULONG)FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName[0]);
      Spec->NameLengthOffset = (ULONG)FIELD_OFFSET(
          FILE_FS_ATTRIBUTE_INFORMATION, FileSystemNameLength);
      return TRUE;
    default:
      return FALSE;
  }
}

static DOKAN_CORE_VOL_REPLY_STATUS DokanValidateQueryVolumeReply(
    _In_ const DOKAN_QUERY_VOLUME_REPLY_SPEC *Spec, _In_ NTSTATUS ReplyStatus,
    _In_ ULONG CallerBufferLen,
    _In_reads_bytes_(WrittenLen) const UCHAR *Payload, _In_ ULONG WrittenLen) {
  const BOOLEAN isSuccess = (BOOLEAN)NT_SUCCESS(ReplyStatus);
  const BOOLEAN isBufferOverflow =
      (BOOLEAN)(ReplyStatus == STATUS_BUFFER_OVERFLOW);
  BOOLEAN hasNameLen = FALSE;
  ULONG nameLen = 0;

  // Read the embedded length field only for output-bearing variable-class
  // replies whose inline payload covers the full fixed header.
  if ((isSuccess || isBufferOverflow) && Spec->Kind != DokanCoreVolReplyFixed &&
      WrittenLen >= Spec->MinHeaderBytes) {
    RtlCopyMemory(&nameLen, Payload + Spec->NameLengthOffset, sizeof(nameLen));
    hasNameLen = TRUE;
  }

  // NTFS copies all remaining bytes (including an odd trailing byte of a split
  // UTF-16LE code unit) and reports the copied byte count in
  // FileSystemNameLength on STATUS_BUFFER_OVERFLOW.
  return DokanCoreValidateQueryVolumeReply(
      Spec->Kind, isSuccess != FALSE, isBufferOverflow != FALSE,
      (uint32_t)CallerBufferLen, (uint32_t)WrittenLen,
      (uint32_t)Spec->MinStructSize, (uint32_t)Spec->MinHeaderBytes,
      hasNameLen != FALSE, (uint32_t)nameLen,
      /*allow_odd_attr_overflow=*/true);
}

static VOID DokanCopyVolumeLabelOverrideLocked(
    _In_z_ PCWSTR VolumeLabel, _Inout_updates_bytes_(BufferLen) PVOID Buffer,
    _In_ ULONG BufferLen, _In_ ULONG VolumeHeaderSize,
    _Inout_ PULONG WrittenLength, _Inout_ PNTSTATUS Status) {
  const size_t labelChars = wcslen(VolumeLabel);
  const size_t maxLabelChars =
      (size_t)(UINT32_MAX - VolumeHeaderSize) / sizeof(WCHAR);
  if (labelChars > maxLabelChars) {
    *WrittenLength = 0;
    *Status = STATUS_INVALID_PARAMETER;
    return;
  }

  // Pass VolumeHeaderSize as min_struct_size because the caller already
  // validated BufferLen >= WrittenLength >= VolumeHeaderSize (including direct
  // KernelMode buffers between 18 and 23 bytes). Match NTFS overflow semantics
  // (full VolumeLabelLength and byte-granular prefix copy, including an odd
  // trailing byte).
  DOKAN_CORE_FS_VAR_STRING_PLAN plan = {0};
  const DOKAN_CORE_FS_VAR_STRING_STATUS planStatus =
      DokanCorePlanFsVarStringOutput(
          (uint32_t)BufferLen, (uint32_t)VolumeHeaderSize,
          (uint32_t)VolumeHeaderSize, (uint32_t)(labelChars * sizeof(WCHAR)),
          /*report_full_length_on_overflow=*/true,
          /*allow_odd_partial_copy=*/true, &plan);
  if (planStatus != DokanCoreFsVarStringOk &&
      planStatus != DokanCoreFsVarStringOverflow) {
    *WrittenLength = 0;
    *Status = STATUS_INVALID_PARAMETER;
    return;
  }

  // Caller zeroes [*WrittenLength, BufferLen) after releasing Dcb->Resource.
  PFILE_FS_VOLUME_INFORMATION volumeInfo = (PFILE_FS_VOLUME_INFORMATION)Buffer;
  volumeInfo->VolumeLabelLength = (ULONG)plan.declared_length;
  if (plan.copy_bytes > 0u) {
    RtlCopyMemory((PUCHAR)Buffer + VolumeHeaderSize, VolumeLabel,
                  plan.copy_bytes);
  }
  *WrittenLength = (ULONG)plan.information;
  if (planStatus == DokanCoreFsVarStringOverflow) {
    *Status = STATUS_BUFFER_OVERFLOW;
  } else {
    *Status = STATUS_SUCCESS;
  }
}

static VOID DokanApplyVolumeLabelOverride(
    _In_ PDokanDCB Dcb, _Inout_updates_bytes_(BufferLen) PVOID Buffer,
    _In_ ULONG BufferLen, _In_ ULONG VolumeHeaderSize,
    _Inout_ PULONG WrittenLength, _Inout_ PNTSTATUS Status) {
  KeEnterCriticalRegion();
  ExAcquireResourceSharedLite(&Dcb->Resource, TRUE);
  if (Dcb->VolumeLabel != NULL) {
    DokanCopyVolumeLabelOverrideLocked(Dcb->VolumeLabel, Buffer, BufferLen,
                                       VolumeHeaderSize, WrittenLength, Status);
  }
  ExReleaseResourceLite(&Dcb->Resource);
  KeLeaveCriticalRegion();
}

VOID DokanCompleteQueryVolumeInformation(__in PREQUEST_CONTEXT RequestContext,
                                         __in PEVENT_INFORMATION EventInfo) {
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p",
                     RequestContext->IrpSp->FileObject);

  RequestContext->Irp->IoStatus.Information = 0;

  PVOID buffer = RequestContext->Irp->AssociatedIrp.SystemBuffer;
  const ULONG bufferLen = RequestContext->IrpSp->Parameters.QueryVolume.Length;
  const FS_INFORMATION_CLASS fsInfoClass =
      RequestContext->IrpSp->Parameters.QueryVolume.FsInformationClass;
  ULONG writtenLength = EventInfo->BufferLength;

  DOKAN_QUERY_VOLUME_REPLY_SPEC spec;
  if (!DokanGetQueryVolumeReplySpec(fsInfoClass, &spec)) {
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    return;
  }

  // Address the variable-length tail via FIELD_OFFSET rather than the fixed
  // 8-byte EventInfo->Buffer array member. ValidateReplyBatch
  // already verified EventInfo->BufferLength fits within EventInfo->Length.
  const UCHAR *replyPayload =
      (const UCHAR *)EventInfo + FIELD_OFFSET(EVENT_INFORMATION, Buffer);
  const DOKAN_CORE_VOL_REPLY_STATUS replyStatus = DokanValidateQueryVolumeReply(
      &spec, EventInfo->Status, bufferLen, replyPayload, writtenLength);
  if (replyStatus == DokanCoreVolReplyNoOutput) {
    RequestContext->Irp->IoStatus.Status = EventInfo->Status;
    return;
  }
  // Check after NoOutput so NT_ERROR, non-overflow NT_WARNING, and zero-byte
  // short-buffer STATUS_BUFFER_OVERFLOW replies preserve EventInfo->Status
  // with Information = 0; map missing or undersized caller buffers on
  // output-bearing replies to STATUS_INSUFFICIENT_RESOURCES like
  // DokanCompleteQueryInformation and DokanCompleteDirectoryControl.
  if (buffer == NULL || bufferLen == 0 || bufferLen < writtenLength) {
    RequestContext->Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
    return;
  }
  if (replyStatus != DokanCoreVolReplyOk) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Invalid QueryVolumeInformation reply FsInfoClass=%s Status=0x%08lx "
        "BufferLen=%lu ReplyLen=%lu",
        DokanGetFsInformationClassStr(fsInfoClass), (ULONG)EventInfo->Status,
        bufferLen, writtenLength);
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    return;
  }

  RtlCopyMemory(buffer, replyPayload, writtenLength);

  NTSTATUS status = EventInfo->Status;

  // If this is an attribute request and the volume is write protected, ensure
  // the read-only flag is present.
  if (fsInfoClass == FileFsAttributeInformation &&
      IS_DEVICE_READ_ONLY(RequestContext->IrpSp->DeviceObject)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Adding FILE_READ_ONLY_VOLUME flag to attributes");
    PFILE_FS_ATTRIBUTE_INFORMATION attrInfo =
        (PFILE_FS_ATTRIBUTE_INFORMATION)buffer;
    attrInfo->FileSystemAttributes |= FILE_READ_ONLY_VOLUME;
  } else if (fsInfoClass == FileFsVolumeInformation) {
    DokanApplyVolumeLabelOverride(RequestContext->Dcb, buffer, bufferLen,
                                  spec.MinHeaderBytes, &writtenLength, &status);
  }

  if (writtenLength < bufferLen) {
    RtlZeroMemory((PUCHAR)buffer + writtenLength, bufferLen - writtenLength);
  }

  RequestContext->Irp->IoStatus.Information = writtenLength;
  RequestContext->Irp->IoStatus.Status = status;
}

// Checks mount state and caller authorization for FileFsLabelInformation before
// validating, allocating, or storing the replacement label. Called before
// acquiring Dcb->Resource so token queries never run while holding the label
// lock; the PASSIVE_LEVEL and special-kernel-APC preconditions of
// DokanIsCallerAuthorizedForRelease are enforced explicitly below. The
// IsUnmountPendingVcb checks here are best-effort early-outs (matching
// DokanDispatchMajorFunction's entry gate and DokanRegisterPendingIrp by
// returning STATUS_NO_SUCH_DEVICE); the open FILE_OBJECT keeps
// Vcb->OpenFileCount non-zero against DCB teardown, and
// DokanInstallVolumeLabel re-checks under Dcb->Resource.
static NTSTATUS DokanAuthorizeSetVolumeLabel(
    _In_ PREQUEST_CONTEXT RequestContext, _In_ PDokanVCB Vcb,
    _In_ PDokanDCB Dcb) {
  if (IsUnmountPendingVcb(Vcb)) {
    return STATUS_NO_SUCH_DEVICE;
  }
  if (RequestContext->Irp->RequestorMode == KernelMode) {
    return STATUS_SUCCESS;
  }
  if (KeGetCurrentIrql() != PASSIVE_LEVEL || KeAreAllApcsDisabled()) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  if (!DokanIsCallerAuthorizedForRelease(RequestContext, Dcb)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Caller is not authorized to set volume label");
    return STATUS_ACCESS_DENIED;
  }
  // Re-check after token queries so a concurrent dismount skips allocating a
  // replacement label.
  if (IsUnmountPendingVcb(Vcb)) {
    return STATUS_NO_SUCH_DEVICE;
  }
  return STATUS_SUCCESS;
}

// Transfers ownership of NewVolumeLabel to Dcb->VolumeLabel under
// Dcb->Resource, or frees it and returns STATUS_NO_SUCH_DEVICE if unmount began
// concurrently.
static NTSTATUS DokanInstallVolumeLabel(_In_ PDokanVCB Vcb, _In_ PDokanDCB Dcb,
                                        _In_ PWCHAR NewVolumeLabel) {
  PWCHAR labelToFree = NULL;
  NTSTATUS status = STATUS_SUCCESS;

  KeEnterCriticalRegion();
  ExAcquireResourceExclusiveLite(&Dcb->Resource, TRUE);
  if (IsUnmountPendingVcb(Vcb)) {
    labelToFree = NewVolumeLabel;
    status = STATUS_NO_SUCH_DEVICE;
  } else {
    labelToFree = Dcb->VolumeLabel;
    Dcb->VolumeLabel = NewVolumeLabel;
  }
  ExReleaseResourceLite(&Dcb->Resource);
  KeLeaveCriticalRegion();

  if (labelToFree != NULL) {
    DokanFree(labelToFree);
  }
  return status;
}

NTSTATUS
DokanDispatchSetVolumeInformation(__in PREQUEST_CONTEXT RequestContext) {
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PVOID buffer;
  FS_INFORMATION_CLASS fsInformationClass;

  RequestContext->Irp->IoStatus.Information = 0;

  PDokanVCB vcb = RequestContext->Vcb;
  if (vcb == NULL || vcb->Dcb == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  PDokanDCB dcb = vcb->Dcb;

  buffer = RequestContext->Irp->AssociatedIrp.SystemBuffer;
  fsInformationClass =
      RequestContext->IrpSp->Parameters.SetVolume.FsInformationClass;
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p FsInfoClass=%s",
                     RequestContext->IrpSp->FileObject,
                     DokanGetFsInformationClassStr(fsInformationClass));
  switch (fsInformationClass) {
    case FileFsLabelInformation: {
      const NTSTATUS authStatus =
          DokanAuthorizeSetVolumeLabel(RequestContext, vcb, dcb);
      if (!NT_SUCCESS(authStatus)) {
        return authStatus;
      }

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

      return DokanInstallVolumeLabel(vcb, dcb, newVolumeLabel);
    }
    default:
      DOKAN_LOG_FINE_IRP(RequestContext, "Unsupported FsInfoClass %x",
                         fsInformationClass);
  }

  return status;
}
