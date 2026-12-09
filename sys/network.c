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

#include "network.h"

#include "util/irp_buffer_helper.h"
#include "util/str.h"

#if DOKAN_ENABLE_NETWORK_FS

static KSTART_ROUTINE DokanRegisterUncProvider;
static VOID DokanRegisterUncProvider(__in PVOID pDcb) {
  NTSTATUS status;
  PDokanDCB dcb = (PDokanDCB)pDcb;

  if (dcb->UNCName != NULL && dcb->UNCName->Length > 0) {
    status =
        FsRtlRegisterUncProvider(&(dcb->MupHandle), dcb->DiskDeviceName, FALSE);
    DOKAN_LOG_("FsRtlRegisterUncProvider %s", DokanGetNTSTATUSStr(status));
    if (!NT_SUCCESS(status)) {
      dcb->MupHandle = 0;
    }
  }
  PsTerminateSystemThread(STATUS_SUCCESS);
}

static KSTART_ROUTINE DokanDeregisterUncProvider;
static VOID DokanDeregisterUncProvider(__in PVOID pDcb) {
  PDokanDCB dcb = (PDokanDCB)pDcb;
  if (dcb->MupHandle) {
    FsRtlDeregisterUncProvider(dcb->MupHandle);
    dcb->MupHandle = 0;
  }
  PsTerminateSystemThread(STATUS_SUCCESS);
}

BOOLEAN DokanIsNetworkFileSystem(__in DEVICE_TYPE DeviceType) {
  return DeviceType == FILE_DEVICE_NETWORK_FILE_SYSTEM;
}

BOOLEAN DokanValidateNetworkMountRequest(__in PEVENT_START EventStart,
                                         __in PDOKAN_LOGGER Logger) {
  UNREFERENCED_PARAMETER(EventStart);
  UNREFERENCED_PARAMETER(Logger);
  return TRUE;
}

VOID DokanMaybeRegisterUncProvider(__in PDokanDCB Dcb) {
  if (DokanIsNetworkFileSystem(Dcb->VolumeDeviceType)) {
    RunAsSystem(DokanRegisterUncProvider, Dcb);
  }
}

VOID DokanMaybeDeregisterUncProvider(__in PDokanDCB Dcb) {
  if (DokanIsNetworkFileSystem(Dcb->VolumeDeviceType) && Dcb->MupHandle != 0) {
    // Run FsRtlDeregisterUncProvider in a System thread.
    RunAsSystem(DokanDeregisterUncProvider, Dcb);
  }
}

static NTSTATUS ExtractQueryPathInput(__in PREQUEST_CONTEXT RequestContext,
                                      __out PWCHAR *PathOut,
                                      __out PULONG PathLengthBytesOut) {
  *PathOut = NULL;
  *PathLengthBytesOut = 0;

  if (RequestContext->IrpSp->Parameters.DeviceIoControl.IoControlCode ==
      IOCTL_REDIR_QUERY_PATH) {
    PQUERY_PATH_REQUEST pathReq = NULL;
    GET_IRP_BUFFER_OR_RETURN(RequestContext->Irp, pathReq);

    DOKAN_LOG_FINE_IRP(RequestContext, "PathNameLength = %d",
                       pathReq->PathNameLength);
    DOKAN_LOG_FINE_IRP(RequestContext, "SecurityContext = %p",
                       pathReq->SecurityContext);
    DOKAN_LOG_FINE_IRP(RequestContext, "FilePathName = %.*ls",
                       (unsigned int)(pathReq->PathNameLength / sizeof(WCHAR)),
                       pathReq->FilePathName);

    *PathOut = pathReq->FilePathName;
    *PathLengthBytesOut = pathReq->PathNameLength;
    return STATUS_SUCCESS;
  }

  PQUERY_PATH_REQUEST_EX pathReqEx = NULL;
  GET_IRP_BUFFER_OR_RETURN(RequestContext->Irp, pathReqEx);

  DOKAN_LOG_FINE_IRP(RequestContext, "pSecurityContext = %p",
                     pathReqEx->pSecurityContext);
  DOKAN_LOG_FINE_IRP(RequestContext, "EaLength = %d", pathReqEx->EaLength);
  DOKAN_LOG_FINE_IRP(RequestContext, "pEaBuffer = %p", pathReqEx->pEaBuffer);
  DOKAN_LOG_FINE_IRP(RequestContext, "PathNameLength = %d",
                     pathReqEx->PathName.Length);
  DOKAN_LOG_FINE_IRP(RequestContext, "FilePathName = %.*ls",
                     (unsigned int)(pathReqEx->PathName.Length / sizeof(WCHAR)),
                     pathReqEx->PathName.Buffer);

  *PathOut = pathReqEx->PathName.Buffer;
  *PathLengthBytesOut = pathReqEx->PathName.Length;
  return STATUS_SUCCESS;
}

