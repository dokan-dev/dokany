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

#include "dokan.h"

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
static _Ret_maybenull_ PDOKAN_GLOBAL
DokanGetControlDeviceGlobal(__in PDEVICE_OBJECT DeviceObject) {
  PDEVICE_OBJECT globalDev = (PDEVICE_OBJECT)ReadPointerAcquire(
      (PVOID const volatile *)&g_DokanGlobalDeviceObject);
  if (globalDev == NULL || globalDev->DeviceExtension == NULL) {
    return NULL;
  }
  PDOKAN_GLOBAL dokanGlobal = (PDOKAN_GLOBAL)globalDev->DeviceExtension;
  if (DeviceObject == globalDev ||
      DeviceObject == dokanGlobal->FsDiskDeviceObject ||
      DeviceObject == dokanGlobal->FsCdDeviceObject) {
    return dokanGlobal;
  }
  return NULL;
}

static VOID DokanReleaseControlHandleRef(__inout PDOKAN_GLOBAL DokanGlobal) {
  LONG remaining = InterlockedDecrement(&DokanGlobal->ActiveControlHandles);
  ASSERT(remaining >= 0);
  UNREFERENCED_PARAMETER(remaining);
}

static BOOLEAN DokanTryAcquireDiskDeviceRef(__inout PDokanDCB Dcb) {
  LONG cur = ReadAcquire(&Dcb->ActiveRefCount);
  while (cur > 0) {
    LONG observed =
        InterlockedCompareExchange(&Dcb->ActiveRefCount, cur + 1, cur);
    if (observed == cur) {
      return TRUE;
    }
    cur = observed;
  }
  return FALSE;
}
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

NTSTATUS DokanBuildRequest(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp) {
  BOOLEAN isTopLevelIrp = FALSE;
  NTSTATUS status = STATUS_UNSUCCESSFUL;

  __try {
    __try {
      FsRtlEnterFileSystem();

      if (!IoGetTopLevelIrp()) {
        isTopLevelIrp = TRUE;
        IoSetTopLevelIrp(Irp);
      }

      status = DokanDispatchRequest(DeviceObject, Irp, isTopLevelIrp);

    } __except (DokanExceptionFilter(Irp, GetExceptionInformation())) {
      status = DokanExceptionHandler(DeviceObject, Irp, GetExceptionCode());
    }
  } __finally {
    if (isTopLevelIrp) {
      IoSetTopLevelIrp(NULL);
    }

    FsRtlExitFileSystem();
  }

  return status;
}

VOID DokanCancelCreateIrp(__in PREQUEST_CONTEXT RequestContext,
                          __in NTSTATUS Status) {
  BOOLEAN isTopLevelIrp = FALSE;
  PDokanVCB vcb = RequestContext->Vcb;
  BOOLEAN completedCreate = FALSE;
  NTSTATUS finalStatus = Status;
  EVENT_INFORMATION eventInfo;

  __try {
    __try {
      FsRtlEnterFileSystem();

      if (!IoGetTopLevelIrp()) {
        isTopLevelIrp = TRUE;
        IoSetTopLevelIrp(RequestContext->Irp);
      }

      RtlZeroMemory(&eventInfo, sizeof(EVENT_INFORMATION));
      eventInfo.Status = Status;
      DokanCompleteCreate(RequestContext, &eventInfo);
      finalStatus = RequestContext->Irp->IoStatus.Status;

      DOKAN_LOG_END_MJ(RequestContext, finalStatus);
      completedCreate = TRUE;

    } __except (
        DokanExceptionFilter(RequestContext->Irp, GetExceptionInformation())) {
      finalStatus =
          DokanExceptionHandler(RequestContext->DeviceObject,
                                RequestContext->Irp, GetExceptionCode());
      completedCreate = TRUE;
    }
  } __finally {
    if (isTopLevelIrp) {
      IoSetTopLevelIrp(NULL);
    }

    if (vcb != NULL && (!completedCreate || !NT_SUCCESS(finalStatus))) {
      DokanReleaseVcbOpenRef(vcb);
    }

    FsRtlExitFileSystem();
  }
}

