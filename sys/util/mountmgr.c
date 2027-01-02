/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2025 Google, Inc.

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

#include "mountmgr.h"

NTSTATUS
DokanSendIoContlToMountManager(__in ULONG IoControlCode,
                               __in_opt PVOID InputBuffer, __in ULONG Length,
                               __out PVOID OutputBuffer,
                               __in ULONG OutputLength) {
  NTSTATUS status;
  UNICODE_STRING mountManagerName;
  PFILE_OBJECT mountFileObject;
  PDEVICE_OBJECT mountDeviceObject;
  PIRP irp;
  KEVENT driverEvent;
  IO_STATUS_BLOCK iosb = {0};

  // IoGetDeviceObjectPointer and IoBuildDeviceIoControlRequest completion
  // require PASSIVE_LEVEL with special kernel APCs enabled (critical regions
  // from KeEnterCriticalRegion / FsRtlEnterFileSystem remain allowed).
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled());

  RtlInitUnicodeString(&mountManagerName, MOUNTMGR_DEVICE_NAME);

  status = IoGetDeviceObjectPointer(&mountManagerName, FILE_READ_ATTRIBUTES,
                                    &mountFileObject, &mountDeviceObject);

  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("IoGetDeviceObjectPointer failed: 0x%x %s", status,
              DokanGetNTSTATUSStr(status));
    return status;
  }

  KeInitializeEvent(&driverEvent, NotificationEvent, FALSE);

  DOKAN_LOG_("Build Irp for IoControlCode=%s", DokanGetIoctlStr(IoControlCode));
  irp = IoBuildDeviceIoControlRequest(IoControlCode, mountDeviceObject,
                                      InputBuffer, Length, OutputBuffer,
                                      OutputLength, FALSE, &driverEvent, &iosb);

  if (irp == NULL) {
    ObDereferenceObject(mountFileObject);
    DOKAN_LOG("IoBuildDeviceIoControlRequest failed");
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  status = IoCallDriver(mountDeviceObject, irp);

  if (status == STATUS_PENDING) {
    DOKAN_LOG_("IoCallDriver IoControlCode=%s pending",
               DokanGetIoctlStr(IoControlCode));
    KeWaitForSingleObject(&driverEvent, Executive, KernelMode, FALSE, NULL);
    // Only read iosb.Status after STATUS_PENDING: on a synchronous (non-pended)
    // NT_ERROR completion the I/O Manager does not write UserIosb or signal
    // UserEvent, so IoCallDriver's return value is the final status.
    status = iosb.Status;
  }

  ObDereferenceObject(mountFileObject);
  // Don't dereference mountDeviceObject, mountFileObject is enough

  DOKAN_LOG_("IoCallDriver %s IoControlCode=%s", DokanGetNTSTATUSStr(status),
             DokanGetIoctlStr(IoControlCode));

  return status;
}

