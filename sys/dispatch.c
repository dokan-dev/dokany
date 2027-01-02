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

_Static_assert(DRIVER_CONTEXT_SYNC_WAIT != DRIVER_CONTEXT_EVENT &&
                   DRIVER_CONTEXT_SYNC_WAIT != DRIVER_CONTEXT_IRP_ENTRY &&
                   DRIVER_CONTEXT_SYNC_WAIT < 4,
               "Sync wait slot must not overlap event or IRP entry slots");

typedef enum _DOKAN_SYNC_WAIT_STATE {
  DokanSyncWaitDispatched = 0,
  DokanSyncWaitWaiting = 1,
  DokanSyncWaitCompleted = 2,
} DOKAN_SYNC_WAIT_STATE;

typedef struct _DOKAN_SYNC_WAIT {
  KEVENT Done;
  volatile LONG State;
  NTSTATUS Status;
} DOKAN_SYNC_WAIT, *PDOKAN_SYNC_WAIT;

static BOOLEAN DokanIsSyncWaitMajorFunction(_In_ UCHAR MajorFunction) {
  return (BOOLEAN)(MajorFunction == IRP_MJ_CREATE ||
                   MajorFunction == IRP_MJ_SET_INFORMATION);
}

_IRQL_requires_max_(DISPATCH_LEVEL) VOID DokanMarkIrpPending(_Inout_ PIRP Irp) {
  PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
  if (DokanIsSyncWaitMajorFunction(irpSp->MajorFunction) &&
      ReadPointerAcquire((PVOID const volatile *)&Irp->Tail.Overlay
                             .DriverContext[DRIVER_CONTEXT_SYNC_WAIT]) !=
          NULL) {
    return;
  }
  IoMarkIrpPending(Irp);
}

_IRQL_requires_max_(DISPATCH_LEVEL) BOOLEAN
    DokanTrySignalSyncWait(_Inout_ PIRP Irp, _In_ NTSTATUS Status) {
  NT_ASSERT(Status != STATUS_PENDING);
  PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
  if (!DokanIsSyncWaitMajorFunction(irpSp->MajorFunction)) {
    return FALSE;
  }
  PVOID volatile *slot = (PVOID volatile *)&Irp->Tail.Overlay
                             .DriverContext[DRIVER_CONTEXT_SYNC_WAIT];
  if (ReadPointerAcquire((PVOID const volatile *)slot) == NULL) {
    return FALSE;
  }
  PDOKAN_SYNC_WAIT syncWait =
      (PDOKAN_SYNC_WAIT)InterlockedExchangePointer(slot, NULL);
  if (syncWait == NULL) {
    return FALSE;
  }
  syncWait->Status = Status;
  // Publish Status and Irp->IoStatus before State. Unless we observe Waiting,
  // the waiter may complete Irp and unwind its stack frame right after this
  // exchange, so KeSetEvent must be the final access to syncWait.
  if (InterlockedExchange(&syncWait->State, DokanSyncWaitCompleted) ==
      DokanSyncWaitWaiting) {
    KeSetEvent(&syncWait->Done, IO_NO_INCREMENT, FALSE);
  }
  return TRUE;
}