static NTSTATUS MatchUncQueryPath(_In_reads_bytes_opt_(PathLengthBytes)
                                      const WCHAR *Path,
                                  __in ULONG PathLengthBytes,
                                  __in const UNICODE_STRING *UncName) {
  if (Path == NULL || UncName->Buffer == NULL) {
    return STATUS_BAD_NETWORK_PATH;
  }

  ULONG pathChars = PathLengthBytes / sizeof(WCHAR);
  ULONG uncChars = UncName->Length / sizeof(WCHAR);
  BOOLEAN prefixOk = FALSE;

  if (PathLengthBytes >= UncName->Length) {
    prefixOk = (_wcsnicmp(Path, UncName->Buffer, uncChars) == 0);
  }

  ULONG i = 1;
  for (; i < pathChars && i < uncChars && !prefixOk; ++i) {
    if (_wcsnicmp(&Path[i], &UncName->Buffer[i], 1) != 0) {
      break;
    }
    if (i + 1 < uncChars) {
      prefixOk = (UncName->Buffer[i + 1] == L'\\');
    }
  }

  if (!prefixOk) {
    return STATUS_BAD_NETWORK_PATH;
  }

  for (; i < pathChars && i < uncChars && prefixOk; ++i) {
    if (_wcsnicmp(&Path[i], &UncName->Buffer[i], 1) != 0) {
      prefixOk = FALSE;
    }
  }

  if (!prefixOk) {
    return STATUS_BAD_NETWORK_NAME;
  }

  return STATUS_SUCCESS;
}

NTSTATUS DokanHandleQueryPathIoctl(__in PREQUEST_CONTEXT RequestContext,
                                   __in PDokanDCB Dcb) {
  if (Dcb->UNCName == NULL || Dcb->UNCName->Buffer == NULL ||
      Dcb->UNCName->Length == 0) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  if (RequestContext->Irp->RequestorMode != KernelMode) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }

  PWCHAR path = NULL;
  ULONG pathLengthBytes = 0;
  NTSTATUS status =
      ExtractQueryPathInput(RequestContext, &path, &pathLengthBytes);
  if (!NT_SUCCESS(status)) {
    RequestContext->Irp->IoStatus.Information = 0;
    return status;
  }

  status = MatchUncQueryPath(path, pathLengthBytes, Dcb->UNCName);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  PQUERY_PATH_RESPONSE pathResp = NULL;
  if (!PREPARE_OUTPUT(RequestContext->Irp, pathResp,
                      /*SetInformationOnFailure=*/FALSE)) {
    return STATUS_BUFFER_TOO_SMALL;
  }

  pathResp->LengthAccepted = Dcb->UNCName->Length;
  return STATUS_SUCCESS;
}

VOID DokanStripUncPrefix(__in PDokanDCB Dcb,
                         _Inout_updates_bytes_(*FileNameLength + sizeof(WCHAR))
                             PWCHAR FileName,
                         __inout PULONG FileNameLength) {
  if (Dcb->UNCName == NULL || Dcb->UNCName->Buffer == NULL ||
      Dcb->UNCName->Length < sizeof(WCHAR) ||
      *FileNameLength < Dcb->UNCName->Length || *FileNameLength > MAXUSHORT) {
    return;
  }

  ULONG origLength = *FileNameLength;
  UNICODE_STRING fileNameUS =
      DokanWrapUnicodeString(FileName, (USHORT)origLength);
  if (!RtlPrefixUnicodeString(Dcb->UNCName, &fileNameUS,
                              /*CaseInSensitive=*/TRUE)) {
    return;
  }

  ULONG newLength = origLength - Dcb->UNCName->Length;
  if (newLength == 0) {
    // origLength >= Dcb->UNCName->Length >= sizeof(WCHAR), so FileName holds
    // at least origLength + sizeof(WCHAR) >= 2 * sizeof(WCHAR) bytes.
    FileName[0] = L'\\';
    FileName[1] = L'\0';
    *FileNameLength = sizeof(WCHAR);
  } else {
    RtlMoveMemory(FileName, (PCHAR)FileName + Dcb->UNCName->Length, newLength);
    FileName[newLength / sizeof(WCHAR)] = L'\0';
    *FileNameLength = newLength;
  }
}

