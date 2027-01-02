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

#include "core/path_rules.h"
#include "core/wire_validate.h"
#include "util/irp_buffer_helper.h"
#include "util/str.h"

#if DOKAN_ENABLE_NETWORK_FS

typedef struct _DOKAN_MUP_REGISTER_CONTEXT {
  PDokanDCB Dcb;
  NTSTATUS Status;
  BOOLEAN Ran;
} DOKAN_MUP_REGISTER_CONTEXT, *PDOKAN_MUP_REGISTER_CONTEXT;

typedef struct _DOKAN_MUP_DEREGISTER_CONTEXT {
  PDOKAN_GLOBAL DokanGlobal;
  HANDLE MupHandle;
  KEVENT DoneEvent;
} DOKAN_MUP_DEREGISTER_CONTEXT, *PDOKAN_MUP_DEREGISTER_CONTEXT;

static KSTART_ROUTINE DokanRegisterUncProvider;
static VOID DokanRegisterUncProvider(__in PVOID Context) {
  PDOKAN_MUP_REGISTER_CONTEXT ctx = (PDOKAN_MUP_REGISTER_CONTEXT)Context;
  PDokanDCB dcb = ctx->Dcb;
  HANDLE mupHandle = NULL;

  ctx->Status =
      FsRtlRegisterUncProvider(&mupHandle, dcb->DiskDeviceName, FALSE);
  DOKAN_LOG_("FsRtlRegisterUncProvider %s", DokanGetNTSTATUSStr(ctx->Status));
  dcb->MupHandle = NT_SUCCESS(ctx->Status) ? mupHandle : NULL;
  ctx->Ran = TRUE;
  PsTerminateSystemThread(STATUS_SUCCESS);
}

static IO_WORKITEM_ROUTINE_EX DokanDeregisterUncProviderWorkItem;
static VOID DokanDeregisterUncProviderWorkItem(_In_ PVOID IoObject,
                                               _In_opt_ PVOID Context,
                                               _In_ PIO_WORKITEM IoWorkItem) {
  UNREFERENCED_PARAMETER(IoObject);
  PDOKAN_MUP_DEREGISTER_CONTEXT ctx = (PDOKAN_MUP_DEREGISTER_CONTEXT)Context;
  IoFreeWorkItem(IoWorkItem);
  if (ctx == NULL) {
    ASSERT(FALSE);
    return;
  }
  PDOKAN_GLOBAL dokanGlobal = ctx->DokanGlobal;
  HANDLE mupHandle = ctx->MupHandle;
  FsRtlDeregisterUncProvider(mupHandle);
  // DoneEvent is the final touch of the waiter's stack-allocated ctx; once
  // signaled, the waiter may return immediately.
  KeSetEvent(&ctx->DoneEvent, IO_NO_INCREMENT, FALSE);
  DokanReleaseWorkItemRef(dokanGlobal);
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
  if (!DokanIsNetworkFileSystem(Dcb->VolumeDeviceType)) {
    return;
  }
  if (Dcb->UNCName == NULL || Dcb->UNCName->Length == 0) {
    WriteRelease((LONG volatile *)&Dcb->MupRegisterStatus, STATUS_SUCCESS);
    return;
  }

  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
  ASSERT(Dcb->MupHandle == NULL);
  ASSERT(Dcb->MupDeregisterWorkItem == NULL);
  DOKAN_INIT_LOGGER(logger, Dcb->DriverObject, IRP_MJ_FILE_SYSTEM_CONTROL);

  // Pre-allocate the deregistration work item before registering with MUP so
  // teardown cannot leak MupHandle (or block FSCTL_UNLOAD) under low memory.
  PIO_WORKITEM workItem = IoAllocateWorkItem(Dcb->DeviceObject);
  if (workItem == NULL) {
    Dcb->MupHandle = NULL;
    WriteRelease((LONG volatile *)&Dcb->MupRegisterStatus,
                 STATUS_INSUFFICIENT_RESOURCES);
    DokanLogError(&logger, STATUS_INSUFFICIENT_RESOURCES,
                  L"Failed to allocate MUP deregistration work item.");
    return;
  }
  Dcb->MupDeregisterWorkItem = workItem;

  // Run FsRtlRegisterUncProvider synchronously in a System thread.
  // DokanStartSystemThread waits for the routine before failing if
  // ObReferenceObjectByHandle fails, so prefer ctx.Status once it ran.
  DOKAN_MUP_REGISTER_CONTEXT ctx = {Dcb, STATUS_UNSUCCESSFUL, FALSE};
  NTSTATUS runStatus = RunAsSystem(DokanRegisterUncProvider, &ctx);
  NTSTATUS status = ctx.Ran ? ctx.Status : runStatus;
  if (!NT_SUCCESS(status)) {
    Dcb->MupHandle = NULL;
    WriteRelease((LONG volatile *)&Dcb->MupRegisterStatus, (LONG)status);
    DokanLogError(&logger, status,
                  L"Failed to register UNC provider for device \"%wZ\".",
                  Dcb->DiskDeviceName);
    return;
  }
  WriteRelease((LONG volatile *)&Dcb->MupRegisterStatus, (LONG)status);
}