static _IRQL_requires_max_(APC_LEVEL) _IRQL_requires_same_ NTSTATUS
    DokanBuildRequestInternal(_In_ PDEVICE_OBJECT DeviceObject,
                              _Inout_ PIRP Irp) {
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

// Before fltMgr.sys 10.0.26100.7019 (including 14393, 17763, 19041, 22621, and
// unpatched 26100.1742), Filter Manager can wait on synchronized pending IRPs
// via FsRtlCancellableWaitForSingleObject with Irp = NULL, ignoring
// STATUS_CANCELLED while a caller critical region blocks
// IopCancelIrpsInThreadList's normal kernel APC (#1496, #1497, #1498). Waiting
// here with a non-NULL Irp lets cancellation call IoCancelIrp promptly without
// a UBR check; removable once all supported builds ship unconditional
// FltpCancellableWaitForIo. Must run before FsRtlEnterFileSystem().
static BOOLEAN DokanShouldUseSyncWait(_In_ PDEVICE_OBJECT DeviceObject,
                                      _In_ PIRP Irp,
                                      _In_ PIO_STACK_LOCATION IrpSp) {
  if (DeviceObject->DeviceExtension == NULL ||
      GetIdentifierType(DeviceObject->DeviceExtension) != VCB) {
    return FALSE;
  }
  // IoIsOperationSynchronous dereferences IrpSp->FileObject without checking
  // for NULL.
  if (IrpSp->FileObject == NULL || FlagOn(Irp->Flags, IRP_PAGING_IO)) {
    return FALSE;
  }
  if (Irp->Tail.Overlay.Thread != PsGetCurrentThread() ||
      IoGetTopLevelIrp() != NULL) {
    return FALSE;
  }
  // Require a critical region (normal kernel APCs disabled) with special kernel
  // APCs still enabled so phase-1 cancel APCs can set Irp->Cancel and alert.
  if (!KeAreApcsDisabled() || KeAreAllApcsDisabled()) {
    return FALSE;
  }
  // Keep FO_ALERTABLE_IO handles included so synchronized requests cannot hang;
  // user APCs will not interrupt the KernelMode wait below.
  return IoIsOperationSynchronous(Irp);
}

// Waits outside Dokan's critical region and locks, touching only Irp and the
// caller's stack-allocated SyncWait: a failed async IRP_MJ_CREATE may already
// have dropped the last Vcb->OpenFileCount reference before this thread wakes.
static _IRQL_requires_(PASSIVE_LEVEL) _IRQL_requires_same_ NTSTATUS
    DokanWaitAndCompleteSyncIrp(_Inout_ PIRP Irp,
                                _Inout_ PDOKAN_SYNC_WAIT SyncWait,
                                _In_ NTSTATUS DispatchStatus) {
  UNREFERENCED_PARAMETER(DispatchStatus);
  if (InterlockedCompareExchange(&SyncWait->State, DokanSyncWaitWaiting,
                                 DokanSyncWaitDispatched) ==
      DokanSyncWaitDispatched) {
    NT_ASSERT(DispatchStatus == STATUS_PENDING);

    // FsRtlCancellableWaitForSingleObject inspects Irp->Cancel only after an
    // alert, so pre-check it in case an earlier alertable wait consumed the
    // kernel-mode alert. Keeping Irp->CancelRoutine armed is intentional:
    // DokanTrySignalSyncWait withholds IoCompleteRequest so Irp stays valid
    // (matching FsRtlpWaitOnIrp and FltpCancellableWaitForIo), and IoCancelIrp
    // below drives that routine.
    NTSTATUS waitStatus = STATUS_CANCELLED;
    if (ReadAcquire8((CHAR const volatile *)&Irp->Cancel) == 0) {
      waitStatus = FsRtlCancellableWaitForSingleObject(&SyncWait->Done,
                                                       /*Timeout=*/NULL, Irp);
    }
    if (waitStatus != STATUS_SUCCESS) {
      NT_ASSERT(waitStatus == STATUS_CANCELLED ||
                waitStatus == STATUS_THREAD_IS_TERMINATING);
      if (ReadAcquire(&SyncWait->State) != DokanSyncWaitCompleted) {
        // Safe against concurrent completion because IoCompleteRequest has not
        // run yet and callers clear CancelRoutine before signaling SyncWait.
        (VOID) IoCancelIrp(Irp);
      }
      // Wait even if State is already Completed so the completing thread
      // finishes KeSetEvent before SyncWait leaves the stack.
      (VOID) KeWaitForSingleObject(&SyncWait->Done, Executive, KernelMode,
                                   /*Alertable=*/FALSE, /*Timeout=*/NULL);
    }
  }

  NTSTATUS finalStatus = SyncWait->Status;
  NT_ASSERT(finalStatus != STATUS_PENDING);
  NT_ASSERT(Irp->CancelRoutine == NULL);
  NT_ASSERT(Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_SYNC_WAIT] == NULL);
  PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
  // FsRtl oplock helpers (FsRtlpWaitOnIrp) still set SL_PENDING_RETURNED
  // directly when given a completion routine, so match it to avoid 0xC9.
  BOOLEAN pendingReturned = BooleanFlagOn(irpSp->Control, SL_PENDING_RETURNED);
  // DRIVER_CONTEXT_SYNC_WAIT is now NULL, so this invokes IoCompleteRequest.
  DokanCompleteIrpRequest(Irp, finalStatus);
  return pendingReturned ? STATUS_PENDING : finalStatus;
}

