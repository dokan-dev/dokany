/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2017 - 2025 Google, Inc.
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

#include "core/path_rules.h"
#include "dokan.h"
#include "network.h"
#include "util/irp_buffer_helper.h"
#include "util/str.h"

#include <mountdev.h>
#include <mountmgr.h>
#include <ntddstor.h>
#include <ntddvol.h>

NTSTATUS
GlobalDeviceControl(__in PREQUEST_CONTEXT RequestContext) {
  NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
  DOKAN_LOG_FINE_IRP(
      RequestContext, "Unsupported IoControlCode %x",
      RequestContext->IrpSp->Parameters.DeviceIoControl.IoControlCode);
  return status;
}

static VOID DokanPopulateDiskGeometry(_Out_ PDISK_GEOMETRY DiskGeometry,
                                      _In_ USHORT SectorSize) {
  ASSERT(SectorSize >= DOKAN_MIN_SECTOR_SIZE &&
         SectorSize <= DOKAN_MAX_SECTOR_SIZE &&
         (SectorSize & (SectorSize - 1u)) == 0u);
  const ULONG bytesPerSector =
      (SectorSize != 0u) ? (ULONG)SectorSize : (ULONG)DOKAN_DEFAULT_SECTOR_SIZE;
  DiskGeometry->Cylinders.QuadPart =
      (LONGLONG)(DOKAN_DEFAULT_DISK_SIZE / bytesPerSector / 32u / 2u);
  DiskGeometry->MediaType = FixedMedia;
  DiskGeometry->TracksPerCylinder = 2;
  DiskGeometry->SectorsPerTrack = 32;
  DiskGeometry->BytesPerSector = bytesPerSector;
}

VOID DokanPopulatePartitionInfo(__out PPARTITION_INFORMATION Info) {
  Info->RewritePartition = FALSE;
  Info->RecognizedPartition = FALSE;
  Info->PartitionType = PARTITION_ENTRY_UNUSED;
  Info->BootIndicator = FALSE;
  Info->HiddenSectors = 0;
  Info->StartingOffset.QuadPart = 0;
  // Partition size is disk size here.
  Info->PartitionLength.QuadPart = DOKAN_DEFAULT_DISK_SIZE;
  Info->PartitionNumber = 0;
}

VOID DokanPopulatePartitionInfoEx(__out PPARTITION_INFORMATION_EX Info) {
  Info->PartitionStyle = PARTITION_STYLE_MBR;
  Info->RewritePartition = FALSE;
  Info->Mbr.RecognizedPartition = FALSE;
  Info->Mbr.PartitionType = PARTITION_ENTRY_UNUSED;
  Info->Mbr.BootIndicator = FALSE;
  Info->Mbr.HiddenSectors = 0;
  Info->StartingOffset.QuadPart = 0;
  // Partition size is disk size here.
  Info->PartitionLength.QuadPart = DOKAN_DEFAULT_DISK_SIZE;
  Info->PartitionNumber = 0;
}

static NTSTATUS HandleMountDevQuerySuggestedLinkName(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanDCB Dcb,
    __in PDOKAN_LOGGER Logger) {
  // Invoked when the mount manager is considering assigning a drive letter
  // to a newly mounted volume. This lets us make a non-binding request for
  // a certain drive letter before assignment happens.
  DokanLogInfo(Logger,
               L"Mount manager is querying for desired drive letter."
               L" ForceDriveLetterAutoAssignment = %d",
               Dcb->ForceDriveLetterAutoAssignment);

  PMOUNTDEV_SUGGESTED_LINK_NAME linkName;
  if (!PrepareOutputHelper(RequestContext->Irp, &linkName,
                           FIELD_OFFSET(MOUNTDEV_SUGGESTED_LINK_NAME, Name),
                           /*SetInformationOnFailure=*/TRUE)) {
    return STATUS_BUFFER_TOO_SMALL;
  }
  if (Dcb->ForceDriveLetterAutoAssignment) {
    DokanLogInfo(Logger,
                 L"Not suggesting a link name because auto-assignment was "
                 L"requested.");
    return STATUS_NOT_FOUND;
  }

  NTSTATUS status = STATUS_SUCCESS;
  KeEnterCriticalRegion();
  ExAcquireResourceSharedLite(&Dcb->Resource, TRUE);
  if (Dcb->MountPoint == NULL || Dcb->MountPoint->Length == 0) {
    DokanLogInfo(
        Logger,
        L"Not suggesting link name because DCB has no mount point set.");
    status = STATUS_NOT_FOUND;
  } else if (!IsMountPointDriveLetter(Dcb->MountPoint)) {
    DokanLogInfo(Logger,
                 L"Not suggesting link name due to non-drive-letter mount "
                 L"point: \"%wZ\"",
                 Dcb->MountPoint);
    status = STATUS_NOT_FOUND;
  } else {
    // Return the drive letter. Generally this is the one specified in the
    // mount request from user mode.
    linkName->UseOnlyIfThereAreNoOtherLinks = TRUE;
    linkName->NameLength = Dcb->MountPoint->Length;
    if (!AppendVarSizeOutputString(RequestContext->Irp, &linkName->Name,
                                   Dcb->MountPoint,
                                   /*UpdateInformationOnFailure=*/FALSE,
                                   /*FillSpaceWithPartialString=*/FALSE)) {
      DokanLogInfo(Logger,
                   L"Could not fit the suggested name in the output buffer.");
      status = STATUS_BUFFER_OVERFLOW;
    } else {
      DokanLogInfo(Logger, L"Returning suggested name: \"%wZ\"",
                   Dcb->MountPoint);
    }
  }
  ExReleaseResourceLite(&Dcb->Resource);
  KeLeaveCriticalRegion();
  return status;
}