NTSTATUS DokanBuildRequestContext(_In_ PDEVICE_OBJECT DeviceObject,
                                  _In_ PIRP Irp, BOOLEAN IsTopLevelIrp,
                                  _Out_ PREQUEST_CONTEXT RequestContext) {
  RtlZeroMemory(RequestContext, sizeof(REQUEST_CONTEXT));
  RequestContext->DeviceObject = DeviceObject;
  RequestContext->Irp = Irp;
  RequestContext->Irp->IoStatus.Information = 0;
  RequestContext->IrpSp = IoGetCurrentIrpStackLocation(Irp);
  if (!(RequestContext->IrpSp->MajorFunction == IRP_MJ_FILE_SYSTEM_CONTROL &&
        RequestContext->IrpSp->MinorFunction == IRP_MN_MOUNT_VOLUME) &&
      RequestContext->DeviceObject->DeviceExtension) {
    switch (GetIdentifierType(RequestContext->DeviceObject->DeviceExtension)) {
      case DGL:
        RequestContext->DokanGlobal = DeviceObject->DeviceExtension;
        break;
      case DCB:
        RequestContext->Dcb = DeviceObject->DeviceExtension;
        break;
      case VCB:
        RequestContext->Vcb = DeviceObject->DeviceExtension;
        RequestContext->Dcb = RequestContext->Vcb->Dcb;
        break;
      default:
        DOKAN_LOG_("Invalid device type received for IRP=%p", Irp);
        return STATUS_INVALID_DEVICE_REQUEST;
    }
  }
  RequestContext->DoNotLogActivity =
      DOKAN_DENIED_LOG_EVENT(RequestContext->IrpSp);
  RequestContext->ProcessId = IoGetRequestorProcessId(RequestContext->Irp);
  RequestContext->IsTopLevelIrp = IsTopLevelIrp;
  return STATUS_SUCCESS;
}