// Kept out of line so other major functions and paging I/O do not reserve
// DOKAN_SYNC_WAIT on DokanBuildRequest's stack frame.
static DECLSPEC_NOINLINE _IRQL_requires_(PASSIVE_LEVEL)
_IRQL_requires_same_ NTSTATUS DokanBuildRequestWithSyncWait(
    _In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp) {
  DOKAN_SYNC_WAIT syncWait;
  KeInitializeEvent(&syncWait.Done, SynchronizationEvent, FALSE);
  syncWait.State = DokanSyncWaitDispatched;
  syncWait.Status = STATUS_PENDING;
  WritePointerRelease((PVOID volatile *)&Irp->Tail.Overlay
                          .DriverContext[DRIVER_CONTEXT_SYNC_WAIT],
                      &syncWait);

  NTSTATUS dispatchStatus = DokanBuildRequestInternal(DeviceObject, Irp);
  return DokanWaitAndCompleteSyncIrp(Irp, &syncWait, dispatchStatus);
}

_IRQL_requires_max_(APC_LEVEL) _IRQL_requires_same_ NTSTATUS
    DokanBuildRequestForRetry(_In_ PDEVICE_OBJECT DeviceObject,
                              _Inout_ PIRP Irp) {
  return DokanBuildRequestInternal(DeviceObject, Irp);
}

NTSTATUS DokanBuildRequest(_In_ PDEVICE_OBJECT DeviceObject, _Inout_ PIRP Irp) {
  PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
  if (DokanIsSyncWaitMajorFunction(irpSp->MajorFunction)) {
    // Clear any stale value left by an upper driver before dispatch or
    // completion inspects DRIVER_CONTEXT_SYNC_WAIT.
    Irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_SYNC_WAIT] = NULL;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL &&
        DokanShouldUseSyncWait(DeviceObject, Irp, irpSp)) {
      return DokanBuildRequestWithSyncWait(DeviceObject, Irp);
    }
  }
  return DokanBuildRequestInternal(DeviceObject, Irp);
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

// Resolves the completion status for an expected exception caught inside
// DokanDispatchRequest so the outer __finally tail remains the single IRP
// completion point (releasing the VCB open reference before completing the IRP
// and avoiding BugCheck 0x44 from DokanBuildRequestInternal's outer __except).
// Leaves Irp->IoStatus.Information untouched when DoNotComplete is TRUE or
// status == STATUS_PENDING because the IRP may already be owned elsewhere.
static NTSTATUS DokanResolveDispatchExceptionStatus(_In_opt_ PDokanVCB Vcb,
                                                    BOOLEAN DoNotComplete,
                                                    _Inout_ PIRP Irp,
                                                    NTSTATUS ExceptionCode) {
  if (DoNotComplete) {
    return ExceptionCode;
  }
  NTSTATUS status = ExceptionCode;
  if (Vcb != NULL && IsUnmountPendingVcb(Vcb)) {
    status = STATUS_NO_SUCH_DEVICE;
  }
  if (status != STATUS_PENDING) {
    Irp->IoStatus.Information = 0;
  }
  return status;
}