VOID DokanMaybeDeregisterUncProvider(__in PDokanDCB Dcb) {
  if (!DokanIsNetworkFileSystem(Dcb->VolumeDeviceType)) {
    return;
  }
  HANDLE mupHandle = (HANDLE)InterlockedExchangePointer(
      (PVOID volatile *)&Dcb->MupHandle, NULL);
  if (mupHandle == NULL) {
    return;
  }

  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
  if (PsGetCurrentProcess() == PsInitialSystemProcess &&
      KeGetCurrentIrql() == PASSIVE_LEVEL && !KeAreAllApcsDisabled()) {
    // Already in the System process (for example, DokanDeferredReleaseWorkItem
    // on DelayedWorkQueue); deregister inline to avoid DelayedWorkQueue
    // self-starvation. Clear TopLevelIrp across the MUP handle close (matching
    // a dedicated system thread) in case teardown entered from a System-process
    // IRP dispatch. DokanDeleteDcb frees the unused MupDeregisterWorkItem.
    PIRP topLevelIrp = IoGetTopLevelIrp();
    __try {
      if (topLevelIrp != NULL) {
        IoSetTopLevelIrp(NULL);
      }
      FsRtlDeregisterUncProvider(mupHandle);
    } __finally {
      if (topLevelIrp != NULL) {
        IoSetTopLevelIrp(topLevelIrp);
      }
    }
    return;
  }

  PIO_WORKITEM workItem = (PIO_WORKITEM)InterlockedExchangePointer(
      (PVOID volatile *)&Dcb->MupDeregisterWorkItem, NULL);
  if (workItem == NULL) {
    // Unreachable: DokanMaybeRegisterUncProvider allocates
    // MupDeregisterWorkItem before registering MupHandle, and
    // DokanEventRelease deregisters once. Guard in Release builds rather than
    // passing NULL to IoQueueWorkItemEx.
    ASSERT(FALSE);
    DOKAN_INIT_LOGGER(logger, Dcb->DriverObject, 0);
    DokanLogError(&logger, STATUS_INVALID_DEVICE_STATE,
                  L"Missing pre-allocated MUP deregistration work item.");
    return;
  }

  DOKAN_MUP_DEREGISTER_CONTEXT ctx;
  ctx.DokanGlobal = Dcb->Global;
  ctx.MupHandle = mupHandle;
  KeInitializeEvent(&ctx.DoneEvent, NotificationEvent, FALSE);
  DokanQueueTrackedWorkItem(Dcb->Global, workItem,
                            DokanDeregisterUncProviderWorkItem,
                            DelayedWorkQueue, &ctx);
  // KernelMode wait keeps the stack-allocated ctx resident until KeSetEvent.
  KeWaitForSingleObject(&ctx.DoneEvent, Executive, KernelMode, FALSE, NULL);
}