NTSTATUS
DokanDispatchRequest(__in PDEVICE_OBJECT DeviceObject, __in PIRP Irp,
                     BOOLEAN IsTopLevelIrp) {
  NTSTATUS status = STATUS_DRIVER_INTERNAL_ERROR;
  REQUEST_CONTEXT requestContext;

  NTSTATUS buildRequestStatus = DokanBuildRequestContext(
      DeviceObject, Irp, IsTopLevelIrp, &requestContext);
  if (!NT_SUCCESS(buildRequestStatus)) {
    return buildRequestStatus;
  }

  UCHAR majorFunction = requestContext.IrpSp->MajorFunction;
  PFILE_OBJECT fileObject = requestContext.IrpSp->FileObject;
  PDokanVCB vcb = requestContext.Vcb;
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
  BOOLEAN isNonStreamFile =
      (BOOLEAN)(fileObject != NULL &&
                !FlagOn(fileObject->Flags, FO_STREAM_FILE));
  PDOKAN_GLOBAL controlGlobal = NULL;
  if (isNonStreamFile && vcb == NULL && requestContext.Dcb == NULL &&
      (majorFunction == IRP_MJ_CREATE || majorFunction == IRP_MJ_CLOSE)) {
    controlGlobal = (requestContext.DokanGlobal != NULL)
                        ? requestContext.DokanGlobal
                        : DokanGetControlDeviceGlobal(DeviceObject);
  }
  BOOLEAN isCountedDiskHandle =
      (BOOLEAN)(isNonStreamFile && requestContext.Dcb != NULL && vcb == NULL &&
                (majorFunction == IRP_MJ_CREATE ||
                 majorFunction == IRP_MJ_CLOSE));
  if (majorFunction == IRP_MJ_CREATE && controlGlobal != NULL) {
    // Dekker gate paired with FSCTL_UNLOAD setting UnloadState to
    // DglUnloadInProgress before checking ActiveControlHandles <= 1.
    InterlockedIncrement(&controlGlobal->ActiveControlHandles);
    if (ReadAcquire(&controlGlobal->UnloadState) != DglUnloadNone) {
      DokanReleaseControlHandleRef(controlGlobal);
      DokanCompleteIrpRequest(Irp, STATUS_DELETE_PENDING);
      return STATUS_DELETE_PENDING;
    }
    requestContext.OwnsControlHandleRef = TRUE;
  } else if (majorFunction == IRP_MJ_CREATE && isCountedDiskHandle) {
    if (!DokanTryAcquireDiskDeviceRef(requestContext.Dcb)) {
      DokanCompleteIrpRequest(Irp, STATUS_DELETE_PENDING);
      return STATUS_DELETE_PENDING;
    }
    requestContext.OwnsDiskHandleRef = TRUE;
  }
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
  // Sample FsContext before DokanDispatchClose runs so filter-synthesized
  // FO_STREAM_FILE objects (FsContext == NULL, never seen in IRP_MJ_CREATE)
  // do not decrement Vcb->OpenFileCount.
  BOOLEAN isCountedClose =
      (BOOLEAN)(majorFunction == IRP_MJ_CLOSE && vcb != NULL &&
                fileObject != NULL &&
                !(FlagOn(fileObject->Flags, FO_STREAM_FILE) &&
                  fileObject->FsContext == NULL));
  BOOLEAN isUncountedStreamFile =
      (BOOLEAN)(vcb != NULL && fileObject != NULL &&
                FlagOn(fileObject->Flags, FO_STREAM_FILE) &&
                fileObject->FsContext == NULL &&
                fileObject->FsContext2 == NULL);
  if (vcb != NULL &&
      ((majorFunction == IRP_MJ_CLOSE &&
        (fileObject == NULL || isUncountedStreamFile)) ||
       (majorFunction == IRP_MJ_CLEANUP && isUncountedStreamFile))) {
    if (majorFunction == IRP_MJ_CLEANUP) {
      InterlockedOr((LONG volatile *)&fileObject->Flags, FO_CLEANUP_COMPLETE);
    }
    DokanCompleteIrpRequest(Irp, STATUS_SUCCESS);
    return STATUS_SUCCESS;
  }

  BOOLEAN isRetryCreate = FALSE;
  if (majorFunction == IRP_MJ_CREATE && vcb != NULL && fileObject != NULL &&
      fileObject->FsContext2 != NULL &&
      GetIdentifierType(fileObject->FsContext2) == CCB &&
      DokanCCBFlagsIsSet((PDokanCCB)fileObject->FsContext2,
                         DOKAN_RETRY_CREATE)) {
    isRetryCreate = TRUE;
    requestContext.IsRetryCreate = TRUE;
    requestContext.OwnsVcbOpenRef = TRUE;
  }

  // Acquire the VCB open reference before logging or inspecting Vcb->Dcb so a
  // direct volDeviceObject open (such as on a named network volume where
  // vpb->ReferenceCount is 0) cannot race DokanDeleteVcb deleting the DCB.
  if (majorFunction == IRP_MJ_CREATE && vcb != NULL && !isRetryCreate) {
    InterlockedIncrement(&vcb->OpenFileCount);
    requestContext.OwnsVcbOpenRef = TRUE;
    if (ReadAcquire(&vcb->Condition) != VcbGood) {
      // A create rejected here may have lost the race with VCB deletion, so its
      // open reference does not protect the VCB (unlike the complete-first
      // sites). Release before completing the IRP so the in-flight IRP keeps
      // the volume device object pinned until DokanReleaseVcbOpenRef finishes.
      DokanReleaseVcbOpenRef(vcb);
      DokanCompleteIrpRequest(Irp, STATUS_NO_SUCH_DEVICE);
      return STATUS_NO_SUCH_DEVICE;
    }
  }

  DOKAN_LOG_BEGIN_MJ((&requestContext));

  __try {
    if (majorFunction != IRP_MJ_FILE_SYSTEM_CONTROL &&
        majorFunction != IRP_MJ_SHUTDOWN && majorFunction != IRP_MJ_CLEANUP &&
        majorFunction != IRP_MJ_CLOSE) {
      // Allow IRP_MJ_CREATE and IRP_MJ_DEVICE_CONTROL against the disk device
      // while DcbDismounting so Mount Manager can finish link deletion;
      // DiskDeviceControl restricts DcbDismounting to its 3-IOCTL allowlist.
      // Exempt control-device IRP_MJ_CREATE (already gated by the Dekker check
      // above) so all three control devices consistently return
      // STATUS_DELETE_PENDING and cannot fail if a racing unload rolls back.
      BOOLEAN skipUnmountCheck = FALSE;
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
      skipUnmountCheck = requestContext.OwnsControlHandleRef;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
      BOOLEAN checkDeleteOnly =
          (BOOLEAN)(requestContext.Dcb != NULL && vcb == NULL &&
                    (majorFunction == IRP_MJ_CREATE ||
                     majorFunction == IRP_MJ_DEVICE_CONTROL));
      if (!skipUnmountCheck &&
          (checkDeleteOnly ? IsDeletePending(DeviceObject)
                           : IsUnmountPending(DeviceObject))) {
        DOKAN_LOG_FINE_IRP(
            (&requestContext),
            "Volume is not mounted so return STATUS_NO_SUCH_DEVICE");
        if (isRetryCreate) {
          EVENT_INFORMATION eventInfo;
          RtlZeroMemory(&eventInfo, sizeof(eventInfo));
          eventInfo.Status = STATUS_NO_SUCH_DEVICE;
          DokanCompleteCreate(&requestContext, &eventInfo);
          status = requestContext.Irp->IoStatus.Status;
        } else {
          status = STATUS_NO_SUCH_DEVICE;
        }
        __leave;
      }
    }

    // If volume is write protected and this request
    // would modify it then return write protected status.
    if (IS_DEVICE_READ_ONLY(DeviceObject)) {
      if ((requestContext.IrpSp->MajorFunction == IRP_MJ_WRITE) ||
          (requestContext.IrpSp->MajorFunction == IRP_MJ_SET_INFORMATION) ||
          (requestContext.IrpSp->MajorFunction == IRP_MJ_SET_EA) ||
          (requestContext.IrpSp->MajorFunction == IRP_MJ_FLUSH_BUFFERS) ||
          (requestContext.IrpSp->MajorFunction == IRP_MJ_SET_SECURITY) ||
          (requestContext.IrpSp->MajorFunction ==
           IRP_MJ_SET_VOLUME_INFORMATION) ||
          (requestContext.IrpSp->MajorFunction == IRP_MJ_FILE_SYSTEM_CONTROL &&
           requestContext.IrpSp->MinorFunction == IRP_MN_USER_FS_REQUEST &&
           requestContext.IrpSp->Parameters.FileSystemControl.FsControlCode ==
               FSCTL_MARK_VOLUME_DIRTY)) {
        DOKAN_LOG_FINE_IRP((&requestContext), "Media is write protected");
        status = STATUS_MEDIA_WRITE_PROTECTED;
        __leave;
      }
    }

    switch (requestContext.IrpSp->MajorFunction) {
      case IRP_MJ_CREATE:
        status = DokanDispatchCreate(&requestContext);
        break;
      case IRP_MJ_CLOSE:
        status = DokanDispatchClose(&requestContext);
        break;
      case IRP_MJ_READ:
        status = DokanDispatchRead(&requestContext);
        break;
      case IRP_MJ_WRITE:
        status = DokanDispatchWrite(&requestContext);
        break;
      case IRP_MJ_FLUSH_BUFFERS:
        status = DokanDispatchFlush(&requestContext);
        break;
      case IRP_MJ_QUERY_INFORMATION:
        status = DokanDispatchQueryInformation(&requestContext);
        break;
      case IRP_MJ_SET_INFORMATION:
        status = DokanDispatchSetInformation(&requestContext);
        break;
      case IRP_MJ_QUERY_VOLUME_INFORMATION:
        status = DokanDispatchQueryVolumeInformation(&requestContext);
        break;
      case IRP_MJ_SET_VOLUME_INFORMATION:
        status = DokanDispatchSetVolumeInformation(&requestContext);
        break;
      case IRP_MJ_DIRECTORY_CONTROL:
        status = DokanDispatchDirectoryControl(&requestContext);
        break;
      case IRP_MJ_FILE_SYSTEM_CONTROL:
        status = DokanDispatchFileSystemControl(&requestContext);
        break;
      case IRP_MJ_DEVICE_CONTROL:
        status = DokanDispatchDeviceControl(&requestContext);
        break;
      case IRP_MJ_LOCK_CONTROL:
        status = DokanDispatchLock(&requestContext);
        break;
      case IRP_MJ_CLEANUP:
        status = DokanDispatchCleanup(&requestContext);
        break;
      case IRP_MJ_SHUTDOWN:
        status = DokanDispatchShutdown(&requestContext);
        break;
      case IRP_MJ_QUERY_SECURITY:
        status = DokanDispatchQuerySecurity(&requestContext);
        break;
      case IRP_MJ_SET_SECURITY:
        status = DokanDispatchSetSecurity(&requestContext);
        break;
    }
  } __finally {
    BOOLEAN releaseOpenRef = FALSE;
    if (vcb != NULL && status != STATUS_PENDING &&
        !requestContext.DoNotComplete) {
      if (isCountedClose) {
        releaseOpenRef = TRUE;
      } else if (requestContext.OwnsVcbOpenRef &&
                 majorFunction == IRP_MJ_CREATE && !NT_SUCCESS(status)) {
        releaseOpenRef = TRUE;
      }
    }

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
    // Drop control- and disk-handle unload counters strictly before
    // DOKAN_LOG_END_MJ completes the IRP so an upper filter that pends
    // IRP_MJ_CLOSE/CREATE onto a worker cannot let I/O Manager invoke
    // DokanUnload before these counters reach 0. The I/O Manager retains a
    // device reference until completion returns, keeping both device extensions
    // valid across DOKAN_LOG_END_MJ.
    if (controlGlobal != NULL &&
        ((requestContext.OwnsControlHandleRef && !NT_SUCCESS(status)) ||
         majorFunction == IRP_MJ_CLOSE)) {
      DokanReleaseControlHandleRef(controlGlobal);
    } else if (isCountedDiskHandle &&
               ((requestContext.OwnsDiskHandleRef && !NT_SUCCESS(status)) ||
                majorFunction == IRP_MJ_CLOSE)) {
      DokanReleaseDiskDeviceRef(requestContext.Dcb->Global, requestContext.Dcb);
    }
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

    DOKAN_LOG_END_MJ((&requestContext), status);

    if (releaseOpenRef) {
      DokanReleaseVcbOpenRef(vcb);
    }
  }
  return status;
}