static NTSTATUS DokanDispatchMajorFunction(
    _Inout_ PREQUEST_CONTEXT RequestContext) {
  PDEVICE_OBJECT deviceObject = RequestContext->DeviceObject;
  UCHAR majorFunction = RequestContext->IrpSp->MajorFunction;
  PDokanVCB vcb = RequestContext->Vcb;

  if (majorFunction != IRP_MJ_FILE_SYSTEM_CONTROL &&
      majorFunction != IRP_MJ_SHUTDOWN && majorFunction != IRP_MJ_CLEANUP &&
      majorFunction != IRP_MJ_CLOSE) {
    // Allow IRP_MJ_CREATE and IRP_MJ_DEVICE_CONTROL against the disk device
    // while DcbDismounting so Mount Manager can finish link deletion;
    // DiskDeviceControl restricts DcbDismounting to its 3-IOCTL allowlist.
    // Exempt control-device IRP_MJ_CREATE (already gated by the Dekker check in
    // DokanDispatchRequest) so all three control devices consistently return
    // STATUS_DELETE_PENDING and cannot fail if a racing unload rolls back.
    BOOLEAN skipUnmountCheck = FALSE;
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
    skipUnmountCheck = RequestContext->OwnsControlHandleRef;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
    BOOLEAN checkDeleteOnly =
        (BOOLEAN)(RequestContext->Dcb != NULL && vcb == NULL &&
                  (majorFunction == IRP_MJ_CREATE ||
                   majorFunction == IRP_MJ_DEVICE_CONTROL));
    if (!skipUnmountCheck &&
        (checkDeleteOnly ? IsDeletePending(deviceObject)
                         : IsUnmountPending(deviceObject))) {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "Volume is not mounted so return STATUS_NO_SUCH_DEVICE");
      if (RequestContext->IsRetryCreate) {
        EVENT_INFORMATION eventInfo;
        RtlZeroMemory(&eventInfo, sizeof(eventInfo));
        eventInfo.Status = STATUS_NO_SUCH_DEVICE;
        DokanCompleteCreate(RequestContext, &eventInfo);
        return RequestContext->Irp->IoStatus.Status;
      }
      return STATUS_NO_SUCH_DEVICE;
    }
  }

  // If volume is write protected and this request
  // would modify it then return write protected status.
  if (IS_DEVICE_READ_ONLY(deviceObject)) {
    if ((majorFunction == IRP_MJ_WRITE) ||
        // FilePositionInformation updates only FileObject->CurrentByteOffset.
        (majorFunction == IRP_MJ_SET_INFORMATION &&
         RequestContext->IrpSp->Parameters.SetFile.FileInformationClass !=
             FilePositionInformation) ||
        (majorFunction == IRP_MJ_SET_EA) ||
        (majorFunction == IRP_MJ_FLUSH_BUFFERS) ||
        (majorFunction == IRP_MJ_SET_SECURITY) ||
        (majorFunction == IRP_MJ_SET_VOLUME_INFORMATION) ||
        (majorFunction == IRP_MJ_FILE_SYSTEM_CONTROL &&
         RequestContext->IrpSp->MinorFunction == IRP_MN_USER_FS_REQUEST &&
         RequestContext->IrpSp->Parameters.FileSystemControl.FsControlCode ==
             FSCTL_MARK_VOLUME_DIRTY)) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Media is write protected");
      return STATUS_MEDIA_WRITE_PROTECTED;
    }
  }

  switch (majorFunction) {
    case IRP_MJ_CREATE:
      return DokanDispatchCreate(RequestContext);
    case IRP_MJ_CLOSE:
      return DokanDispatchClose(RequestContext);
    case IRP_MJ_READ:
      return DokanDispatchRead(RequestContext);
    case IRP_MJ_WRITE:
      return DokanDispatchWrite(RequestContext);
    case IRP_MJ_FLUSH_BUFFERS:
      return DokanDispatchFlush(RequestContext);
    case IRP_MJ_QUERY_INFORMATION:
      return DokanDispatchQueryInformation(RequestContext);
    case IRP_MJ_SET_INFORMATION:
      return DokanDispatchSetInformation(RequestContext);
    case IRP_MJ_QUERY_VOLUME_INFORMATION:
      return DokanDispatchQueryVolumeInformation(RequestContext);
    case IRP_MJ_SET_VOLUME_INFORMATION:
      return DokanDispatchSetVolumeInformation(RequestContext);
    case IRP_MJ_DIRECTORY_CONTROL:
      return DokanDispatchDirectoryControl(RequestContext);
    case IRP_MJ_FILE_SYSTEM_CONTROL:
      return DokanDispatchFileSystemControl(RequestContext);
    case IRP_MJ_DEVICE_CONTROL:
      return DokanDispatchDeviceControl(RequestContext);
    case IRP_MJ_LOCK_CONTROL:
      return DokanDispatchLock(RequestContext);
    case IRP_MJ_CLEANUP:
      return DokanDispatchCleanup(RequestContext);
    case IRP_MJ_SHUTDOWN:
      return DokanDispatchShutdown(RequestContext);
    case IRP_MJ_QUERY_SECURITY:
      return DokanDispatchQuerySecurity(RequestContext);
    case IRP_MJ_SET_SECURITY:
      return DokanDispatchSetSecurity(RequestContext);
    default:
      return STATUS_DRIVER_INTERNAL_ERROR;
  }
}