NTSTATUS DokanAppendNetworkNamePrefix(__in PREQUEST_CONTEXT RequestContext,
                                      __inout PFILE_NAME_INFORMATION NameInfo,
                                      __inout PCHAR *Dest) {
  if (!DokanIsNetworkFileSystem(RequestContext->Dcb->VolumeDeviceType)) {
    return STATUS_SUCCESS;
  }

  PUNICODE_STRING devicePath = (RequestContext->Dcb->UNCName != NULL &&
                                RequestContext->Dcb->UNCName->Length > 0)
                                   ? RequestContext->Dcb->UNCName
                                   : RequestContext->Dcb->DiskDeviceName;
  NameInfo->FileNameLength += devicePath->Length;

  if (!AppendVarSizeOutputString(RequestContext->Irp, *Dest, devicePath,
                                 /*UpdateInformationOnFailure=*/FALSE,
                                 /*FillSpaceWithPartialString=*/TRUE)) {
    return STATUS_BUFFER_OVERFLOW;
  }
  *Dest += devicePath->Length;
  return STATUS_SUCCESS;
}

NTSTATUS DokanQueryNetworkPhysicalName(__in PREQUEST_CONTEXT RequestContext,
                                       __in PDokanFCB Fcb) {
  // This info class is generally not worth passing to the DLL. It will be
  // filled in with info that is accessible to the driver.
  PFILE_NETWORK_PHYSICAL_NAME_INFORMATION netInfo;
  if (!PrepareOutputHelper(
          RequestContext->Irp, &netInfo,
          FIELD_OFFSET(FILE_NETWORK_PHYSICAL_NAME_INFORMATION, FileName),
          /*SetInformationOnFailure=*/FALSE)) {
    return STATUS_BUFFER_OVERFLOW;
  }

  if (!AppendVarSizeOutputString(RequestContext->Irp, &netInfo->FileName,
                                 &Fcb->FileName,
                                 /*UpdateInformationOnFailure=*/FALSE,
                                 /*FillSpaceWithPartialString=*/FALSE)) {
    return STATUS_BUFFER_OVERFLOW;
  }
  return STATUS_SUCCESS;
}

NTSTATUS DokanDispatchNetworkRedirectorFsctl(
    __in PREQUEST_CONTEXT RequestContext) {
  // Forward disk-device FSCTLs that arrive on the network redirector volume
  // device object to DokanDiskUserFsRequest.
  if (RequestContext->Dcb != NULL &&
      DokanIsNetworkFileSystem(RequestContext->Dcb->VolumeDeviceType)) {
    return DokanDiskUserFsRequest(RequestContext);
  }
  return STATUS_INVALID_DEVICE_REQUEST;
}

#else  // !DOKAN_ENABLE_NETWORK_FS

BOOLEAN DokanIsNetworkFileSystem(__in DEVICE_TYPE DeviceType) {
  UNREFERENCED_PARAMETER(DeviceType);
  return FALSE;
}

BOOLEAN DokanValidateNetworkMountRequest(__in PEVENT_START EventStart,
                                         __in PDOKAN_LOGGER Logger) {
  if (EventStart->DeviceType == DOKAN_NETWORK_FILE_SYSTEM) {
    DokanLogInfo(
        Logger,
        L"Network filesystem support is disabled in this driver build.");
    return FALSE;
  }
  return TRUE;
}

VOID DokanMaybeRegisterUncProvider(__in PDokanDCB Dcb) {
  UNREFERENCED_PARAMETER(Dcb);
}

VOID DokanMaybeDeregisterUncProvider(__in PDokanDCB Dcb) {
  UNREFERENCED_PARAMETER(Dcb);
}

NTSTATUS DokanHandleQueryPathIoctl(__in PREQUEST_CONTEXT RequestContext,
                                   __in PDokanDCB Dcb) {
  UNREFERENCED_PARAMETER(RequestContext);
  UNREFERENCED_PARAMETER(Dcb);
  return STATUS_INVALID_DEVICE_REQUEST;
}

VOID DokanStripUncPrefix(__in PDokanDCB Dcb,
                         _Inout_updates_bytes_(*FileNameLength + sizeof(WCHAR))
                             PWCHAR FileName,
                         __inout PULONG FileNameLength) {
  UNREFERENCED_PARAMETER(Dcb);
  UNREFERENCED_PARAMETER(FileName);
  UNREFERENCED_PARAMETER(FileNameLength);
}

NTSTATUS DokanAppendNetworkNamePrefix(__in PREQUEST_CONTEXT RequestContext,
                                      __inout PFILE_NAME_INFORMATION NameInfo,
                                      __inout PCHAR *Dest) {
  UNREFERENCED_PARAMETER(RequestContext);
  UNREFERENCED_PARAMETER(NameInfo);
  UNREFERENCED_PARAMETER(Dest);
  return STATUS_SUCCESS;
}

NTSTATUS DokanDispatchNetworkRedirectorFsctl(
    __in PREQUEST_CONTEXT RequestContext) {
  UNREFERENCED_PARAMETER(RequestContext);
  return STATUS_INVALID_DEVICE_REQUEST;
}

#endif  // DOKAN_ENABLE_NETWORK_FS