static NTSTATUS ExtractQueryPathInput(__in PREQUEST_CONTEXT RequestContext,
                                      __out PWCHAR *PathOut,
                                      __out PULONG PathLengthBytesOut) {
  *PathOut = NULL;
  *PathLengthBytesOut = 0;

  const BOOLEAN isLegacy =
      (BOOLEAN)(RequestContext->IrpSp->Parameters.DeviceIoControl
                    .IoControlCode == IOCTL_REDIR_QUERY_PATH);
  const ULONG pathOffset =
      (ULONG)FIELD_OFFSET(QUERY_PATH_REQUEST, FilePathName);
  const ULONG exSize = (ULONG)sizeof(QUERY_PATH_REQUEST_EX);
  // Use FIELD_OFFSET rather than sizeof(QUERY_PATH_REQUEST) so trailing struct
  // padding does not reject valid 0-3 WCHAR paths (16-22 bytes on 64-bit).
  const ULONG minInputSize = isLegacy ? pathOffset : exSize;

  const ULONG inputBufferLength = GetProvidedInputSize(RequestContext->Irp);
  if (inputBufferLength < minInputSize) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Query path input buffer too small (%lu < %lu)",
                       inputBufferLength, minInputSize);
    return STATUS_BUFFER_TOO_SMALL;
  }

  PVOID inputBuffer = GetInputBuffer(RequestContext->Irp);
  if (inputBuffer == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  if (isLegacy) {
    PQUERY_PATH_REQUEST pathReq = (PQUERY_PATH_REQUEST)inputBuffer;
    const ULONG pathNameLength = pathReq->PathNameLength;
    DOKAN_LOG_FINE_IRP(RequestContext, "PathNameLength = %lu", pathNameLength);
    DOKAN_LOG_FINE_IRP(RequestContext, "SecurityContext = %p",
                       pathReq->SecurityContext);
    if (!DokanCoreValidateQueryPathRequest((uint32_t)inputBufferLength,
                                           (uint32_t)pathOffset,
                                           (uint32_t)pathNameLength)) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Invalid QUERY_PATH_REQUEST (InputBufferLength=%lu, "
                         "PathNameLength=%lu)",
                         inputBufferLength, pathNameLength);
      return STATUS_INVALID_PARAMETER;
    }

    PWCHAR path = pathNameLength > 0 ? pathReq->FilePathName : NULL;
    DOKAN_LOG_FINE_IRP(RequestContext, "FilePathName = %.*ls",
                       (int)(pathNameLength / sizeof(WCHAR)),
                       path != NULL ? path : L"");

    *PathOut = path;
    *PathLengthBytesOut = pathNameLength;
    return STATUS_SUCCESS;
  }

  PQUERY_PATH_REQUEST_EX pathReqEx = (PQUERY_PATH_REQUEST_EX)inputBuffer;
  const UNICODE_STRING pathName = pathReqEx->PathName;
  DOKAN_LOG_FINE_IRP(RequestContext, "pSecurityContext = %p",
                     pathReqEx->pSecurityContext);
  DOKAN_LOG_FINE_IRP(RequestContext, "EaLength = %lu", pathReqEx->EaLength);
  DOKAN_LOG_FINE_IRP(RequestContext, "pEaBuffer = %p", pathReqEx->pEaBuffer);
  DOKAN_LOG_FINE_IRP(RequestContext, "PathNameLength = %hu", pathName.Length);
  // PathName.Buffer points to a separate kernel buffer owned by MUP (outside
  // InputBufferLength). Keep Length == 0 with Buffer == NULL valid so
  // MatchUncQueryPath returns STATUS_BAD_NETWORK_PATH.
  if ((pathName.Length != 0 && pathName.Buffer == NULL) ||
      pathName.Length > pathName.MaximumLength ||
      (pathName.Length % sizeof(WCHAR)) != 0) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Invalid QUERY_PATH_REQUEST_EX PathName (Length=%hu, "
                       "MaximumLength=%hu, Buffer=%p)",
                       pathName.Length, pathName.MaximumLength,
                       pathName.Buffer);
    return STATUS_INVALID_PARAMETER;
  }

  PWCHAR path = pathName.Length > 0 ? pathName.Buffer : NULL;
  DOKAN_LOG_FINE_IRP(RequestContext, "FilePathName = %.*ls",
                     (int)(pathName.Length / sizeof(WCHAR)),
                     path != NULL ? path : L"");

  *PathOut = path;
  *PathLengthBytesOut = pathName.Length;
  return STATUS_SUCCESS;
}