// Completes VCB IRP_MJ_CLOSE with a NULL FileObject and VCB
// IRP_MJ_CLEANUP/IRP_MJ_CLOSE for FO_STREAM_FILE objects directly without
// touching FsContext2 or Vcb->OpenFileCount. Dokan never calls
// IoCreateStreamFileObject* and rejects FO_STREAM_FILE on IRP_MJ_CREATE, so no
// stream file object owns a DokanCCB or a Vcb->OpenFileCount reference.
static BOOLEAN DokanTryCompleteUncountedVcbIrp(
    _In_opt_ const DokanVCB *Vcb, _In_ UCHAR MajorFunction,
    _Inout_opt_ PFILE_OBJECT FileObject, _Inout_ PIRP Irp) {
  if (Vcb == NULL) {
    return FALSE;
  }
  if (FileObject == NULL) {
    if (MajorFunction == IRP_MJ_CLOSE) {
      DokanCompleteIrpRequest(Irp, STATUS_SUCCESS);
      return TRUE;
    }
    return FALSE;
  }
  if (!FlagOn(FileObject->Flags, FO_STREAM_FILE)) {
    return FALSE;
  }
  if (MajorFunction == IRP_MJ_CLEANUP) {
    InterlockedOr((LONG volatile *)&FileObject->Flags, FO_CLEANUP_COMPLETE);
    DokanCompleteIrpRequest(Irp, STATUS_SUCCESS);
    return TRUE;
  }
  if (MajorFunction == IRP_MJ_CLOSE) {
    DokanCompleteIrpRequest(Irp, STATUS_SUCCESS);
    return TRUE;
  }
  return FALSE;
}

static _IRQL_requires_max_(APC_LEVEL) BOOLEAN
    DokanIsCountedVcbClose(_In_ PREQUEST_CONTEXT RequestContext,
                           _In_opt_ const FILE_OBJECT *FileObject) {
  if (RequestContext->Vcb == NULL || FileObject == NULL ||
      FlagOn(FileObject->Flags, FO_STREAM_FILE)) {
    return FALSE;
  }
  // Every successful VCB IRP_MJ_CREATE with FsContext2 == NULL tags FsContext
  // with &Vcb->VolumeFileHeader (SetFileObjectForVCB) or
  // &Vcb->PreStartFileHeader (DokanHandlePreStartCreate). Require one of those
  // headers (or an owned same-mount CCB when FsContext2 != NULL) so a foreign,
  // cross-mount, or already-closed CCB-backed FILE_OBJECT (whose FsContext2 was
  // cleared by DokanDispatchClose) cannot decrement this VCB's OpenFileCount.
  // Volume and pre-start closes keep FsContext intact for upper filters during
  // post-close, so the FsContext2 == NULL branch checks header-tag identity
  // rather than duplicate-close history.
  if (FileObject->FsContext2 == NULL) {
    return DokanIsOwnedVcbHeaderFileObject(RequestContext->Vcb, FileObject);
  }
  PDokanCCB ccb = NULL;
  PDokanFCB fcb = NULL;
  return DokanTryGetOwnedFileObjectCcb(RequestContext, FileObject, &ccb, &fcb);
}