NTSTATUS DokanSendVolumeMountPoint(__in PDokanDCB Dcb,
                                   __in_opt const UNICODE_STRING *MountPoint,
                                   BOOLEAN Create) {
  NTSTATUS status = STATUS_SUCCESS;
  PMOUNTMGR_VOLUME_MOUNT_POINT volumMountPoint = NULL;
  ULONG length = 0;

  KeEnterCriticalRegion();
  ExAcquireResourceSharedLite(&Dcb->Resource, TRUE);
  const UNICODE_STRING *sourceMountPoint =
      (MountPoint != NULL) ? MountPoint : Dcb->MountPoint;
  if (sourceMountPoint == NULL || sourceMountPoint->Buffer == NULL ||
      Dcb->PersistentSymbolicLinkName == NULL ||
      Dcb->PersistentSymbolicLinkName->Buffer == NULL) {
    status = STATUS_INVALID_PARAMETER;
  } else if (Dcb->PersistentSymbolicLinkName->Length >
             MAXUSHORT - sizeof(MOUNTMGR_VOLUME_MOUNT_POINT)) {
    DOKAN_LOG(
        "TargetVolumeName exceeds MOUNTMGR_VOLUME_MOUNT_POINT offset limit");
    status = STATUS_INTEGER_OVERFLOW;
  } else {
    length = sizeof(MOUNTMGR_VOLUME_MOUNT_POINT) + sourceMountPoint->Length +
             Dcb->PersistentSymbolicLinkName->Length;
    volumMountPoint = DokanAllocZero(length);
    if (volumMountPoint == NULL) {
      DOKAN_LOG("Can't allocate MOUNTMGR_VOLUME_MOUNT_POINT");
      status = STATUS_INSUFFICIENT_RESOURCES;
    } else {
      // IOCTL_MOUNTMGR_VOLUME_MOUNT_POINT_*
      // TargetVolumeName (PersistentSymbolicLinkName):
      // \??\Volume{71c74232-886a-11ea-870b-5cf37092b67e}
      // SourceVolumeName: \DosDevices\C:\foo
      // Pack TargetVolumeName first (matching DokanSendVolumeCreatePoint): it
      // is even-length and capped at MAXIMUM_REPARSE_DATA_BUFFER_SIZE, whereas
      // a normalized SourceVolumeName can reach 65532 bytes (32754 raw WCHARs,
      // openable on NTFS via \??\C:\...) and would overflow the second USHORT
      // offset at 65528..65532 bytes if placed first.
      volumMountPoint->TargetVolumeNameOffset =
          sizeof(MOUNTMGR_VOLUME_MOUNT_POINT);
      volumMountPoint->TargetVolumeNameLength =
          Dcb->PersistentSymbolicLinkName->Length;
      RtlCopyMemory(
          (PCHAR)volumMountPoint + volumMountPoint->TargetVolumeNameOffset,
          Dcb->PersistentSymbolicLinkName->Buffer,
          volumMountPoint->TargetVolumeNameLength);
      volumMountPoint->SourceVolumeNameOffset =
          (USHORT)(volumMountPoint->TargetVolumeNameOffset +
                   volumMountPoint->TargetVolumeNameLength);
      volumMountPoint->SourceVolumeNameLength = sourceMountPoint->Length;
      RtlCopyMemory(
          (PCHAR)volumMountPoint + volumMountPoint->SourceVolumeNameOffset,
          sourceMountPoint->Buffer, volumMountPoint->SourceVolumeNameLength);
    }
  }
  ExReleaseResourceLite(&Dcb->Resource);
  KeLeaveCriticalRegion();

  if (!NT_SUCCESS(status)) {
    return status;
  }

  status = DokanSendIoContlToMountManager(
      Create ? IOCTL_MOUNTMGR_VOLUME_MOUNT_POINT_CREATED
             : IOCTL_MOUNTMGR_VOLUME_MOUNT_POINT_DELETED,
      volumMountPoint, length, NULL, 0);

  DokanFree(volumMountPoint);
  return status;
}

VOID NotifyDirectoryMountPointCreated(
    __in PDokanDCB Dcb, __in_opt const UNICODE_STRING *MountPoint) {
  DokanSendVolumeMountPoint(Dcb, MountPoint, /*Create*/ TRUE);
}

VOID NotifyDirectoryMountPointDeleted(
    __in PDokanDCB Dcb, __in_opt const UNICODE_STRING *MountPoint) {
  DokanSendVolumeMountPoint(Dcb, MountPoint, /*Create*/ FALSE);
}

#ifndef IOCTL_MOUNTMGR_VOLUME_REMOVAL_NOTIFICATION
// Declared in WDK mountmgr.h under NTDDI_WIN10_RS5 (build 17763), though
// issuance is gated on build 19041+ via g_SupportsMountMgrVolumeRemoval
// because Server 2019 (17763.3650) does not release manually registered
// non-PnP records. Mirror the official code here because the driver targets
// NTDDI_VERSION=0x0A000000 for Server 2016 compatibility.
#define IOCTL_MOUNTMGR_VOLUME_REMOVAL_NOTIFICATION \
  CTL_CODE(MOUNTMGRCONTROLTYPE, 22, METHOD_BUFFERED, FILE_READ_ACCESS)
#endif