// Caller must hold Dcb->Resource exclusively at PASSIVE_LEVEL in a critical
// region. Updates mountEntry->MountControl.MountPoint (following the documented
// Dcb->Resource -> MountPointListLock -> MOUNT_ENTRY.Resource lock order in
// dokan.h) before committing Dcb->MountPoint so an allocation failure leaves
// both unchanged and in sync.
static NTSTATUS UpdateDcbAndMountEntryMountPointLocked(
    _Inout_ PDokanDCB Dcb, _In_ const UNICODE_STRING *MountDevName,
    _Outptr_result_maybenull_ PUNICODE_STRING *OldMountPoint,
    _Out_ PBOOLEAN UpdatedMountEntry) {
  *OldMountPoint = NULL;
  *UpdatedMountEntry = FALSE;

  PUNICODE_STRING newMountPoint = DokanAllocDuplicateString(MountDevName);
  if (newMountPoint == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  PMOUNT_ENTRY mountEntry = FindMountEntryByName(
      Dcb->Global, Dcb->DiskDeviceName, /*ExclusiveLock=*/TRUE);
  if (mountEntry != NULL) {
    if (!DokanDuplicateUnicodeString(&mountEntry->MountControl.MountPoint,
                                     newMountPoint)) {
      ExReleaseResourceLite(&mountEntry->Resource);
      DokanFreeUnicodeString(newMountPoint);
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    *OldMountPoint = Dcb->MountPoint;
    Dcb->MountPoint = newMountPoint;
    Dcb->MountPointDetermined = TRUE;
    ExReleaseResourceLite(&mountEntry->Resource);
    *UpdatedMountEntry = TRUE;
    return STATUS_SUCCESS;
  }

  *OldMountPoint = Dcb->MountPoint;
  Dcb->MountPoint = newMountPoint;
  Dcb->MountPointDetermined = TRUE;
  return STATUS_SUCCESS;
}

static NTSTATUS HandleMountDevLinkCreated(__in PDEVICE_OBJECT DeviceObject,
                                          __in PDokanDCB Dcb,
                                          __in PUNICODE_STRING MountDevName,
                                          __in PDOKAN_LOGGER Logger) {
  // Invoked when a mount point gets assigned by the mount manager. Usually
  // it is the one we asked for, but not always; therefore we have to update
  // the data structures that are thus far presuming it's the one we asked
  // for.
  DokanLogInfo(Logger, L"Link created: \"%wZ\"", MountDevName);
  if (MountDevName->Length == 0) {
    DokanLogInfo(Logger, L"Link created with empty name; ignoring.");
    return STATUS_SUCCESS;
  }
  if (IsUnmountPending(DeviceObject)) {
    DokanLogInfo(Logger, L"Link created when unmount is pending; ignoring.");
    return STATUS_SUCCESS;
  }
  if (StartsWithVolumeGuidPrefix(MountDevName)) {
    if (MountDevName->Length > MAXIMUM_REPARSE_DATA_BUFFER_SIZE ||
        (MountDevName->Length & 1u) != 0) {
      return DokanLogError(
          Logger, STATUS_INVALID_PARAMETER,
          L"Volume GUID link name length %hu is invalid; rejecting.",
          MountDevName->Length);
    }
    NTSTATUS status = STATUS_SUCCESS;
    KeEnterCriticalRegion();
    ExAcquireResourceExclusiveLite(&Dcb->Resource, TRUE);
    if (Dcb->PersistentSymbolicLinkName == NULL) {
      Dcb->PersistentSymbolicLinkName = DokanAllocDuplicateString(MountDevName);
      if (Dcb->PersistentSymbolicLinkName == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
      }
    }
    ExReleaseResourceLite(&Dcb->Resource);
    KeLeaveCriticalRegion();
    return status;
  }
  if (!StartsWithDosDevicesPrefix(MountDevName)) {
    DokanLogInfo(Logger, L"Link name is not under DosDevices; ignoring.");
    return STATUS_SUCCESS;
  }
  if (MountDevName->Length > DOKAN_CORE_MAX_NUL_TERM_UTF16_BYTES) {
    return DokanLogError(
        Logger, STATUS_NAME_TOO_LONG,
        L"Mount point link name length %hu exceeds capacity; rejecting.",
        MountDevName->Length);
  }

  NTSTATUS status = STATUS_SUCCESS;
  BOOLEAN matched = FALSE;
  BOOLEAN updatedMountEntry = FALSE;
  PUNICODE_STRING oldMountPoint = NULL;

  KeEnterCriticalRegion();
  ExAcquireResourceExclusiveLite(&Dcb->Resource, TRUE);
  if (Dcb->MountPoint != NULL &&
      RtlEqualUnicodeString(Dcb->MountPoint, MountDevName,
                            /*CaseInsensitive=*/FALSE)) {
    Dcb->MountPointDetermined = TRUE;
    matched = TRUE;
  } else {
    status = UpdateDcbAndMountEntryMountPointLocked(
        Dcb, MountDevName, &oldMountPoint, &updatedMountEntry);
  }
  ExReleaseResourceLite(&Dcb->Resource);
  KeLeaveCriticalRegion();

  DokanFreeUnicodeString(oldMountPoint);
  if (matched) {
    DokanLogInfo(Logger, L"Link name matches the current one.");
  } else if (NT_SUCCESS(status) && !updatedMountEntry) {
    DokanLogInfo(Logger, L"Cannot find associated MountEntry to update.");
  }
  return status;
}

static NTSTATUS HandleMountDevLinkDeleted(__in PDokanDCB Dcb,
                                          __in_opt PDokanVCB Vcb,
                                          __in PUNICODE_STRING MountDevName,
                                          __in PDOKAN_LOGGER Logger) {
  // This is normally triggered by dokan-initiated unmounting, in which case
  // it is an uninteresting acknowledgement from the mount manager. That is
  // the case even for most edge cases like termination of the mounting
  // process. However, it can be triggered due to external deletion of the
  // mount point, in which case we trigger the actual unmounting from here.
  DokanLogInfo(Logger, L"Link deleted: \"%wZ\"", MountDevName);
  if (ReadAcquire8((CHAR const volatile *)&Dcb->UseMountManager) == FALSE ||
      ReadAcquire(&Dcb->Condition) >= DcbDismounting) {
    DokanLogInfo(Logger,
                 L"Mount manager is disabled for this device or dokan initiated"
                 L" deletion; ignoring.");
    return STATUS_SUCCESS;
  }

  BOOLEAN shouldRelease = FALSE;
  BOOLEAN wasEmpty = FALSE;
  KeEnterCriticalRegion();
  ExAcquireResourceSharedLite(&Dcb->Resource, TRUE);
  if (Dcb->MountPoint == NULL || Dcb->MountPoint->Length == 0) {
    shouldRelease = TRUE;
    wasEmpty = TRUE;
  } else if (RtlEqualUnicodeString(Dcb->MountPoint, MountDevName,
                                   /*CaseInsensitive=*/FALSE)) {
    shouldRelease = TRUE;
  } else {
    DokanLogInfo(Logger,
                 L"Ignoring deletion because device has different mount "
                 L"point: \"%wZ\"",
                 Dcb->MountPoint);
  }
  ExReleaseResourceLite(&Dcb->Resource);
  KeLeaveCriticalRegion();

  if (!shouldRelease) {
    return STATUS_SUCCESS;
  }
  if (wasEmpty) {
    DokanLogInfo(Logger,
                 L"Deleting the device even though it never had the mount "
                 L"point set.");
  }
  if (Vcb == NULL) {
    return STATUS_NO_SUCH_DEVICE;
  }
  // Defer off-thread because DiskDeviceControlWithLock holds Dcb->RemoveLock.
  DokanQueueDeferredRelease(Dcb);
  return STATUS_SUCCESS;
}

static NTSTATUS HandleStorageQueryProperty(__in PREQUEST_CONTEXT RequestContext,
                                           __in PDEVICE_OBJECT DeviceObject) {
  RequestContext->Irp->IoStatus.Information = 0;
  PSTORAGE_PROPERTY_QUERY query =
      (PSTORAGE_PROPERTY_QUERY)GetInputBuffer(RequestContext->Irp);
  if (query == NULL || GetProvidedInputSize(RequestContext->Irp) <
                           sizeof(STORAGE_PROPERTY_QUERY)) {
    return STATUS_BUFFER_TOO_SMALL;
  }

  // Snapshot input fields before PrepareOutputWithSize zeroes SystemBuffer
  // (IOCTL_STORAGE_QUERY_PROPERTY uses METHOD_BUFFERED).
  STORAGE_QUERY_TYPE queryType = query->QueryType;
  STORAGE_PROPERTY_ID propertyId = query->PropertyId;

  if (queryType == PropertyExistsQuery) {
    if (propertyId == StorageDeviceProperty) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "PropertyExistsQuery StorageDeviceProperty");
      return STATUS_SUCCESS;
    }
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "PropertyExistsQuery Unsupported PropertyId %d",
                       propertyId);
    return STATUS_NOT_SUPPORTED;
  }

  if (queryType != PropertyStandardQuery) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Unsupported query type %d", queryType);
    return STATUS_NOT_SUPPORTED;
  }

  if (propertyId != StorageDeviceProperty) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "PropertyStandardQuery Unsupported PropertyId %d",
                       propertyId);
    return STATUS_NOT_SUPPORTED;
  }

  DOKAN_LOG_FINE_IRP(RequestContext,
                     "PropertyStandardQuery StorageDeviceProperty");
  ULONG outputLength =
      RequestContext->IrpSp->Parameters.DeviceIoControl.OutputBufferLength;
  if (outputLength < sizeof(STORAGE_DESCRIPTOR_HEADER)) {
    return STATUS_BUFFER_TOO_SMALL;
  }

  if (outputLength >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
    PSTORAGE_DEVICE_DESCRIPTOR descriptor = NULL;
    if (!PREPARE_OUTPUT(RequestContext->Irp, descriptor,
                        /*SetInformationOnFailure=*/FALSE)) {
      return STATUS_BUFFER_TOO_SMALL;
    }
    descriptor->Version = sizeof(STORAGE_DEVICE_DESCRIPTOR);
    descriptor->Size = sizeof(STORAGE_DEVICE_DESCRIPTOR);
    descriptor->RemovableMedia =
        BooleanFlagOn(DeviceObject->Characteristics, FILE_REMOVABLE_MEDIA);
    descriptor->BusType = BusTypeVirtual;
    return STATUS_SUCCESS;
  }

  PSTORAGE_DESCRIPTOR_HEADER header = NULL;
  if (!PREPARE_OUTPUT(RequestContext->Irp, header,
                      /*SetInformationOnFailure=*/FALSE)) {
    return STATUS_BUFFER_TOO_SMALL;
  }
  header->Version = sizeof(STORAGE_DEVICE_DESCRIPTOR);
  header->Size = sizeof(STORAGE_DEVICE_DESCRIPTOR);
  return STATUS_SUCCESS;
}