NTSTATUS
DokanDispatchRequest(__in PDEVICE_OBJECT DeviceObject, __in PIRP Irp,
                     BOOLEAN IsTopLevelIrp) {
  NTSTATUS status = STATUS_DRIVER_INTERNAL_ERROR;
  REQUEST_CONTEXT requestContext;

  NTSTATUS buildRequestStatus = DokanBuildRequestContext(
      DeviceObject, Irp, IsTopLevelIrp, &requestContext);
  if (!NT_SUCCESS(buildRequestStatus)) {
    DokanCompleteIrpRequest(Irp, buildRequestStatus);
    return buildRequestStatus;
  }

  UCHAR majorFunction = requestContext.IrpSp->MajorFunction;
  PFILE_OBJECT fileObject = requestContext.IrpSp->FileObject;
  PDokanVCB vcb = requestContext.Vcb;
  if (majorFunction == IRP_MJ_CREATE && fileObject != NULL &&
      FlagOn(fileObject->Flags, FO_STREAM_FILE)) {
    // Stream file objects are created via IoCreateStreamFileObject* without
    // IRP_MJ_CREATE and are excluded from open-handle accounting on close.
    DokanCompleteIrpRequest(Irp, STATUS_INVALID_PARAMETER);
    return STATUS_INVALID_PARAMETER;
  }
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
  if (DokanTryCompleteUncountedVcbIrp(vcb, majorFunction, fileObject, Irp)) {
    return STATUS_SUCCESS;
  }
  // Sample before DokanDispatchClose clears FsContext2 so only non-stream
  // closes owned by this VCB release a Vcb->OpenFileCount reference.
  BOOLEAN isCountedClose =
      (BOOLEAN)(majorFunction == IRP_MJ_CLOSE &&
                DokanIsCountedVcbClose(&requestContext, fileObject));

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
    // Catch expected exceptions here rather than letting them unwind to
    // DokanBuildRequestInternal's outer __except so the __finally tail below
    // remains the single IRP completion site.
    __try {
      status = DokanDispatchMajorFunction(&requestContext);
    } __except (DokanExceptionFilter(Irp, GetExceptionInformation())) {
      status = DokanResolveDispatchExceptionStatus(
          vcb, requestContext.DoNotComplete, Irp, GetExceptionCode());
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

    // Sync-wait major functions must always complete through
    // DokanCompleteIrpRequest rather than delegating completion to FsRtl.
    NT_ASSERT(!requestContext.DoNotComplete ||
              !DokanIsSyncWaitMajorFunction(majorFunction));
    if (releaseOpenRef) {
      // Log while vcb is still pinned by OpenFileCount, then release the open
      // reference strictly before completing the IRP so the in-flight IRP keeps
      // the volume device object referenced and callers cannot observe a stale
      // OpenFileCount after completion.
      DOKAN_LOG_FINE_IRP((&requestContext), "End - %s Information=%llx",
                         DokanGetNTSTATUSStr(status),
                         requestContext.Irp->IoStatus.Information);
      DokanReleaseVcbOpenRef(vcb);
      DokanCompleteIrpRequest(requestContext.Irp, status);
    } else {
      DOKAN_LOG_END_MJ((&requestContext), status);
    }
  }
  return status;
}