static BOOLEAN EqualsUncPrefixCaseInsensitive(_In_reads_(PathChars) PWCHAR Path,
                                              __in size_t PathChars,
                                              _In_reads_(PrefixChars)
                                                  PWCHAR Prefix,
                                              __in size_t PrefixChars) {
  if (PrefixChars == 0 || PrefixChars > MAXUSHORT / sizeof(WCHAR) ||
      PathChars < PrefixChars ||
      !DokanCoreHasUncBoundary((const uint16_t *)Path, PathChars,
                               (const uint16_t *)Prefix, PrefixChars)) {
    return FALSE;
  }
  USHORT prefixBytes = (USHORT)(PrefixChars * sizeof(WCHAR));
  UNICODE_STRING pathUS = DokanWrapUnicodeString(Path, prefixBytes);
  UNICODE_STRING prefixUS = DokanWrapUnicodeString(Prefix, prefixBytes);
  return RtlEqualUnicodeString(&pathUS, &prefixUS, /*CaseInSensitive=*/TRUE);
}

static NTSTATUS MatchUncQueryPath(_In_reads_bytes_opt_(PathLengthBytes)
                                      PWCHAR Path,
                                  __in ULONG PathLengthBytes,
                                  __in const UNICODE_STRING *UncName,
                                  __out PUSHORT AcceptedLengthBytes) {
  *AcceptedLengthBytes = 0;
  if (Path == NULL || UncName->Buffer == NULL) {
    return STATUS_BAD_NETWORK_PATH;
  }
  if (PathLengthBytes > MAXUSHORT || (PathLengthBytes % sizeof(WCHAR)) != 0 ||
      (UncName->Length % sizeof(WCHAR)) != 0) {
    return STATUS_INVALID_PARAMETER;
  }

  size_t pathChars = PathLengthBytes / sizeof(WCHAR);
  size_t uncChars = UncName->Length / sizeof(WCHAR);
  size_t effectiveUncChars =
      DokanCoreEffectiveUncChars((const uint16_t *)UncName->Buffer, uncChars);
  if (effectiveUncChars <= uncChars &&
      EqualsUncPrefixCaseInsensitive(Path, pathChars, UncName->Buffer,
                                     effectiveUncChars)) {
    *AcceptedLengthBytes = (USHORT)(effectiveUncChars * sizeof(WCHAR));
    return STATUS_SUCCESS;
  }

  size_t serverChars = DokanCoreFindUncServerPrefixChars(
      (const uint16_t *)UncName->Buffer, uncChars);
  if (serverChars <= uncChars &&
      EqualsUncPrefixCaseInsensitive(Path, pathChars, UncName->Buffer,
                                     serverChars)) {
    return STATUS_BAD_NETWORK_NAME;
  }

  return STATUS_BAD_NETWORK_PATH;
}

NTSTATUS DokanHandleQueryPathIoctl(__in PREQUEST_CONTEXT RequestContext,
                                   __in PDokanDCB Dcb) {
  if (!DokanIsNetworkFileSystem(Dcb->VolumeDeviceType)) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  if (Dcb->UNCName == NULL || Dcb->UNCName->Buffer == NULL ||
      Dcb->UNCName->Length == 0) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  if (RequestContext->Irp->RequestorMode != KernelMode) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  // Case-insensitive RtlEqualUnicodeString in EqualsUncPrefixCaseInsensitive
  // requires PASSIVE_LEVEL.
  if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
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

  USHORT acceptedLengthBytes = 0;
  status = MatchUncQueryPath(path, pathLengthBytes, Dcb->UNCName,
                             &acceptedLengthBytes);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  PQUERY_PATH_RESPONSE pathResp = NULL;
  if (!PREPARE_OUTPUT(RequestContext->Irp, pathResp,
                      /*SetInformationOnFailure=*/FALSE)) {
    return STATUS_BUFFER_TOO_SMALL;
  }

  pathResp->LengthAccepted = acceptedLengthBytes;
  return STATUS_SUCCESS;
}