NTSTATUS
DiskDeviceControl(__in PREQUEST_CONTEXT RequestContext,
                  __in PDEVICE_OBJECT DeviceObject) {
  PDokanDCB dcb;
  PDokanVCB vcb;
  NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
  DOKAN_INIT_LOGGER(logger, RequestContext->DeviceObject->DriverObject,
                    IRP_MJ_DEVICE_CONTROL);

  dcb = DeviceObject->DeviceExtension;

  if (GetIdentifierType(dcb) != DCB) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Device is not dcb so go out here");
    return STATUS_INVALID_PARAMETER;
  }

  if (IsDeletePending(DeviceObject)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Device object is pending for delete valid anymore");
    return STATUS_DEVICE_REMOVED;
  }

  ULONG ioControlCode =
      RequestContext->IrpSp->Parameters.DeviceIoControl.IoControlCode;
  BOOLEAN allowDuringDismount =
      (RequestContext->Vcb == NULL &&
       (ioControlCode == IOCTL_MOUNTDEV_QUERY_DEVICE_NAME ||
        ioControlCode == IOCTL_MOUNTDEV_QUERY_UNIQUE_ID ||
        ioControlCode == IOCTL_MOUNTDEV_LINK_DELETED));
  vcb = (PDokanVCB)ReadPointerAcquire((PVOID const volatile *)&dcb->Vcb);
  if (!allowDuringDismount && (ReadAcquire(&dcb->Condition) >= DcbDismounting ||
                               IsUnmountPendingVcb(vcb))) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Volume is unmounted so ignore dcb requests");
    return STATUS_NO_SUCH_DEVICE;
  }

  DOKAN_LOG_FINE_IRP(RequestContext, "Device name \"%wZ\"",
                     dcb->DiskDeviceName);

  switch (RequestContext->IrpSp->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_DISK_GET_DRIVE_GEOMETRY: {
      PDISK_GEOMETRY diskGeometry;
      if (!PREPARE_OUTPUT(RequestContext->Irp, diskGeometry,
                          /*SetInformationOnFailure=*/FALSE)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }
      DokanPopulateDiskGeometry(diskGeometry, dcb->SectorSize);
      status = STATUS_SUCCESS;
    } break;

    case IOCTL_DISK_GET_LENGTH_INFO: {
      PGET_LENGTH_INFORMATION getLengthInfo;
      if (!PREPARE_OUTPUT(RequestContext->Irp, getLengthInfo,
                          /*SetInformationOnFailure=*/FALSE)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }

      getLengthInfo->Length.QuadPart = 1024 * 1024 * 500;
      status = STATUS_SUCCESS;
    } break;

    case IOCTL_DISK_GET_DRIVE_LAYOUT: {
      PDRIVE_LAYOUT_INFORMATION layout;
      if (!PREPARE_OUTPUT(RequestContext->Irp, layout,
                          /*SetInformationOnFailure=*/FALSE)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }
      layout->PartitionCount = 1;
      layout->Signature = 1;
      DokanPopulatePartitionInfo(layout->PartitionEntry);
      status = STATUS_SUCCESS;
    } break;

    case IOCTL_DISK_GET_DRIVE_LAYOUT_EX: {
      PDRIVE_LAYOUT_INFORMATION_EX layoutEx;
      if (!PREPARE_OUTPUT(RequestContext->Irp, layoutEx,
                          /*SetInformationOnFailure=*/FALSE)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }
      layoutEx->PartitionStyle = PARTITION_STYLE_MBR;
      layoutEx->PartitionCount = 1;
      layoutEx->Mbr.Signature = 1;
      DokanPopulatePartitionInfoEx(layoutEx->PartitionEntry);
      status = STATUS_SUCCESS;
    } break;

    case IOCTL_DISK_GET_PARTITION_INFO: {
      PPARTITION_INFORMATION partitionInfo;
      if (!PREPARE_OUTPUT(RequestContext->Irp, partitionInfo,
                          /*SetInformationOnFailure=*/FALSE)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }
      DokanPopulatePartitionInfo(partitionInfo);
      status = STATUS_SUCCESS;
    } break;

    case IOCTL_DISK_GET_PARTITION_INFO_EX: {
      PPARTITION_INFORMATION_EX partitionInfo;
      if (!PREPARE_OUTPUT(RequestContext->Irp, partitionInfo,
                          /*SetInformationOnFailure=*/FALSE)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }
      DokanPopulatePartitionInfoEx(partitionInfo);
      status = STATUS_SUCCESS;
    } break;

    case IOCTL_DISK_IS_WRITABLE:
      status = IS_DEVICE_READ_ONLY(DeviceObject) ? STATUS_MEDIA_WRITE_PROTECTED
                                                 : STATUS_SUCCESS;
      break;

    case IOCTL_DISK_MEDIA_REMOVAL:
      status = STATUS_SUCCESS;
      break;

    case IOCTL_STORAGE_MEDIA_REMOVAL:
      status = STATUS_SUCCESS;
      break;

    case IOCTL_STORAGE_GET_HOTPLUG_INFO: {
      PSTORAGE_HOTPLUG_INFO hotplugInfo;
      if (!PREPARE_OUTPUT(RequestContext->Irp, hotplugInfo,
                          /*SetInformationOnFailure=*/FALSE)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }
      hotplugInfo->Size = sizeof(STORAGE_HOTPLUG_INFO);
      hotplugInfo->MediaRemovable = 1;
      hotplugInfo->MediaHotplug = 1;
      hotplugInfo->DeviceHotplug = 1;
      hotplugInfo->WriteCacheEnableOverride = 0;
      status = STATUS_SUCCESS;
    } break;

    case IOCTL_VOLUME_GET_GPT_ATTRIBUTES: {
      PVOLUME_GET_GPT_ATTRIBUTES_INFORMATION gptAttrInfo;
      if (!PREPARE_OUTPUT(RequestContext->Irp, gptAttrInfo,
                          /*SetInformationOnFailure=*/FALSE)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }
      // Set GPT read-only flag if device is not writable
      if (IS_DEVICE_READ_ONLY(DeviceObject)) {
        gptAttrInfo->GptAttributes = GPT_BASIC_DATA_ATTRIBUTE_READ_ONLY;
      }
      status = STATUS_SUCCESS;
    } break;

    case IOCTL_STORAGE_CHECK_VERIFY:
    case IOCTL_DISK_CHECK_VERIFY:
      status = STATUS_SUCCESS;
      break;

    case IOCTL_STORAGE_CHECK_VERIFY2:
      status = STATUS_SUCCESS;
      break;

    case IOCTL_STORAGE_QUERY_PROPERTY:
      status = HandleStorageQueryProperty(RequestContext, DeviceObject);
      break;

    case IOCTL_MOUNTDEV_QUERY_DEVICE_NAME: {
      // Note: GetVolumeNameForVolumeMountPoint, which wraps this function, may
      // return an error even if this returns success, if it doesn't match the
      // Mount Manager's cached data.
      PMOUNTDEV_NAME mountdevName;
      if (!PrepareOutputHelper(RequestContext->Irp, &mountdevName,
                               FIELD_OFFSET(MOUNTDEV_NAME, Name),
                               /*SetInformationOnFailure=*/TRUE)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }
      mountdevName->NameLength = dcb->DiskDeviceName->Length;
      if (AppendVarSizeOutputString(RequestContext->Irp, &mountdevName->Name,
                                    dcb->DiskDeviceName,
                                    /*UpdateInformationOnFailure=*/FALSE,
                                    /*FillSpaceWithPartialString=*/FALSE)) {
        status = STATUS_SUCCESS;
      } else {
        status = STATUS_BUFFER_OVERFLOW;
      }
    } break;

    case IOCTL_MOUNTDEV_QUERY_UNIQUE_ID: {
      PMOUNTDEV_UNIQUE_ID uniqueId;
      if (!PrepareOutputHelper(RequestContext->Irp, &uniqueId,
                               FIELD_OFFSET(MOUNTDEV_UNIQUE_ID, UniqueId),
                               /*SetInformationOnFailure=*/TRUE)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }

      uniqueId->UniqueIdLength = dcb->DiskDeviceName->Length;
      if (AppendVarSizeOutputString(RequestContext->Irp, &uniqueId->UniqueId,
                                    dcb->DiskDeviceName,
                                    /*UpdateInformationOnFailure=*/FALSE,
                                    /*FillSpaceWithPartialString=*/FALSE)) {
        status = STATUS_SUCCESS;
      } else {
        status = STATUS_BUFFER_OVERFLOW;
      }
    } break;

    case IOCTL_MOUNTDEV_QUERY_SUGGESTED_LINK_NAME:
      status =
          HandleMountDevQuerySuggestedLinkName(RequestContext, dcb, &logger);
      break;

    case IOCTL_MOUNTDEV_LINK_CREATED: {
      if (RequestContext->Irp->RequestorMode != KernelMode) {
        status = STATUS_ACCESS_DENIED;
        break;
      }
      PMOUNTDEV_NAME mountdevName = NULL;
      GET_IRP_MOUNTDEV_NAME_OR_BREAK(RequestContext->Irp, mountdevName);
      UNICODE_STRING mountdevNameString =
          DokanWrapUnicodeString(mountdevName->Name, mountdevName->NameLength);
      status = HandleMountDevLinkCreated(DeviceObject, dcb, &mountdevNameString,
                                         &logger);
    } break;

    case IOCTL_MOUNTDEV_LINK_DELETED: {
      if (RequestContext->Irp->RequestorMode != KernelMode) {
        status = STATUS_ACCESS_DENIED;
        break;
      }
      PMOUNTDEV_NAME mountdevName = NULL;
      GET_IRP_MOUNTDEV_NAME_OR_BREAK(RequestContext->Irp, mountdevName);
      UNICODE_STRING mountdevNameString =
          DokanWrapUnicodeString(mountdevName->Name, mountdevName->NameLength);
      status =
          HandleMountDevLinkDeleted(dcb, vcb, &mountdevNameString, &logger);
    } break;

    case IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS: {
      PVOLUME_DISK_EXTENTS volume;
      if (!PREPARE_OUTPUT(RequestContext->Irp, volume,
                          /*SetInformationOnFailure=*/FALSE)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }
      volume->NumberOfDiskExtents = 1;
      volume->Extents[0].DiskNumber = 0;
      volume->Extents[0].StartingOffset.QuadPart = 0;
      volume->Extents[0].ExtentLength.QuadPart = DOKAN_DEFAULT_DISK_SIZE;
      status = STATUS_SUCCESS;
    } break;

    case IOCTL_REDIR_QUERY_PATH_EX:
    case IOCTL_REDIR_QUERY_PATH:
      status = DokanHandleQueryPathIoctl(RequestContext, dcb);
      break;

    case IOCTL_STORAGE_GET_MEDIA_TYPES_EX: {
      PGET_MEDIA_TYPES mediaTypes = NULL;
      PDEVICE_MEDIA_INFO mediaInfo = NULL;  //&mediaTypes->MediaInfo[0];

      // We always return only one media type, so in our case it's a fixed-size
      // struct.
      if (!PREPARE_OUTPUT(RequestContext->Irp, mediaTypes,
                          /*SetInformationOnFailure=*/FALSE)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }

      mediaInfo = &mediaTypes->MediaInfo[0];
      mediaTypes->DeviceType = FILE_DEVICE_VIRTUAL_DISK;
      mediaTypes->MediaInfoCount = 1;

      PDISK_GEOMETRY diskGeometry = DokanAllocZero(sizeof(DISK_GEOMETRY));
      if (diskGeometry == NULL) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        break;
      }
      DokanPopulateDiskGeometry(diskGeometry, dcb->SectorSize);
      mediaInfo->DeviceSpecific.DiskInfo.MediaType =
          (STORAGE_MEDIA_TYPE)diskGeometry->MediaType;
      mediaInfo->DeviceSpecific.DiskInfo.NumberMediaSides = 1;
      mediaInfo->DeviceSpecific.DiskInfo.MediaCharacteristics =
          MEDIA_CURRENTLY_MOUNTED |
          (IS_DEVICE_READ_ONLY(DeviceObject)
               ? (MEDIA_READ_ONLY | MEDIA_WRITE_PROTECTED)
               : MEDIA_READ_WRITE);
      mediaInfo->DeviceSpecific.DiskInfo.Cylinders.QuadPart =
          diskGeometry->Cylinders.QuadPart;
      mediaInfo->DeviceSpecific.DiskInfo.TracksPerCylinder =
          diskGeometry->TracksPerCylinder;
      mediaInfo->DeviceSpecific.DiskInfo.SectorsPerTrack =
          diskGeometry->SectorsPerTrack;
      mediaInfo->DeviceSpecific.DiskInfo.BytesPerSector =
          diskGeometry->BytesPerSector;
      DokanFree(diskGeometry);
      status = STATUS_SUCCESS;
    } break;

    case IOCTL_STORAGE_GET_DEVICE_NUMBER: {
      PSTORAGE_DEVICE_NUMBER deviceNumber;
      if (!PREPARE_OUTPUT(RequestContext->Irp, deviceNumber,
                          /*SetInformationOnFailure=*/TRUE)) {
        status = STATUS_BUFFER_TOO_SMALL;
        break;
      }

      deviceNumber->DeviceType = FILE_DEVICE_VIRTUAL_DISK;
      if (vcb) {
        deviceNumber->DeviceType = vcb->DeviceObject->DeviceType;
      }

      deviceNumber->DeviceNumber = 0;  // Always one volume only per disk device
      deviceNumber->PartitionNumber = (ULONG)-1;  // Not partitionable

      status = STATUS_SUCCESS;
    } break;

    default:
      DOKAN_LOG_FINE_IRP(
          RequestContext, "Unsupported IoControlCode %x",
          RequestContext->IrpSp->Parameters.DeviceIoControl.IoControlCode);
      break;
  }

  return status;
}

