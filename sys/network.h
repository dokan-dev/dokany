/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2026 Dokan Project Contributors
  Copyright (C) 2017 - 2025 Google, Inc.
  Copyright (C) 2015 - 2019 Adrien J. <liryna.stark@gmail.com> and Maxime C.
<maxime@islog.com> Copyright (C) 2007 - 2011 Hiroki Asakawa <info@dokan-dev.net>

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

#ifndef DOKAN_NETWORK_H_
#define DOKAN_NETWORK_H_

#include "dokan.h"

// Returns TRUE when network filesystem support is enabled at compile time and
// DeviceType is FILE_DEVICE_NETWORK_FILE_SYSTEM.
BOOLEAN DokanIsNetworkFileSystem(__in DEVICE_TYPE DeviceType);

// Validates a mount request against the compile-time network filesystem
// toggle in DokanEventStart (UNCName NUL-termination is checked
// unconditionally in DokanEventStart). Returns FALSE if EventStart requests
// DOKAN_NETWORK_FILE_SYSTEM when DOKAN_ENABLE_NETWORK_FS is 0.
BOOLEAN DokanValidateNetworkMountRequest(__in PEVENT_START EventStart,
                                         __in PDOKAN_LOGGER Logger);

// Registers the volume device with the Multiple UNC Provider (MUP) when
// network filesystem support is enabled, Dcb is a network volume, and
// Dcb->UNCName is non-empty. Pre-allocates Dcb->MupDeregisterWorkItem before
// calling FsRtlRegisterUncProvider and records the outcome in
// Dcb->MupRegisterStatus. Must be called at most once per DCB at PASSIVE_LEVEL
// with no locks held.
VOID DokanMaybeRegisterUncProvider(__in PDokanDCB Dcb);

// Deregisters the volume device from MUP during teardown without allocating
// memory when network filesystem support is enabled. Runs inline when already
// in the System process at PASSIVE_LEVEL with special kernel APCs enabled;
// otherwise queues the pre-allocated Dcb->MupDeregisterWorkItem and waits.
// Must be called at PASSIVE_LEVEL with no locks held.
VOID DokanMaybeDeregisterUncProvider(__in PDokanDCB Dcb);

// Handles IOCTL_REDIR_QUERY_PATH and IOCTL_REDIR_QUERY_PATH_EX from MUP.
// Returns STATUS_INVALID_DEVICE_REQUEST when network support is disabled, Dcb
// is not a network volume, Dcb->UNCName is empty, or the caller is not
// KernelMode at PASSIVE_LEVEL.
NTSTATUS DokanHandleQueryPathIoctl(__in PREQUEST_CONTEXT RequestContext,
                                   __in PDokanDCB Dcb);

// Strips Dcb->UNCName from FileName in place when network filesystem support
// is enabled, Dcb is a network volume, and Dcb->UNCName is non-empty.
VOID DokanStripUncPrefix(__in PDokanDCB Dcb,
                         _Inout_updates_bytes_(*FileNameLength + sizeof(WCHAR))
                             PWCHAR FileName,
                         __inout PULONG FileNameLength);

// Prepends the network device or UNC prefix to FILE_NAME_INFORMATION in
// FillNameInformation when Dcb is a network volume.
NTSTATUS DokanAppendNetworkNamePrefix(__in PREQUEST_CONTEXT RequestContext,
                                      __inout PFILE_NAME_INFORMATION NameInfo,
                                      __inout PCHAR *Dest);

#if DOKAN_ENABLE_NETWORK_FS
// Services FileNetworkPhysicalNameInformation in DokanDispatchQueryInformation.
// Caller must hold Fcb locked shared (DokanFCBLockRO).
NTSTATUS DokanQueryNetworkPhysicalName(__in PREQUEST_CONTEXT RequestContext,
                                       __in PDokanFCB Fcb);
#endif  // DOKAN_ENABLE_NETWORK_FS

// Forwards disk-device user FSCTLs arriving on a network redirector volume
// device object to DokanDiskUserFsRequest.
NTSTATUS DokanDispatchNetworkRedirectorFsctl(
    __in PREQUEST_CONTEXT RequestContext);

#endif  // DOKAN_NETWORK_H_
