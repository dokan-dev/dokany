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

#ifndef MOUNTMGR_H_
#define MOUNTMGR_H_

#include "../dokan.h"

#include <mountmgr.h>

// Notify MountManager that a MountPoint created outside the AutoMount workflow
// was linked to or unlinked from its persistent symlink. When MountPoint is
// NULL, Dcb->MountPoint is read under Dcb->Resource.
NTSTATUS DokanSendVolumeMountPoint(__in PDokanDCB Dcb,
                                   __in_opt const UNICODE_STRING *MountPoint,
                                   BOOLEAN Create);

//  Query the AutoMount property state.
NTSTATUS DokanQueryAutoMount(PBOOLEAN State);

// Change the AutoMount property.
// Disabling AutoMount will make MountManage to not ask for a drive letter
// suggestion and assign the one we suggested or another one.
NTSTATUS DokanSendAutoMount(BOOLEAN State);

// Notify a new device arrived and is available to be registered.
NTSTATUS DokanSendVolumeArrivalNotification(PUNICODE_STRING DeviceName);

// Notify MountManager that a previously arrived non-PnP device was removed so
// its in-memory device record is released (issued on Windows 10 2004, build
// 19041+, and later; returns STATUS_NOT_SUPPORTED on older builds).
NTSTATUS DokanSendVolumeRemovalNotification(PUNICODE_STRING DeviceName);

// Sends a control code directly to the MountManager.
// Callers must run at PASSIVE_LEVEL with special kernel APCs enabled (critical
// regions are permitted); this also applies to all wrappers in this header.
NTSTATUS
DokanSendIoContlToMountManager(__in ULONG IoControlCode,
                               __in_opt PVOID InputBuffer, __in ULONG Length,
                               __out PVOID OutputBuffer,
                               __in ULONG OutputLength);

// Inform MountManager of the directory MountPoint linked to or unlinked from
// the persistent volume. Pass a snapshotted MountPoint when matching a prior
// reparse-point FSCTL, or NULL to read Dcb->MountPoint under Dcb->Resource.
VOID NotifyDirectoryMountPointCreated(
    __in PDokanDCB Dcb, __in_opt const UNICODE_STRING *MountPoint);
VOID NotifyDirectoryMountPointDeleted(
    __in PDokanDCB Dcb, __in_opt const UNICODE_STRING *MountPoint);

// Explicitly request mount manager to create a specific mount point for the
// DeviceName. It is outside the volume arrival notification workflow.
NTSTATUS
DokanSendVolumeCreatePoint(__in PDRIVER_OBJECT DriverObject,
                           __in PUNICODE_STRING DeviceName,
                           __in PUNICODE_STRING MountPoint);

// Request mount manager to delete a specific mount point attached to the
// DeviceName, or all mount points for DeviceName when MountPoint is NULL or
// empty. At least one of MountPoint or DeviceName must be non-empty.
NTSTATUS
DokanSendVolumeDeletePoints(_In_opt_ PUNICODE_STRING MountPoint,
                            _In_opt_ PUNICODE_STRING DeviceName);

#endif  // MOUNTMGR_H_