// It is intentional to not use the Dcb from the RequestContext as this function
// is also used when passing down a DeviceObject in VolumeDeviceControl
NTSTATUS
DiskDeviceControlWithLock(__in PREQUEST_CONTEXT RequestContext,
                          __in PDEVICE_OBJECT DeviceObject) {
  PDokanDCB dcb;
  NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

  dcb = DeviceObject->DeviceExtension;

  if (dcb == NULL || GetIdentifierType(dcb) != DCB) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Device is not dcb so go out here");
    return STATUS_INVALID_PARAMETER;
  }

  status = IoAcquireRemoveLock(&dcb->RemoveLock, RequestContext->Irp);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "IoAcquireRemoveLock failed with %#x %s",
                       status, DokanGetNTSTATUSStr(status));
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  if (IsDeletePending(DeviceObject)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Device is deleted, so go out here");
    IoReleaseRemoveLock(&dcb->RemoveLock, RequestContext->Irp);
    return STATUS_NO_SUCH_DEVICE;
  }
  status = DiskDeviceControl(RequestContext, DeviceObject);

  IoReleaseRemoveLock(&dcb->RemoveLock, RequestContext->Irp);

  return status;
}

// Determines whether the given file object was obtained by opening the volume
// itself as opposed to a specific file.
BOOLEAN
IsVolumeOpen(__in PDokanVCB Vcb, __in PFILE_OBJECT FileObject) {
  return FileObject != NULL && FileObject->FsContext == &Vcb->VolumeFileHeader;
}