VOID DokanStripUncPrefix(__in PDokanDCB Dcb,
                         _Inout_updates_bytes_(*FileNameLength + sizeof(WCHAR))
                             PWCHAR FileName,
                         __inout PULONG FileNameLength) {
  if (!DokanIsNetworkFileSystem(Dcb->VolumeDeviceType)) {
    return;
  }
  if (Dcb->UNCName == NULL || Dcb->UNCName->Buffer == NULL ||
      Dcb->UNCName->Length < sizeof(WCHAR) ||
      (Dcb->UNCName->Length % sizeof(WCHAR)) != 0 ||
      *FileNameLength > MAXUSHORT || (*FileNameLength % sizeof(WCHAR)) != 0) {
    return;
  }

  ULONG origLength = *FileNameLength;
  size_t origChars = origLength / sizeof(WCHAR);
  size_t uncChars = Dcb->UNCName->Length / sizeof(WCHAR);
  size_t effectiveUncChars = DokanCoreEffectiveUncChars(
      (const uint16_t *)Dcb->UNCName->Buffer, uncChars);
  size_t stripChars = DokanCoreUncStripLengthChars(
      (const uint16_t *)FileName, origChars,
      (const uint16_t *)Dcb->UNCName->Buffer, uncChars);
  if (effectiveUncChars == 0 || effectiveUncChars > uncChars ||
      stripChars == 0 || stripChars > origChars ||
      !EqualsUncPrefixCaseInsensitive(FileName, origChars, Dcb->UNCName->Buffer,
                                      effectiveUncChars)) {
    return;
  }

  ULONG stripBytes = (ULONG)(stripChars * sizeof(WCHAR));
  ULONG newLength = origLength - stripBytes;
  if (newLength == 0) {
    // origChars >= stripChars >= 1, so FileName holds at least
    // origLength + sizeof(WCHAR) >= 2 * sizeof(WCHAR) bytes.
    FileName[0] = L'\\';
    FileName[1] = L'\0';
    *FileNameLength = sizeof(WCHAR);
  } else {
    RtlMoveMemory(FileName, (PCHAR)FileName + stripBytes, newLength);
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

  UNICODE_STRING trimmedUnc;
  PUNICODE_STRING devicePath = RequestContext->Dcb->DiskDeviceName;
  PUNICODE_STRING uncName = RequestContext->Dcb->UNCName;
  if (uncName != NULL && uncName->Buffer != NULL &&
      (uncName->Length % sizeof(WCHAR)) == 0) {
    size_t uncChars = uncName->Length / sizeof(WCHAR);
    size_t effectiveUncChars =
        DokanCoreEffectiveUncChars((const uint16_t *)uncName->Buffer, uncChars);
    if (effectiveUncChars > 0 && effectiveUncChars <= uncChars) {
      trimmedUnc = DokanWrapUnicodeString(
          uncName->Buffer, (USHORT)(effectiveUncChars * sizeof(WCHAR)));
      devicePath = &trimmedUnc;
    }
  }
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
  PFILE_NETWORK_PHYSICAL_NAME_INFORMATION netInfo = NULL;
  const ULONG headerBytes =
      (ULONG)FIELD_OFFSET(FILE_NETWORK_PHYSICAL_NAME_INFORMATION, FileName);
  if (!PrepareOutputHelper(RequestContext->Irp, &netInfo, headerBytes,
                           /*SetInformationOnFailure=*/FALSE)) {
    RequestContext->Irp->IoStatus.Information = 0;
    return STATUS_BUFFER_TOO_SMALL;
  }

  netInfo->FileNameLength = Fcb->FileName.Length;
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
  if (RequestContext->Vcb != NULL &&
      ReadAcquire(&RequestContext->Vcb->Condition) >= VcbDismounted) {
    return STATUS_NO_SUCH_DEVICE;
  }
  // Inspect Vcb->DeviceObject->DeviceType (initialized from
  // Dcb->VolumeDeviceType at mount and pinned by the in-flight IRP) rather than
  // dereferencing RequestContext->Dcb before DokanDiskUserFsRequest validates
  // FileObject ownership.
  if (RequestContext->Vcb != NULL && RequestContext->Dcb != NULL &&
      DokanIsNetworkFileSystem(RequestContext->Vcb->DeviceObject->DeviceType)) {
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