static NTSTATUS SendMountManagerTargetName(__in ULONG IoControlCode,
                                           __in PUNICODE_STRING DeviceName) {
  NTSTATUS status;
  PMOUNTMGR_TARGET_NAME targetName;
  ULONG length;

  if (DeviceName == NULL || DeviceName->Buffer == NULL ||
      DeviceName->Length == 0) {
    return STATUS_INVALID_PARAMETER;
  }

  length = FIELD_OFFSET(MOUNTMGR_TARGET_NAME, DeviceName) + DeviceName->Length;
  targetName = DokanAllocZero(length);

  if (targetName == NULL) {
    DOKAN_LOG("Can't allocate MOUNTMGR_TARGET_NAME");
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  targetName->DeviceNameLength = DeviceName->Length;
  RtlCopyMemory(targetName->DeviceName, DeviceName->Buffer, DeviceName->Length);

  status = DokanSendIoContlToMountManager(IoControlCode, targetName, length,
                                          NULL, 0);

  DokanFree(targetName);
  return status;
}

NTSTATUS
DokanSendVolumeArrivalNotification(PUNICODE_STRING DeviceName) {
  return SendMountManagerTargetName(IOCTL_MOUNTMGR_VOLUME_ARRIVAL_NOTIFICATION,
                                    DeviceName);
}

NTSTATUS
DokanSendVolumeRemovalNotification(PUNICODE_STRING DeviceName) {
  if (!g_SupportsMountMgrVolumeRemoval) {
    return STATUS_NOT_SUPPORTED;
  }
  return SendMountManagerTargetName(IOCTL_MOUNTMGR_VOLUME_REMOVAL_NOTIFICATION,
                                    DeviceName);
}

#define DOKAN_MOUNTMGR_DELETE_POINTS_INITIAL_EXTRA 1024u
#define DOKAN_MOUNTMGR_DELETE_POINTS_MAX_OUTPUT (1u << 20)
#define DOKAN_MOUNTMGR_DELETE_POINTS_MAX_ATTEMPTS 4u

static BOOLEAN IsValidOptionalMountMgrString(
    _In_opt_ const UNICODE_STRING *Str) {
  if (Str == NULL) {
    return TRUE;
  }
  return (BOOLEAN)(!((Str->Length > 0 && Str->Buffer == NULL) ||
                     Str->Length > Str->MaximumLength ||
                     (Str->Length % sizeof(WCHAR)) != 0));
}

// Note that invoking this with a drive letter MountPoint and no DeviceName has
// the weird side-effect of inserting a mount manager database record telling it
// to never in the future auto-assign a drive letter to the thing currently
// using that drive letter.
NTSTATUS
DokanSendVolumeDeletePoints(_In_opt_ PUNICODE_STRING MountPoint,
                            _In_opt_ PUNICODE_STRING DeviceName) {
  if (!IsValidOptionalMountMgrString(MountPoint) ||
      !IsValidOptionalMountMgrString(DeviceName)) {
    return STATUS_INVALID_PARAMETER;
  }
  const BOOLEAN hasMountPoint =
      (BOOLEAN)(MountPoint != NULL && MountPoint->Length > 0 &&
                MountPoint->Buffer != NULL);
  const BOOLEAN hasDeviceName =
      (BOOLEAN)(DeviceName != NULL && DeviceName->Length > 0 &&
                DeviceName->Buffer != NULL);
  if (!hasMountPoint && !hasDeviceName) {
    return STATUS_INVALID_PARAMETER;
  }

  ULONG length = sizeof(MOUNTMGR_MOUNT_POINT);
  if (hasMountPoint) {
    length += MountPoint->Length;
  }
  if (hasDeviceName) {
    length += DeviceName->Length;
  }
  PMOUNTMGR_MOUNT_POINT point = DokanAllocZero(length);
  if (point == NULL) {
    DOKAN_LOG("Can't allocate MOUNTMGR_MOUNT_POINT");
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  ULONG nextStringOffset = sizeof(MOUNTMGR_MOUNT_POINT);
  if (hasMountPoint) {
    DOKAN_LOG_("MountPoint: \"%wZ\"", MountPoint);
    point->SymbolicLinkNameOffset = nextStringOffset;
    point->SymbolicLinkNameLength = MountPoint->Length;
    nextStringOffset =
        point->SymbolicLinkNameOffset + point->SymbolicLinkNameLength;
    RtlCopyMemory((PCHAR)point + point->SymbolicLinkNameOffset,
                  MountPoint->Buffer, MountPoint->Length);
  }
  if (hasDeviceName) {
    DOKAN_LOG_("DeviceName:\"%wZ\"", DeviceName);
    point->DeviceNameOffset = nextStringOffset;
    point->DeviceNameLength = DeviceName->Length;
    RtlCopyMemory((PCHAR)point + point->DeviceNameOffset, DeviceName->Buffer,
                  DeviceName->Length);
  }

  NTSTATUS status = STATUS_INSUFFICIENT_RESOURCES;
  ULONG olength = sizeof(MOUNTMGR_MOUNT_POINTS) +
                  DOKAN_MOUNTMGR_DELETE_POINTS_INITIAL_EXTRA;
  PMOUNTMGR_MOUNT_POINTS deletedPoints = NULL;
  for (ULONG attempt = 0; attempt < DOKAN_MOUNTMGR_DELETE_POINTS_MAX_ATTEMPTS;
       ++attempt) {
    deletedPoints = DokanAllocZero(olength);
    if (deletedPoints == NULL) {
      DOKAN_LOG("Can't allocate PMOUNTMGR_MOUNT_POINTS");
      status = STATUS_INSUFFICIENT_RESOURCES;
      break;
    }

    status = DokanSendIoContlToMountManager(IOCTL_MOUNTMGR_DELETE_POINTS, point,
                                            length, deletedPoints, olength);
    if (status != STATUS_BUFFER_OVERFLOW) {
      break;
    }
    const ULONG requiredSize = deletedPoints->Size;
    if (attempt + 1u >= DOKAN_MOUNTMGR_DELETE_POINTS_MAX_ATTEMPTS ||
        requiredSize <= olength ||
        requiredSize > DOKAN_MOUNTMGR_DELETE_POINTS_MAX_OUTPUT) {
      DOKAN_LOG_(
          "IOCTL_MOUNTMGR_DELETE_POINTS overflow not retried (attempt=%lu "
          "olength=%lu required=%lu)",
          attempt + 1u, olength, requiredSize);
      break;
    }
    DokanFree(deletedPoints);
    deletedPoints = NULL;
    olength = requiredSize;
  }

  if (deletedPoints != NULL) {
    DokanFree(deletedPoints);
  }
  DokanFree(point);
  return status;
}

NTSTATUS
DokanSendVolumeCreatePoint(__in PDRIVER_OBJECT DriverObject,
                           __in PUNICODE_STRING DeviceName,
                           __in PUNICODE_STRING MountPoint) {
  NTSTATUS status;
  PMOUNTMGR_CREATE_POINT_INPUT point;
  ULONG length;
  DOKAN_INIT_LOGGER(logger, DriverObject, IRP_MJ_FILE_SYSTEM_CONTROL);
  DokanLogInfo(&logger, L"Creating mount point: \"%wZ\" for device name: \"%wZ\".",
               MountPoint, DeviceName);

  if (DeviceName->Length > MAXUSHORT - sizeof(MOUNTMGR_CREATE_POINT_INPUT)) {
    return DokanLogError(
        &logger, STATUS_INTEGER_OVERFLOW,
        L"Device name exceeds MOUNTMGR_CREATE_POINT_INPUT offset limit.");
  }

  length = sizeof(MOUNTMGR_CREATE_POINT_INPUT) + MountPoint->Length +
           DeviceName->Length;
  point = DokanAllocZero(length);
  if (point == NULL) {
    return DokanLogError(&logger, STATUS_INSUFFICIENT_RESOURCES,
                         L"Failed to allocate MOUNTMGR_CREATE_POINT_INPUT.");
  }

  point->DeviceNameOffset = sizeof(MOUNTMGR_CREATE_POINT_INPUT);
  point->DeviceNameLength = DeviceName->Length;
  RtlCopyMemory((PCHAR)point + point->DeviceNameOffset, DeviceName->Buffer,
                DeviceName->Length);

  point->SymbolicLinkNameOffset =
      (USHORT)(point->DeviceNameOffset + point->DeviceNameLength);
  point->SymbolicLinkNameLength = MountPoint->Length;
  RtlCopyMemory((PCHAR)point + point->SymbolicLinkNameOffset,
                MountPoint->Buffer, MountPoint->Length);

  status = DokanSendIoContlToMountManager(IOCTL_MOUNTMGR_CREATE_POINT, point,
                                          length, NULL, 0);

  if (NT_SUCCESS(status)) {
    DokanLogInfo(&logger, L"IOCTL_MOUNTMGR_CREATE_POINT succeeded.");
  } else {
    DokanLogError(&logger, status, L"IOCTL_MOUNTMGR_CREATE_POINT failed.");
  }

  DokanFree(point);

  return status;
}

NTSTATUS DokanQueryAutoMount(PBOOLEAN State) {
  NTSTATUS status;
  MOUNTMGR_QUERY_AUTO_MOUNT queryAutoMount = {0};

  status =
      DokanSendIoContlToMountManager(IOCTL_MOUNTMGR_QUERY_AUTO_MOUNT, NULL, 0,
                                     &queryAutoMount, sizeof(queryAutoMount));
  if (NT_SUCCESS(status)) {
    DOKAN_LOG_("CurrentState: %d", queryAutoMount.CurrentState);
    *State = queryAutoMount.CurrentState;
  }

  return status;
}

NTSTATUS DokanSendAutoMount(BOOLEAN State) {
  NTSTATUS status;
  MOUNTMGR_SET_AUTO_MOUNT setAutoMount;

  setAutoMount.NewState = State;
  DOKAN_LOG_("State %d", setAutoMount.NewState);
  status = DokanSendIoContlToMountManager(IOCTL_MOUNTMGR_SET_AUTO_MOUNT,
                                          &setAutoMount, sizeof(setAutoMount),
                                          NULL, 0);
  return status;
}