static ULONG GetVolumeMetricsPrefixSize(_In_ ULONG OutputBufferLength) {
  _Static_assert(sizeof(VOLUME_METRICS) == DOKAN_VOLUME_METRICS_V3_0_SIZE,
                 "Update GetVolumeMetricsPrefixSize for new VOLUME_METRICS "
                 "version");
  // Round down to the largest complete known VOLUME_METRICS version prefix.
  if (OutputBufferLength >= DOKAN_VOLUME_METRICS_V3_0_SIZE) {
    return DOKAN_VOLUME_METRICS_V3_0_SIZE;
  }
  return 0u;
}

NTSTATUS DokanGetVolumeMetrics(__in PREQUEST_CONTEXT RequestContext) {
  if (RequestContext->Vcb == NULL) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  const ULONG outLen = GetProvidedOutputSize(RequestContext->Irp);
  const ULONG copyLen = GetVolumeMetricsPrefixSize(outLen);
  if (copyLen == 0u) {
    RequestContext->Irp->IoStatus.Information = 0;
    return STATUS_BUFFER_TOO_SMALL;
  }
  PVOID outputBuffer = PrepareOutputWithSize(RequestContext->Irp, copyLen,
                                             /*SetInformationOnFailure=*/FALSE);
  if (outputBuffer == NULL) {
    RequestContext->Irp->IoStatus.Information = 0;
    return STATUS_BUFFER_TOO_SMALL;
  }
  VOLUME_METRICS snapshot;
  DokanVCBLockRO(RequestContext->Vcb);
  snapshot = RequestContext->Vcb->VolumeMetrics;
  snapshot.FsctlVolumeLabelCount = (ULONG64)InterlockedCompareExchange64(
      (LONG64 volatile *)&RequestContext->Vcb->VolumeMetrics
          .FsctlVolumeLabelCount,
      0, 0);
  DokanVCBUnlock(RequestContext->Vcb);
  snapshot.StructSize = copyLen;
  snapshot.Reserved = 0;
  RtlCopyMemory(outputBuffer, &snapshot, copyLen);
  RequestContext->Irp->IoStatus.Information = copyLen;
  return STATUS_SUCCESS;
}

NTSTATUS
VolumeDeviceControl(__in PREQUEST_CONTEXT RequestContext) {
  NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

  ULONG baseCode = DEVICE_TYPE_FROM_CTL_CODE(
      RequestContext->IrpSp->Parameters.DeviceIoControl.IoControlCode);
  switch (baseCode) {
    case IOCTL_STORAGE_BASE:
    case IOCTL_DISK_BASE:
    case FILE_DEVICE_NETWORK_FILE_SYSTEM:
      status = DiskDeviceControlWithLock(RequestContext,
                                         RequestContext->Dcb->DeviceObject);
      break;

    case MOUNTDEVCONTROLTYPE:
    case IOCTL_VOLUME_BASE:
      // Device control functions are only supposed to work on a volume handle.
      // Some win32 functions, like GetVolumePathName, rely on these operations
      // failing for file/directory handles. On the other hand, dokan issues its
      // custom operations on non-volume handles, so we can't do this check at
      // the top.
      if (!IsVolumeOpen(RequestContext->Vcb,
                       RequestContext->IrpSp->FileObject)) {
        status = STATUS_INVALID_PARAMETER;
        break;
      }
      status = DiskDeviceControlWithLock(RequestContext,
                                         RequestContext->Dcb->DeviceObject);
      break;

    default:
      DOKAN_LOG_FINE_IRP(
          RequestContext, "Unsupported IoControlCode %x",
          RequestContext->IrpSp->Parameters.DeviceIoControl.IoControlCode);
      break;
  }

  return status;
}

NTSTATUS
DokanDispatchDeviceControl(__in PREQUEST_CONTEXT RequestContext) {
  NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;

  DOKAN_LOG_IOCTL(
      RequestContext,
      RequestContext->IrpSp->Parameters.DeviceIoControl.IoControlCode,
      "DeviceControl");

  if (RequestContext->DeviceObject->DriverObject == NULL ||
      RequestContext->DeviceObject->ReferenceCount < 0) {
    return STATUS_DEVICE_DOES_NOT_EXIST;
  }

  if (RequestContext->DokanGlobal) {
    status = GlobalDeviceControl(RequestContext);
  } else if (RequestContext->Vcb) {
    status = VolumeDeviceControl(RequestContext);
  } else if (RequestContext->Dcb) {
    status =
        DiskDeviceControlWithLock(RequestContext, RequestContext->DeviceObject);
  }

  if (status != STATUS_PENDING && status != STATUS_INVALID_DEVICE_REQUEST) {
    if (IsDeletePending(RequestContext->DeviceObject)) {
      DOKAN_LOG_FINE_IRP(RequestContext, "DeviceObject is not longer valid.");
      status = STATUS_DEVICE_REMOVED;
      RequestContext->Irp->IoStatus.Information = 0;
    }
  }

  return status;
}
