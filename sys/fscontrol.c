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

#include "core/create_rules.h"
#include "core/wire_validate.h"
#include "core/volume_label.h"
#include "dokan.h"
#include "network.h"
#include "util/fcb.h"
#include "util/mountmgr.h"
#include "util/irp_buffer_helper.h"
#include "util/str.h"

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, DokanOplockRequest)
#endif
#include <mountdev.h>

void DokanMaybeLogOplockRequest(__in PDOKAN_LOGGER Logger,
                                __in PDokanFCB Fcb,
                                __in ULONG FsControlCode,
                                __in ULONG OplockCount,
                                __in BOOLEAN AcquiredFcb,
                                __in BOOLEAN AcquiredVcb,
                                __in ULONG RequestedLevel,
                                __in ULONG Flags) {
  // These calls log to the fixed-size DokanOlockDebugInfo and not to a file, so
  // we enable them no matter what.
  OplockDebugRecordRequest(Fcb, FsControlCode, RequestedLevel);
  if (Flags & REQUEST_OPLOCK_INPUT_FLAG_ACK) {
    OplockDebugRecordFlag(Fcb, DOKAN_OPLOCK_DEBUG_GENERIC_ACKNOWLEDGEMENT);
  }
  // Don't log via the Event Log unless flagged on (which should never be the
  // case by default).
  if (!DokanOpLockDebugEnabled(Fcb->Vcb->Dcb)) {
    return;
  }
  if (FsControlCode == FSCTL_REQUEST_OPLOCK) {
    DokanLogInfo(Logger, L"Oplock request FSCTL_REQUEST_OPLOCK for file \"%wZ\";"
                 L" oplock count %d; acquired FCB %d; acquired VCB %d;"
                 L" level = %I32x; flags = %I32x",
                 &Fcb->FileName, OplockCount, AcquiredFcb, AcquiredVcb,
                 RequestedLevel, Flags);
    return;
  }
  DokanLogInfo(Logger,
               L"Oplock request %hs for file \"%wZ\"; oplock count %d;"
               L" acquired FCB %d; acquired VCB %d",
               DokanGetIoctlStr(FsControlCode), &Fcb->FileName, OplockCount,
               AcquiredFcb, AcquiredVcb);
}

void DokanMaybeLogOplockResult(__in PDOKAN_LOGGER Logger,
                               __in PDokanFCB Fcb,
                               __in ULONG FsControlCode,
                               __in ULONG RequestedLevel,
                               __in ULONG Flags,
                               __in NTSTATUS Status) {
  if (!DokanOpLockDebugEnabled(Fcb->Vcb->Dcb)) {
    return;
  }
  if (FsControlCode == FSCTL_REQUEST_OPLOCK) {
    DokanLogInfo(Logger, L"Oplock result for FSCTL_REQUEST_OPLOCK for file \"%wZ\";"
                 L" level = %I32x; flags = %I32x; status = 0x%I32x",
                 &Fcb->FileName, RequestedLevel, Flags, Status);
    return;
  }
  DokanLogInfo(Logger,
               L"Oplock result for %hs for file \"%wZ\"; status = 0x%I32x",
               DokanGetIoctlStr(FsControlCode), &Fcb->FileName, Status);
}

static ULONG DokanGetOplockRequestCount(
    __in const REQUEST_CONTEXT *RequestContext, __in const DokanDCB *Dcb,
    __in PDokanFCB Fcb, __in const DokanCCB *Ccb, __in ULONG FsControlCode) {
  // Exclusive oplocks depend on the open-handle count (including creates
  // already admitted to user mode that have not yet incremented UncleanCount),
  // which the kernel tracks regardless of whether byte-range locks are handled
  // in user mode. FSCTL_REQUEST_OPLOCK excludes peer attribute-only opens while
  // legacy Level 1, Batch, and Filter oplocks count every open.
  if (!FsRtlOplockIsSharedRequest(RequestContext->Irp)) {
    const ULONG total =
        (ULONG)Fcb->UncleanCount + (ULONG)Fcb->PendingCreateCount;
    ASSERT(Fcb->UncleanCount >= 0);
    ASSERT(Fcb->PendingCreateCount >= 0);
    ASSERT(Fcb->AttributeOnlyOpenCount >= 0);
    ASSERT((ULONG)Fcb->AttributeOnlyOpenCount <= total);
    ASSERT(!Ccb->AttributeOnlyCounted || Fcb->AttributeOnlyOpenCount > 0);
    ASSERT(Ccb->AttributeOnlyCounted ||
           (ULONG)Fcb->AttributeOnlyOpenCount < total);
    const uint32_t attrOnly = Fcb->AttributeOnlyOpenCount > 0
                                  ? (uint32_t)Fcb->AttributeOnlyOpenCount
                                  : 0u;
    return DokanCoreExclusiveOplockOpenCount(
        total, attrOnly, Ccb->AttributeOnlyCounted != FALSE,
        FsControlCode == FSCTL_REQUEST_OPLOCK);
  }
  // Directories cannot carry byte-range locks, so shared directory oplocks
  // (Read / Read-Handle) remain eligible regardless of lock mode.
  if (DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY)) {
    return 0;
  }
  // When byte-range locks are delegated to user mode, the kernel cannot
  // inspect active lock ranges. Decline shared file oplocks (Level 2 / R / RH)
  // by returning a nonzero lock count while keeping exclusive file oplocks and
  // directory oplocks available.
  if (Dcb->FileLockInUserMode) {
    return 1;
  }
  // Return nonzero if FsRtl denies access based on current byte-range locks.
  return (ULONG)!FsRtlCheckLockForOplockRequest(
      &Fcb->FileLock, &Fcb->AdvancedFCBHeader.AllocationSize);
}

NTSTATUS DokanOplockRequest(__in PREQUEST_CONTEXT RequestContext) {
  NTSTATUS status = STATUS_SUCCESS;
  ULONG fsControlCode;
  PDokanDCB dcb;
  PDokanVCB vcb;
  PDokanFCB fcb = NULL;
  PDokanCCB ccb = NULL;
  PFILE_OBJECT fileObject;
  ULONG oplockCount = 0;

  BOOLEAN acquiredVcb = FALSE;
  BOOLEAN acquiredFcb = FALSE;

  PREQUEST_OPLOCK_INPUT_BUFFER inputBuffer = NULL;
  ULONG outputBufferLength;

  PAGED_CODE();

  //
  //  Save some references to make our life a little easier
  //
  fsControlCode =
      RequestContext->IrpSp->Parameters.FileSystemControl.FsControlCode;

  fileObject = RequestContext->IrpSp->FileObject;
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);
  if (fileObject == NULL || RequestContext->Vcb == NULL ||
      RequestContext->Dcb == NULL ||
      !DokanTryGetOwnedFileObjectCcb(RequestContext, fileObject, &ccb, &fcb)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Invalid FileObject or CCB");
    RequestContext->Irp->IoStatus.Information = 0;
    return STATUS_INVALID_PARAMETER;
  }
  vcb = RequestContext->Vcb;
  dcb = RequestContext->Dcb;
  OplockDebugRecordMajorFunction(fcb, IRP_MJ_FILE_SYSTEM_CONTROL);
  DOKAN_INIT_LOGGER(logger, vcb->DeviceObject->DriverObject, 0);

  //
  //  Get the input & output buffer lengths and pointers.
  //
  if (fsControlCode == FSCTL_REQUEST_OPLOCK) {

    outputBufferLength =
        RequestContext->IrpSp->Parameters.FileSystemControl.OutputBufferLength;

    //
    //  Check for a minimum length on the input and ouput buffers.
    //
    GET_IRP_BUFFER_OR_RETURN(RequestContext->Irp, inputBuffer);
    // Use OutputBuffer only for buffer size check
    if (outputBufferLength < sizeof(REQUEST_OPLOCK_OUTPUT_BUFFER)) {
      return STATUS_BUFFER_TOO_SMALL;
    }
  }

  //
  //  If the oplock request is on a directory it must be for a Read or
  //  Read-Handle oplock only.
  //
  if ((DokanFCBFlagsIsSet(fcb, DOKAN_FILE_DIRECTORY)) &&
      ((fsControlCode != FSCTL_REQUEST_OPLOCK) ||
       !FsRtlOplockIsSharedRequest(RequestContext->Irp))) {

    DOKAN_LOG_FINE_IRP(RequestContext, "Only read oplock allowed for directories");
    return STATUS_INVALID_PARAMETER;
  }

  //
  //  Use a try finally to free the Fcb/Vcb
  //
  try {

    //
    //  We grab the Fcb exclusively for oplock requests, shared for oplock
    //  break acknowledgement.
    //
    if ((fsControlCode == FSCTL_REQUEST_OPLOCK_LEVEL_1) ||
        (fsControlCode == FSCTL_REQUEST_BATCH_OPLOCK) ||
        (fsControlCode == FSCTL_REQUEST_FILTER_OPLOCK) ||
        (fsControlCode == FSCTL_REQUEST_OPLOCK_LEVEL_2) ||
        ((fsControlCode == FSCTL_REQUEST_OPLOCK) &&
            FlagOn(inputBuffer->Flags, REQUEST_OPLOCK_INPUT_FLAG_REQUEST))
    ) {
      if (ReadAcquire(&vcb->Condition) != VcbGood) {
        status = STATUS_NO_SUCH_DEVICE;
        __leave;
      }

      DokanVCBLockRO(fcb->Vcb);
      acquiredVcb = TRUE;
      DokanFCBLockRW(fcb);
      acquiredFcb = TRUE;

      // Reject new requests after IRP_MJ_CLEANUP starts (published under
      // Fcb->MainResource RW in DokanDispatchCleanup) so a racing request
      // cannot be counted or granted after cleanup drains this handle.
      if ((ReadNoFence((LONG const volatile *)&fileObject->Flags) &
           FO_CLEANUP_COMPLETE) != 0) {
        status = STATUS_FILE_CLOSED;
        __leave;
      }

      oplockCount = DokanGetOplockRequestCount(RequestContext, dcb, fcb, ccb,
                                               fsControlCode);
    } else if ((fsControlCode == FSCTL_OPLOCK_BREAK_ACKNOWLEDGE) ||
               (fsControlCode == FSCTL_OPBATCH_ACK_CLOSE_PENDING) ||
               (fsControlCode == FSCTL_OPLOCK_BREAK_NOTIFY) ||
               (fsControlCode == FSCTL_OPLOCK_BREAK_ACK_NO_2) ||
               ((fsControlCode == FSCTL_REQUEST_OPLOCK) &&
                   FlagOn(inputBuffer->Flags, REQUEST_OPLOCK_INPUT_FLAG_ACK))
    ) {
      DokanFCBLockRO(fcb);
      acquiredFcb = TRUE;
    } else if (fsControlCode == FSCTL_REQUEST_OPLOCK) {
      //
      //  The caller didn't provide either REQUEST_OPLOCK_INPUT_FLAG_REQUEST or
      //  REQUEST_OPLOCK_INPUT_FLAG_ACK on the input buffer.
      //
      status = STATUS_INVALID_PARAMETER;
      __leave;
    } else {
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    //
    //  Fail batch, filter, and handle oplock requests if the file is marked
    //  for delete.
    //
    if (((fsControlCode == FSCTL_REQUEST_FILTER_OPLOCK) ||
         (fsControlCode == FSCTL_REQUEST_BATCH_OPLOCK) ||
         ((fsControlCode == FSCTL_REQUEST_OPLOCK) &&
          FlagOn(inputBuffer->RequestedOplockLevel,
                 OPLOCK_LEVEL_CACHE_HANDLE))) &&
        (DokanFCBIsPendingDeletion(fcb) || DokanFCBIsPosixUnlinked(fcb))) {
      status = STATUS_DELETE_PENDING;
      __leave;
    }

    ULONG level = 0;
    ULONG flags = 0;
    if (fsControlCode == FSCTL_REQUEST_OPLOCK) {
      level = inputBuffer->RequestedOplockLevel;
      flags = inputBuffer->Flags;
    }
    DokanMaybeLogOplockRequest(&logger, fcb, fsControlCode, oplockCount,
                               acquiredFcb, acquiredVcb, level, flags);

    //
    //  Call the FsRtl routine to grant/acknowledge oplock.
    //
    status = FsRtlOplockFsctrl(DokanGetFcbOplock(fcb), RequestContext->Irp,
                               oplockCount);
    DokanMaybeLogOplockResult(&logger, fcb, fsControlCode, level, flags,
                              status);
    //
    //  Once we call FsRtlOplockFsctrl, we no longer own the IRP and we should
    //  not complete it.
    //
    RequestContext->DoNotComplete = TRUE;

  } finally {

    //
    //  Release all of our resources
    //
    if (acquiredFcb) {
      DokanFCBUnlock(fcb);
    }
    if (acquiredVcb) {
      DokanVCBUnlock(fcb->Vcb);
    }
  }

  return status;
}

NTSTATUS
DokanVolumeUserFsRequest(__in PREQUEST_CONTEXT RequestContext) {
  switch (RequestContext->IrpSp->Parameters.FileSystemControl.FsControlCode) {
    case FSCTL_VOLUME_LABEL: {
      if (RequestContext->Vcb == NULL) {
        return STATUS_INVALID_DEVICE_REQUEST;
      }
      _Static_assert(sizeof(WCHAR) == sizeof(uint16_t),
                     "VOLUME_LABEL requires 16-bit WCHAR");
      _Static_assert(sizeof(VOLUME_LABEL) >= sizeof(WCHAR) &&
                         sizeof(VOLUME_LABEL) <= MAXULONG,
                     "VOLUME_LABEL size out of range");
      ULONG outputBufferLength = RequestContext->IrpSp->Parameters
                                     .FileSystemControl.OutputBufferLength;
      size_t bytesWritten = 0;
      if (!DokanCoreCopyVolumeLabel(
              (const uint16_t *)VOLUME_LABEL, sizeof(VOLUME_LABEL),
              (uint16_t *)RequestContext->Irp->AssociatedIrp.SystemBuffer,
              outputBufferLength, &bytesWritten)) {
        RequestContext->Irp->IoStatus.Information = 0;
        return STATUS_BUFFER_OVERFLOW;
      }
      RequestContext->Irp->IoStatus.Information = (ULONG)bytesWritten;
      InterlockedIncrement64(
          (LONG64 *)&RequestContext->Vcb->VolumeMetrics.FsctlVolumeLabelCount);
      return STATUS_SUCCESS;
    }

    case FSCTL_REQUEST_OPLOCK_LEVEL_1:
    case FSCTL_REQUEST_OPLOCK_LEVEL_2:
    case FSCTL_REQUEST_BATCH_OPLOCK:
    case FSCTL_OPLOCK_BREAK_ACKNOWLEDGE:
    case FSCTL_OPBATCH_ACK_CLOSE_PENDING:
    case FSCTL_OPLOCK_BREAK_NOTIFY:
    case FSCTL_OPLOCK_BREAK_ACK_NO_2:
    case FSCTL_REQUEST_FILTER_OPLOCK:
    case FSCTL_REQUEST_OPLOCK:
      return DokanOplockRequest(RequestContext);

    case FSCTL_LOCK_VOLUME:
    case FSCTL_UNLOCK_VOLUME:
      if (RequestContext->Vcb != NULL &&
          IsUnmountPendingVcb(RequestContext->Vcb)) {
        return STATUS_NO_SUCH_DEVICE;
      }
      return STATUS_SUCCESS;

    case FSCTL_IS_VOLUME_MOUNTED:
      if (RequestContext->Vcb != NULL &&
          !IsMounted(RequestContext->Vcb->DeviceObject)) {
        return STATUS_VOLUME_DISMOUNTED;
      }
      return STATUS_SUCCESS;

    case FSCTL_GET_REPARSE_POINT:
      return STATUS_NOT_A_REPARSE_POINT;
  }
  NTSTATUS status = DokanDispatchNetworkRedirectorFsctl(RequestContext);
  if (status != STATUS_INVALID_DEVICE_REQUEST) {
    return status;
  }
  DOKAN_LOG_FINE_IRP(
      RequestContext, "Unsupported FsControlCode %x",
      RequestContext->IrpSp->Parameters.FileSystemControl.FsControlCode);
  return STATUS_INVALID_DEVICE_REQUEST;
}

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
typedef struct _DOKAN_UNLOAD_DRIVER_CONTEXT {
  PUNICODE_STRING RegistryPath;
  NTSTATUS Status;
  BOOLEAN Ran;
} DOKAN_UNLOAD_DRIVER_CONTEXT, *PDOKAN_UNLOAD_DRIVER_CONTEXT;

static KSTART_ROUTINE DokanUnloadDriverSysProc;
static VOID DokanUnloadDriverSysProc(__in PVOID Context) {
  PDOKAN_UNLOAD_DRIVER_CONTEXT ctx = (PDOKAN_UNLOAD_DRIVER_CONTEXT)Context;
  ctx->Status = ZwUnloadDriver(ctx->RegistryPath);
  ctx->Ran = TRUE;
}

static NTSTATUS DokanHandleUnload(__in PREQUEST_CONTEXT RequestContext) {
  PDOKAN_GLOBAL dokanGlobal = RequestContext->DokanGlobal;
  PFILE_OBJECT fileObject = RequestContext->IrpSp->FileObject;
  if (dokanGlobal == NULL || fileObject == NULL ||
      FlagOn(fileObject->Flags, FO_STREAM_FILE)) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  if (!DokanIsCallerPrivileged(RequestContext)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Caller is not authorized to unload");
    return STATUS_ACCESS_DENIED;
  }

  DokanScanForDismountedVcb(dokanGlobal);

  KeEnterCriticalRegion();
  ExAcquireResourceExclusiveLite(&dokanGlobal->Resource, TRUE);
  LONG unloadState = ReadAcquire(&dokanGlobal->UnloadState);
  if (unloadState == DglGlobalDevicesDeleted) {
    ExReleaseResourceLite(&dokanGlobal->Resource);
    KeLeaveCriticalRegion();
    return STATUS_SUCCESS;
  }
  if (unloadState == DglUnloadInProgress) {
    ExReleaseResourceLite(&dokanGlobal->Resource);
    KeLeaveCriticalRegion();
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Unload busy: unload already in progress (state=%ld)",
                       unloadState);
    return STATUS_DEVICE_BUSY;
  }

  ExAcquireResourceExclusiveLite(&dokanGlobal->VcbListLock, TRUE);
  BOOLEAN hasVcbs = !IsListEmpty(&dokanGlobal->VcbList);
  LONG activeDisks = ReadAcquire(&dokanGlobal->ActiveDiskDevices);
  LONG activeWork = ReadAcquire(&dokanGlobal->ActiveWorkItems);
  ExReleaseResourceLite(&dokanGlobal->VcbListLock);

  ExAcquireResourceExclusiveLite(&dokanGlobal->MountPointListLock, TRUE);
  BOOLEAN hasMounts = !IsListEmpty(&dokanGlobal->MountPointList);
  ExReleaseResourceLite(&dokanGlobal->MountPointListLock);

  if (hasVcbs || hasMounts || activeDisks != 0 || activeWork != 0) {
    ExReleaseResourceLite(&dokanGlobal->Resource);
    KeLeaveCriticalRegion();
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Unload busy: hasVcbs=%lu hasMounts=%lu activeDisks=%ld "
                       "activeWork=%ld",
                       (ULONG)hasVcbs, (ULONG)hasMounts, activeDisks,
                       activeWork);
    return STATUS_DEVICE_BUSY;
  }

  InterlockedExchange(&dokanGlobal->UnloadState, DglUnloadInProgress);
  LONG activeControls = ReadAcquire(&dokanGlobal->ActiveControlHandles);
  if (activeControls > 1) {
    InterlockedExchange(&dokanGlobal->UnloadState, DglUnloadNone);
    ExReleaseResourceLite(&dokanGlobal->Resource);
    KeLeaveCriticalRegion();
    DOKAN_LOG_FINE_IRP(RequestContext, "Unload busy: activeControlHandles=%ld",
                       activeControls);
    return STATUS_DEVICE_BUSY;
  }
  ExReleaseResourceLite(&dokanGlobal->Resource);
  KeLeaveCriticalRegion();

  DOKAN_UNLOAD_DRIVER_CONTEXT unloadCtx;
  unloadCtx.RegistryPath = &dokanGlobal->RegistryPath;
  unloadCtx.Status = STATUS_INSUFFICIENT_RESOURCES;
  unloadCtx.Ran = FALSE;
  NTSTATUS runStatus = RunAsSystem(DokanUnloadDriverSysProc, &unloadCtx);
  // DokanStartSystemThread waits for the routine before failing if
  // ObReferenceObjectByHandle fails, so prefer unloadCtx.Status once it ran.
  NTSTATUS unloadStatus = unloadCtx.Ran ? unloadCtx.Status : runStatus;
  if (!NT_SUCCESS(unloadStatus)) {
    InterlockedExchange(&dokanGlobal->UnloadState, DglUnloadNone);
    DOKAN_LOG_FINE_IRP(RequestContext, "ZwUnloadDriver failed: 0x%x %s",
                       unloadStatus, DokanGetNTSTATUSStr(unloadStatus));
    return unloadStatus;
  }

  DokanTeardownGlobalDevices(dokanGlobal, TRUE);
  return STATUS_SUCCESS;
}
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS

NTSTATUS
DokanGlobalUserFsRequest(__in PREQUEST_CONTEXT RequestContext) {
  if (KeGetCurrentIrql() != PASSIVE_LEVEL || KeAreAllApcsDisabled()) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  switch (RequestContext->IrpSp->Parameters.FileSystemControl.FsControlCode) {
    case FSCTL_EVENT_START:
      return DokanEventStart(RequestContext);

    case FSCTL_EVENT_RELEASE:
      return DokanGlobalEventRelease(RequestContext);

#if DOKAN_ENABLE_OPTIONAL_FSCTLS
    case FSCTL_SET_DEBUG_MODE: {
      if (!DokanIsCallerPrivileged(RequestContext)) {
        DOKAN_LOG_FINE_IRP(RequestContext,
                           "Caller is not authorized to set debug mode");
        return STATUS_ACCESS_DENIED;
      }
      PULONG pDebug = NULL;
      GET_IRP_BUFFER_OR_RETURN(RequestContext->Irp, pDebug);
      const ULONG newDebug = *pDebug;
      if ((newDebug & ~DOKAN_DEBUG_VALID_MASK) != 0u) {
        DOKAN_LOG_FINE_IRP(RequestContext, "Invalid debug mode: 0x%lx",
                           newDebug);
        RequestContext->Irp->IoStatus.Information = 0;
        return STATUS_INVALID_PARAMETER;
      }
      (void)InterlockedExchange((volatile LONG *)&g_Debug, (LONG)newDebug);
      DOKAN_LOG_FINE_IRP(RequestContext, "Set debug mode: %lu", newDebug);
      return STATUS_SUCCESS;
    }

    case FSCTL_EVENT_MOUNTPOINT_LIST:
      return DokanGetMountPointList(RequestContext);

    case FSCTL_GET_VERSION: {
      ULONG *version;
      if (!PREPARE_OUTPUT(RequestContext->Irp, version,
                          /*SetInformationOnFailure=*/FALSE)) {
        return STATUS_BUFFER_TOO_SMALL;
      }
      *version = (ULONG)DOKAN_DRIVER_VERSION;
      return STATUS_SUCCESS;
    }

    case FSCTL_MOUNTPOINT_CLEANUP: {
      DOKAN_SESSION_CLEANUP_CALLER caller;
      NTSTATUS status =
          DokanCaptureSessionCleanupCaller(RequestContext, &caller);
      if (!NT_SUCCESS(status)) {
        DOKAN_LOG_FINE_IRP(RequestContext,
                           "Caller is not authorized for mount point cleanup");
        return status;
      }
      DokanRemoveSessionMountPoints(RequestContext->DokanGlobal, &caller);
      return STATUS_SUCCESS;
    }

    case FSCTL_UNLOAD:
      return DokanHandleUnload(RequestContext);
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
  }
  DOKAN_LOG_FINE_IRP(
      RequestContext, "Unsupported FsControlCode %x",
      RequestContext->IrpSp->Parameters.FileSystemControl.FsControlCode);
  return STATUS_INVALID_DEVICE_REQUEST;
}

VOID DokanPullEventsLocked(__in PDokanDCB Dcb, __inout PIRP Irp,
                           __in ULONG OutputBufferLength) {
  PIRP_LIST notifyEvent = &Dcb->NotifyEvent;
  PDRIVER_EVENT_CONTEXT workItem = NULL;
  PLIST_ENTRY workItemListEntry = NULL;
  ULONG workItemBytes = 0;
  ULONG currentIoctlBufferBytesRemaining = OutputBufferLength;
  PCHAR currentIoctlBuffer = (PCHAR)Irp->AssociatedIrp.SystemBuffer;

  ASSERT(KeGetCurrentIrql() == DISPATCH_LEVEL);
  if (currentIoctlBuffer == NULL || currentIoctlBufferBytesRemaining == 0) {
    return;
  }
  while (!IsListEmpty(&notifyEvent->ListHead)) {
    workItemListEntry = RemoveHeadList(&notifyEvent->ListHead);
    workItem =
        CONTAINING_RECORD(workItemListEntry, DRIVER_EVENT_CONTEXT, ListEntry);
    workItemBytes = workItem->EventContext.Length;
    ASSERT(workItemBytes <= EVENT_CONTEXT_MAX_SIZE);
    // Strict FIFO: return the first non-fitting item to the head and stop
    // without rotating so smaller events cannot overtake it or force an O(N)
    // scan under NotifyEvent.ListLock. Callers require OutputBufferLength >=
    // EVENT_CONTEXT_MAX_SIZE and every queued inline frame fits within it, so
    // a first-item miss (Information == 0) is only a defensive fallback that
    // callers report as STATUS_BUFFER_TOO_SMALL.
    if (currentIoctlBufferBytesRemaining < workItemBytes) {
      InsertHeadList(&notifyEvent->ListHead, &workItem->ListEntry);
      break;
    }
    RtlCopyMemory(currentIoctlBuffer, &workItem->EventContext, workItemBytes);
    currentIoctlBufferBytesRemaining -= workItemBytes;
    currentIoctlBuffer += workItemBytes;
    Irp->IoStatus.Information += workItemBytes;
    if (workItem->EventContext.MajorFunction == DOKAN_IRP_LOG_MESSAGE) {
      ASSERT(Dcb->QueuedLogEventCount > 0);
      --Dcb->QueuedLogEventCount;
    }
    DokanFree(workItem);
    if (!Dcb->AllowIpcBatching) {
      break;
    }
  }
}

typedef struct _DOKAN_PULL_INPUT {
  ULONG WaitTimeoutMs;
  ULONG Flags;
  ULONG64 SerialNumber;
  BOOLEAN HasReply;
  BOOLEAN NoPull;
} DOKAN_PULL_INPUT, *PDOKAN_PULL_INPUT;

static NTSTATUS DokanParsePullInput(__in PREQUEST_CONTEXT RequestContext,
                                    __out PDOKAN_PULL_INPUT Parsed) {
  RtlZeroMemory(Parsed, sizeof(*Parsed));
  ULONG inputBufferLength =
      RequestContext->IrpSp->Parameters.DeviceIoControl.InputBufferLength;
  if (inputBufferLength == 0) {
    return STATUS_SUCCESS;
  }
  const ULONG minHeaderSize = DOKAN_EVENT_INFO_HEADER_SIZE;
  PEVENT_INFORMATION eventInfo =
      (PEVENT_INFORMATION)RequestContext->Irp->AssociatedIrp.SystemBuffer;
  if (inputBufferLength < minHeaderSize || eventInfo == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  uint32_t nextOffset = 0u;
  DOKAN_CORE_REPLY_STEP_STATUS stepStatus = DokanCoreStepReplyBatch(
      inputBufferLength, /*offset=*/0u, minHeaderSize, eventInfo->Length,
      eventInfo->SerialNumber, /*last_serial_number=*/0ULL,
      RequestContext->Dcb->AllowIpcBatching != 0, /*allow_zero_sentinel=*/true,
      &nextOffset);
  // Defer multi-frame batching/trailing-fragment violations on live replies to
  // DokanCompleteIrp's pre-lock batch validation so bad-usage logging and
  // deferred unmount still run.
  if (stepStatus != DokanCoreReplyStepOk &&
      !(eventInfo->SerialNumber != 0 &&
        (stepStatus == DokanCoreReplyStepBatchDisabled ||
         stepStatus == DokanCoreReplyStepTruncated))) {
    return STATUS_INVALID_PARAMETER;
  }
  if (!DokanValidateEventInfoReserved(eventInfo,
                                      DOKAN_EVENT_INFO_VALID_FLAGS)) {
    return STATUS_INVALID_PARAMETER;
  }
  // Standalone SerialNumber == 0 control frames bypass DokanCompleteIrp and
  // carry no reply, inline payload, or create context; live replies
  // (SerialNumber != 0) validate BufferLength and Context in ValidateReplyBatch
  // so bad-usage logging and deferred unmount run on malformed replies.
  if (eventInfo->SerialNumber == 0 &&
      (eventInfo->BufferLength != 0 ||
       (eventInfo->Flags & DOKAN_EVENT_INFO_CREATE_REPLY) != 0u ||
       eventInfo->Context != 0)) {
    return STATUS_INVALID_PARAMETER;
  }
  Parsed->WaitTimeoutMs = eventInfo->PullEventTimeoutMs;
  Parsed->Flags = eventInfo->Flags;
  Parsed->SerialNumber = eventInfo->SerialNumber;
  Parsed->HasReply = (Parsed->SerialNumber != 0);
  Parsed->NoPull =
      (BOOLEAN)((eventInfo->Flags & DOKAN_EVENT_INFO_NO_PULL) != 0u);
  return STATUS_SUCCESS;
}

static NTSTATUS DokanPullEventsNonBlocking(__in PREQUEST_CONTEXT RequestContext,
                                           __in PDokanDCB Dcb,
                                           __in ULONG OutputBufferLength) {
  NTSTATUS pullStatus = STATUS_NO_SUCH_DEVICE;
  KIRQL oldIrql;
  KeAcquireSpinLock(&Dcb->NotifyEvent.ListLock, &oldIrql);
  // Keep non-blocking pulls alive until DokanDrainPullIrpQueue publishes
  // DcbDeletePending after DokanDeleteMountPoint completes.
  if (ReadAcquire(&Dcb->Condition) < DcbDeletePending &&
      RequestContext->Vcb != NULL) {
    WriteRelease8((CHAR volatile *)&RequestContext->Vcb->HasEventWait,
                  (CHAR)TRUE);
    RequestContext->Irp->IoStatus.Information = 0;
    if (OutputBufferLength != 0 && !IsListEmpty(&Dcb->NotifyEvent.ListHead)) {
      ASSERT(OutputBufferLength >= EVENT_CONTEXT_MAX_SIZE);
      DokanPullEventsLocked(Dcb, RequestContext->Irp, OutputBufferLength);
      pullStatus = (RequestContext->Irp->IoStatus.Information > 0)
                       ? STATUS_SUCCESS
                       : STATUS_BUFFER_TOO_SMALL;
    } else {
      pullStatus = STATUS_SUCCESS;
    }
  }
  KeReleaseSpinLock(&Dcb->NotifyEvent.ListLock, oldIrql);
  return pullStatus;
}

NTSTATUS DokanProcessAndPullEvents(__in PREQUEST_CONTEXT RequestContext) {
  // 1 - Validate and snapshot the optional reply header before completing IRPs.
  // A 0-byte input buffer or SerialNumber == 0 with exact frame size skips
  // DokanCompleteIrp (used on the initial pull, non-blocking probes, or after
  // requests with no kernel reply such as Close()).
  RequestContext->Irp->IoStatus.Information = 0;
  DOKAN_PULL_INPUT input;
  NTSTATUS status = DokanParsePullInput(RequestContext, &input);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Invalid pull input buffer");
    return status;
  }

  const BOOLEAN nonBlocking = (input.Flags & DOKAN_EVENT_INFO_NONBLOCKING) != 0;
  ULONG outputBufferLength =
      RequestContext->IrpSp->Parameters.DeviceIoControl.OutputBufferLength;
  // Reject non-zero undersized pull buffers before applying any reply or arming
  // event dispatch in both blocking and non-blocking modes so every pull (and
  // every IRP parked in PullIrpCsq) fits any inline EVENT_CONTEXT frame.
  // DOKAN_EVENT_INFO_NO_PULL never pulls NotifyEvent or parks, so it bypasses
  // this floor and only needs C * DOKAN_EVENT_CONTEXT_V3_0_SIZE bytes (checked
  // in DokanCompleteIrp).
  if (!input.NoPull && outputBufferLength != 0 &&
      outputBufferLength < EVENT_CONTEXT_MAX_SIZE) {
    return STATUS_BUFFER_TOO_SMALL;
  }
  if (outputBufferLength != 0 &&
      RequestContext->Irp->AssociatedIrp.SystemBuffer == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  if (input.HasReply) {
    status = DokanCompleteIrp(RequestContext);
    if (!NT_SUCCESS(status)) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Failed to process IRP");
      return status;
    }
    if (RequestContext->Irp->IoStatus.Information > 0) {
      // Inline DOKAN_IRP_ORPHAN_CREATE frame(s) were written into SystemBuffer;
      // return them immediately without pulling NotifyEvent, arming
      // HasEventWait, or parking in PullIrpCsq (including when nonBlocking).
      return STATUS_SUCCESS;
    }
  }

  if (input.NoPull) {
    RequestContext->Irp->IoStatus.Information = 0;
    return STATUS_SUCCESS;
  }

  PDokanDCB dcb = RequestContext->Dcb;
  if (nonBlocking) {
    return DokanPullEventsNonBlocking(RequestContext, dcb, outputBufferLength);
  }

  // 2 - A 0-byte output buffer is a send-only reply (or no-op); return without
  // arming HasEventWait or waiting.
  if (outputBufferLength == 0) {
    DOKAN_LOG_FINE_IRP(RequestContext, "No output buffer provided");
    return status;
  }

  // 3 - Atomically drain queued events or pend this IRP in PullIrpCsq using the
  // input parameters snapshotted before DokanPullEventsLocked overwrites
  // SystemBuffer.
  return DokanEnqueueOrPullEvents(dcb, RequestContext->Vcb, RequestContext->Irp,
                                  outputBufferLength, input.WaitTimeoutMs);
}

static NTSTATUS DokanActivateKeepalive(__in PREQUEST_CONTEXT RequestContext) {
  DOKAN_INIT_LOGGER(logger, RequestContext->DeviceObject->DriverObject,
                    IRP_MJ_FILE_SYSTEM_CONTROL);
  PFILE_OBJECT fileObject = RequestContext->IrpSp->FileObject;
  PDokanDCB dcb = RequestContext->Dcb;
  PDokanVCB vcb = RequestContext->Vcb;
  if (fileObject == NULL || FlagOn(fileObject->Flags, FO_STREAM_FILE) ||
      fileObject->FsContext2 != NULL) {
    return DokanLogError(
        &logger, STATUS_INVALID_DEVICE_REQUEST,
        L"Received FSCTL_ACTIVATE_KEEPALIVE on an invalid FileObject.");
  }
  if (vcb == NULL || !IsMounted(vcb->DeviceObject) ||
      IsUnmountPendingVcb(vcb)) {
    return DokanLogError(
        &logger, STATUS_NO_SUCH_DEVICE,
        L"Received FSCTL_ACTIVATE_KEEPALIVE on an unmounted volume.");
  }
  KIRQL oldIrql;
  KeAcquireSpinLock(&dcb->KeepAliveLock, &oldIrql);
  if ((ReadNoFence((LONG const volatile *)&fileObject->Flags) &
       FO_CLEANUP_COMPLETE) != 0) {
    KeReleaseSpinLock(&dcb->KeepAliveLock, oldIrql);
    return DokanLogError(
        &logger, STATUS_FILE_CLOSED,
        L"Received FSCTL_ACTIVATE_KEEPALIVE on a closing handle.");
  }
  PVOID prev = dcb->KeepAliveFileObject;
  if (prev == NULL) {
    WritePointerRelease((PVOID volatile *)&dcb->KeepAliveFileObject,
                        fileObject);
  }
  KeReleaseSpinLock(&dcb->KeepAliveLock, oldIrql);
  if (prev == NULL) {
    DokanLogInfo(&logger, L"Activating keepalive handle from process %lu.",
                 RequestContext->ProcessId);
    return STATUS_SUCCESS;
  }
  if (prev == fileObject) {
    return STATUS_SUCCESS;
  }
  return DokanLogError(&logger, STATUS_INVALID_DEVICE_STATE,
                       L"Received FSCTL_ACTIVATE_KEEPALIVE when keepalive was "
                       L"already activated or retired.");
}

static NTSTATUS DokanHandleNotifyPath(__in PREQUEST_CONTEXT RequestContext) {
  PDokanVCB vcb = RequestContext->Vcb;
  if (vcb == NULL || !IsMounted(vcb->DeviceObject) ||
      IsUnmountPendingVcb(vcb)) {
    return STATUS_NO_SUCH_DEVICE;
  }
  ULONG inputBufferLength =
      RequestContext->IrpSp->Parameters.FileSystemControl.InputBufferLength;
  PDOKAN_NOTIFY_PATH_INTERMEDIATE notifyInfo =
      (PDOKAN_NOTIFY_PATH_INTERMEDIATE)
          RequestContext->Irp->AssociatedIrp.SystemBuffer;
  ULONG headerOffset =
      (ULONG)FIELD_OFFSET(DOKAN_NOTIFY_PATH_INTERMEDIATE, Buffer);
  if (notifyInfo == NULL ||
      inputBufferLength < sizeof(DOKAN_NOTIFY_PATH_INTERMEDIATE) ||
      notifyInfo->Length > inputBufferLength - headerOffset) {
    return STATUS_BUFFER_TOO_SMALL;
  }
  if (notifyInfo->Length < sizeof(WCHAR) ||
      (notifyInfo->Length % sizeof(WCHAR)) != 0 ||
      notifyInfo->Buffer[0] != L'\\') {
    return STATUS_INVALID_PARAMETER;
  }
  UNICODE_STRING receivedBuffer;
  receivedBuffer.Length = notifyInfo->Length;
  receivedBuffer.MaximumLength = notifyInfo->Length;
  receivedBuffer.Buffer = notifyInfo->Buffer;
  DOKAN_LOG_FINE_IRP(RequestContext,
                     "CompletionFilter: %lu, Action: %lu, "
                     "Length: %hu, Path: \"%wZ\"",
                     notifyInfo->CompletionFilter, notifyInfo->Action,
                     receivedBuffer.Length, &receivedBuffer);
  NTSTATUS status = DokanNotifyReportChangeForVcb(
      RequestContext, vcb, &receivedBuffer, notifyInfo->CompletionFilter,
      notifyInfo->Action);
  if (status == STATUS_OBJECT_NAME_INVALID) {
    DokanCleanupAllChangeNotificationWaiters(vcb);
  }
  return status;
}

static BOOLEAN IsSupportedDiskControlFsctl(__in ULONG FsControlCode) {
  switch (FsControlCode) {
    case FSCTL_EVENT_PROCESS_N_PULL:
    case FSCTL_EVENT_RELEASE:
    case FSCTL_EVENT_WRITE:
    case FSCTL_ACTIVATE_KEEPALIVE:
    case FSCTL_GET_VOLUME_METRICS:
    case FSCTL_NOTIFY_PATH:
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
    case FSCTL_RESET_TIMEOUT:
    case FSCTL_GET_ACCESS_TOKEN:
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
      return TRUE;
    default:
      return FALSE;
  }
}

NTSTATUS
DokanDiskUserFsRequest(__in PREQUEST_CONTEXT RequestContext) {
  if (KeGetCurrentIrql() != PASSIVE_LEVEL || KeAreAllApcsDisabled()) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  REQUEST_CONTEXT requestContext = *RequestContext;
  if (requestContext.Dcb == NULL) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  ULONG fsControlCode =
      RequestContext->IrpSp->Parameters.FileSystemControl.FsControlCode;
  if (!IsSupportedDiskControlFsctl(fsControlCode)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Unsupported FsControlCode %x",
                       fsControlCode);
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  PFILE_OBJECT fileObject = RequestContext->IrpSp->FileObject;
  // Reject NULL, FO_STREAM_FILE, and FsContext2 != NULL objects unconditionally
  // before touching Dcb: stream file objects and FsContext2 != NULL objects
  // bypass DokanCleanupDiskFileObject on IRP_MJ_CLEANUP (which retires
  // keepalive and cancels parked pull IRPs). When forwarded from a VCB
  // (network redirector), also require one of this VCB's header tags
  // (VolumeFileHeader or PreStartFileHeader, rather than IsVolumeOpen alone)
  // before requestContext.Vcb is overwritten below so unowned objects without a
  // Vcb->OpenFileCount reference cannot touch Dcb, arm keepalive, or park pull
  // IRPs.
  if (fileObject == NULL || FlagOn(fileObject->Flags, FO_STREAM_FILE) ||
      fileObject->FsContext2 != NULL ||
      (RequestContext->Vcb != NULL &&
       !DokanIsOwnedVcbHeaderFileObject(RequestContext->Vcb, fileObject))) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  PDokanDCB dcb = requestContext.Dcb;
  NTSTATUS lockStatus =
      IoAcquireRemoveLock(&dcb->RemoveLock, RequestContext->Irp);
  if (!NT_SUCCESS(lockStatus)) {
    return (lockStatus == STATUS_DELETE_PENDING) ? STATUS_NO_SUCH_DEVICE
                                                 : lockStatus;
  }
  // TODO: Fake the request target the Vcb until we migrate the
  // following function to expected being called to a Dcb.
  requestContext.Vcb =
      (PDokanVCB)ReadPointerAcquire((PVOID const volatile *)&dcb->Vcb);
  NTSTATUS authStatus = DokanAuthorizeDiskControlCaller(&requestContext);
  if (!NT_SUCCESS(authStatus)) {
    IoReleaseRemoveLock(&dcb->RemoveLock, RequestContext->Irp);
    return authStatus;
  }
  if (fsControlCode == FSCTL_EVENT_RELEASE) {
    if (requestContext.Vcb == NULL) {
      IoReleaseRemoveLock(&dcb->RemoveLock, RequestContext->Irp);
      return STATUS_INVALID_PARAMETER;
    }
    PDEVICE_OBJECT volDeviceObject = requestContext.Vcb->DeviceObject;
    ObReferenceObject(volDeviceObject);
    IoReleaseRemoveLock(&dcb->RemoveLock, RequestContext->Irp);
    NTSTATUS releaseStatus =
        DokanEventRelease(&requestContext, volDeviceObject);
    ObDereferenceObject(volDeviceObject);
    return releaseStatus;
  }

  NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
  switch (fsControlCode) {
    case FSCTL_EVENT_PROCESS_N_PULL:
      status = DokanProcessAndPullEvents(&requestContext);
      break;
    case FSCTL_EVENT_WRITE:
      status = DokanEventWrite(&requestContext);
      break;
    case FSCTL_ACTIVATE_KEEPALIVE:
      status = DokanActivateKeepalive(&requestContext);
      break;
    case FSCTL_GET_VOLUME_METRICS:
      status = DokanGetVolumeMetrics(&requestContext);
      break;
    case FSCTL_NOTIFY_PATH:
      status = DokanHandleNotifyPath(&requestContext);
      break;
#if DOKAN_ENABLE_OPTIONAL_FSCTLS
    case FSCTL_RESET_TIMEOUT:
      status = DokanResetPendingIrpTimeout(&requestContext);
      break;
    case FSCTL_GET_ACCESS_TOKEN:
      status = DokanGetAccessToken(&requestContext);
      break;
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
    default:
      break;
  }
  IoReleaseRemoveLock(&dcb->RemoveLock, RequestContext->Irp);
  return status;
}

NTSTATUS
DokanUserFsRequest(__in PREQUEST_CONTEXT RequestContext) {
  DOKAN_LOG_IOCTL(
      RequestContext,
      RequestContext->IrpSp->Parameters.FileSystemControl.FsControlCode,
      "FileObject=%p", RequestContext->IrpSp->FileObject);
  if (RequestContext->DokanGlobal) {
    return DokanGlobalUserFsRequest(RequestContext);
  } else if (RequestContext->Vcb) {
    return DokanVolumeUserFsRequest(RequestContext);
  } else if (RequestContext->Dcb) {
    return DokanDiskUserFsRequest(RequestContext);
  }
  return STATUS_INVALID_DEVICE_REQUEST;
}


// Returns TRUE if |dcb| type matches |DCB| and FALSE otherwise.
BOOLEAN MatchDokanDCBType(__in PREQUEST_CONTEXT RequestContext,
                          __in PDokanDCB Dcb,
                          __in PDOKAN_LOGGER Logger,
                          __in BOOLEAN LogFailures) {
  UNREFERENCED_PARAMETER(RequestContext);
  UNREFERENCED_PARAMETER(Logger);
  if (!Dcb) {
    if (LogFailures) {
      DOKAN_LOG_FINE_IRP(RequestContext, "There is no DCB.");
    }
    return FALSE;
  }
  if (GetIdentifierType(Dcb) != DCB) {
    if (LogFailures) {
      DOKAN_LOG_FINE_IRP(RequestContext, "The DCB type is actually %s expected %s.",
                    DokanGetIdTypeStr(Dcb), STR(DCB));
    }
    return FALSE;
  }
  return TRUE;
}

PCHAR CreateSetReparsePointRequest(PREQUEST_CONTEXT RequestContext,
                                   PUNICODE_STRING SymbolicLinkName,
                                   PULONG Length) {
  UNREFERENCED_PARAMETER(RequestContext);
  *Length = 0;
  if (SymbolicLinkName == NULL || SymbolicLinkName->Buffer == NULL) {
    return NULL;
  }

  uint32_t totalBytes = 0;
  uint16_t reparseDataLength = 0;
  uint16_t substBytes = 0;
  uint16_t printOffset = 0;
  if (!DokanCoreCalcMountPointReparseSize(
          SymbolicLinkName->Length,
          FIELD_OFFSET(REPARSE_DATA_BUFFER, MountPointReparseBuffer.PathBuffer),
          REPARSE_DATA_BUFFER_HEADER_SIZE, MAXIMUM_REPARSE_DATA_BUFFER_SIZE,
          &totalBytes, &reparseDataLength, &substBytes, &printOffset)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Invalid mount point reparse target length %u",
                       SymbolicLinkName->Length);
    return NULL;
  }

  PREPARSE_DATA_BUFFER reparseData = DokanAllocZero(totalBytes);
  if (!reparseData) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Failed to allocate reparseData buffer");
    return NULL;
  }

  reparseData->ReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
  reparseData->ReparseDataLength = reparseDataLength;
  reparseData->MountPointReparseBuffer.SubstituteNameOffset = 0;
  reparseData->MountPointReparseBuffer.SubstituteNameLength = substBytes;
  reparseData->MountPointReparseBuffer.PrintNameOffset = printOffset;
  reparseData->MountPointReparseBuffer.PrintNameLength = 0;
  // FSCTL_SET_REPARSE_POINT expects a mount-point target ending with a
  // backslash, appended to PersistentSymbolicLinkName (\??\Volume{GUID}).
  RtlCopyMemory(reparseData->MountPointReparseBuffer.PathBuffer,
                SymbolicLinkName->Buffer, SymbolicLinkName->Length);
  reparseData->MountPointReparseBuffer
      .PathBuffer[substBytes / sizeof(WCHAR) - 1] = L'\\';

  *Length = totalBytes;
  return (PCHAR)reparseData;
}

static BOOLEAN IsMatchingMountPointReparseTarget(
    __in const UCHAR *SubstBuffer, __in uint32_t SubstBytes,
    __in const UNICODE_STRING *ExpectedTarget) {
  if (SubstBytes != (uint32_t)ExpectedTarget->Length + sizeof(WCHAR)) {
    return FALSE;
  }
  const WCHAR *substChars = (const WCHAR *)SubstBuffer;
  if (substChars[ExpectedTarget->Length / sizeof(WCHAR)] != L'\\') {
    return FALSE;
  }
  UNICODE_STRING actualPrefix;
  actualPrefix.Length = ExpectedTarget->Length;
  actualPrefix.MaximumLength = ExpectedTarget->Length;
  actualPrefix.Buffer = (PWCH)substChars;
  return RtlEqualUnicodeString(&actualPrefix, ExpectedTarget,
                               /*CaseInSensitive=*/TRUE);
}

typedef struct _DIRECTORY_REPARSE_HANDLE {
  HANDLE Handle;
  PUNICODE_STRING DirectoryStr;
  PIRP TopLevelIrp;
} DIRECTORY_REPARSE_HANDLE;

static VOID CloseDirectoryReparseHandle(
    __inout DIRECTORY_REPARSE_HANDLE *DirHandle) {
  if (DirHandle->DirectoryStr != NULL) {
    DokanFreeUnicodeString(DirHandle->DirectoryStr);
    DirHandle->DirectoryStr = NULL;
  }
  if (DirHandle->Handle != 0) {
    ZwClose(DirHandle->Handle);
    DirHandle->Handle = 0;
  }
  if (DirHandle->TopLevelIrp != NULL) {
    IoSetTopLevelIrp(DirHandle->TopLevelIrp);
    DirHandle->TopLevelIrp = NULL;
  }
}

static NTSTATUS OpenDirectoryReparseHandle(
    __in_opt PREQUEST_CONTEXT RequestContext, __in PUNICODE_STRING Path,
    __in ACCESS_MASK DesiredAccess, __in BOOLEAN ForceAccessCheck,
    __in PDOKAN_LOGGER Logger, __out DIRECTORY_REPARSE_HANDLE *DirHandle) {
  RtlZeroMemory(DirHandle, sizeof(*DirHandle));

  // Convert Dcb MountPoint \DosDevices\C:\foo to \??\C:\foo
  DirHandle->DirectoryStr = ChangePrefix(
      Path, &g_DosDevicesPrefix, TRUE /*HasPrefix*/, &g_ObjectManagerPrefix);
  if (DirHandle->DirectoryStr == NULL) {
    DokanLogError(Logger, STATUS_INVALID_PARAMETER,
                  L"Failed to change prefix for \"%wZ\"\n", Path);
    return STATUS_INVALID_PARAMETER;
  }

  if (RequestContext != NULL && RequestContext->IsTopLevelIrp) {
    DirHandle->TopLevelIrp = IoGetTopLevelIrp();
    IoSetTopLevelIrp(NULL);
  }

  ULONG objAttributes = OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE;
  ULONG createOptions = FILE_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT |
                        FILE_SYNCHRONOUS_IO_NONALERT;
  if (ForceAccessCheck) {
    objAttributes |= OBJ_FORCE_ACCESS_CHECK;
    if (RequestContext != NULL && DokanIsCallerPrivileged(RequestContext)) {
      createOptions |= FILE_OPEN_FOR_BACKUP_INTENT;
    }
  } else {
    createOptions |= FILE_OPEN_FOR_BACKUP_INTENT;
  }

  IO_STATUS_BLOCK ioStatusBlock;
  OBJECT_ATTRIBUTES objectAttributes;
  InitializeObjectAttributes(&objectAttributes, DirHandle->DirectoryStr,
                             objAttributes, NULL, NULL);
  DOKAN_LOG_FINE_IRP(RequestContext, "Open directory \"%wZ\"",
                     DirHandle->DirectoryStr);
  NTSTATUS status = ZwOpenFile(
      &DirHandle->Handle, DesiredAccess, &objectAttributes, &ioStatusBlock,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, createOptions);
  if (!NT_SUCCESS(status)) {
    DokanLogError(Logger, status,
                  L"OpenDirectoryReparseHandle - ZwOpenFile failed to open "
                  L"\"%wZ\"\n",
                  DirHandle->DirectoryStr);
    CloseDirectoryReparseHandle(DirHandle);
    return status;
  }
  return STATUS_SUCCESS;
}

NTSTATUS SetDirectoryReparsePoint(__in PDRIVER_OBJECT DriverObject,
                                  __in_opt PREQUEST_CONTEXT RequestContext,
                                  __in PUNICODE_STRING Path, __in PCHAR Input,
                                  __in ULONG Length) {
  DIRECTORY_REPARSE_HANDLE dirHandle;
  RtlZeroMemory(&dirHandle, sizeof(dirHandle));
  NTSTATUS status = STATUS_SUCCESS;
  DOKAN_INIT_LOGGER(logger, DriverObject, IRP_MJ_FILE_SYSTEM_CONTROL);

  __try {
    status = OpenDirectoryReparseHandle(
        RequestContext, Path,
        FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
        /*ForceAccessCheck=*/TRUE, &logger, &dirHandle);
    if (!NT_SUCCESS(status)) {
      __leave;
    }

    // NTFS FSCTL_SET_REPARSE_POINT overwrites an existing mount point when the
    // reparse tag matches. Reject directories that already hold a reparse point
    // (best-effort on the same handle; stale Dokan junctions are rejected on
    // purpose so callers remove them explicitly rather than clobbering
    // targets).
    IO_STATUS_BLOCK ioStatusBlock;
    FILE_ATTRIBUTE_TAG_INFORMATION tagInfo;
    RtlZeroMemory(&tagInfo, sizeof(tagInfo));
    status =
        ZwQueryInformationFile(dirHandle.Handle, &ioStatusBlock, &tagInfo,
                               sizeof(tagInfo), FileAttributeTagInformation);
    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status,
                    L"SetDirectoryReparsePoint - ZwQueryInformationFile on "
                    L"\"%wZ\" failed\n",
                    dirHandle.DirectoryStr);
      __leave;
    }
    if ((tagInfo.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
      status = STATUS_REPARSE_POINT_ENCOUNTERED;
      DokanLogError(&logger, status,
                    L"SetDirectoryReparsePoint - Directory \"%wZ\" already has "
                    L"a reparse point\n",
                    dirHandle.DirectoryStr);
      __leave;
    }

    status = ZwFsControlFile(dirHandle.Handle, NULL, NULL, NULL, &ioStatusBlock,
                             FSCTL_SET_REPARSE_POINT, Input, Length, NULL, 0);
    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status,
                    L"SetDirectoryReparsePoint - FSCTL_SET_REPARSE_POINT on "
                    L"\"%wZ\" failed\n",
                    dirHandle.DirectoryStr);
      __leave;
    }
  } __finally {
    CloseDirectoryReparseHandle(&dirHandle);
  }

  if (NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Success");
  }
  return status;
}

NTSTATUS DeleteVerifiedDirectoryReparsePoint(
    __in PDRIVER_OBJECT DriverObject, __in_opt PREQUEST_CONTEXT RequestContext,
    __in PUNICODE_STRING Path, __in PUNICODE_STRING ExpectedTarget) {
  DIRECTORY_REPARSE_HANDLE dirHandle;
  RtlZeroMemory(&dirHandle, sizeof(dirHandle));
  PUCHAR reparseBuf = NULL;
  NTSTATUS status = STATUS_SUCCESS;
  DOKAN_INIT_LOGGER(logger, DriverObject, IRP_MJ_FILE_SYSTEM_CONTROL);

  if (Path == NULL || ExpectedTarget == NULL ||
      ExpectedTarget->Buffer == NULL || ExpectedTarget->Length == 0 ||
      (ExpectedTarget->Length & 1u) != 0) {
    return STATUS_INVALID_PARAMETER;
  }

  __try {
    reparseBuf = DokanAllocZero(MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
    if (reparseBuf == NULL) {
      status = STATUS_INSUFFICIENT_RESOURCES;
      DokanLogError(&logger, status,
                    L"Failed to allocate reparse query buffer for \"%wZ\"\n",
                    Path);
      __leave;
    }

    status = OpenDirectoryReparseHandle(
        RequestContext, Path,
        FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
        /*ForceAccessCheck=*/FALSE, &logger, &dirHandle);
    if (!NT_SUCCESS(status)) {
      __leave;
    }

    IO_STATUS_BLOCK ioStatusBlock;
    status = ZwFsControlFile(dirHandle.Handle, NULL, NULL, NULL, &ioStatusBlock,
                             FSCTL_GET_REPARSE_POINT, NULL, 0, reparseBuf,
                             MAXIMUM_REPARSE_DATA_BUFFER_SIZE);
    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status,
                    L"DeleteVerifiedDirectoryReparsePoint - "
                    L"FSCTL_GET_REPARSE_POINT on \"%wZ\" failed\n",
                    dirHandle.DirectoryStr);
      __leave;
    }

    uint32_t substOffset = 0;
    uint32_t substBytes = 0;
    if (ioStatusBlock.Information > MAXIMUM_REPARSE_DATA_BUFFER_SIZE ||
        !DokanCoreParseMountPointReparseTarget(
            reparseBuf, (uint32_t)ioStatusBlock.Information,
            FIELD_OFFSET(REPARSE_DATA_BUFFER,
                         MountPointReparseBuffer.PathBuffer),
            REPARSE_DATA_BUFFER_HEADER_SIZE, IO_REPARSE_TAG_MOUNT_POINT,
            &substOffset, &substBytes)) {
      status = STATUS_IO_REPARSE_DATA_INVALID;
      DokanLogError(&logger, status,
                    L"DeleteVerifiedDirectoryReparsePoint - Reparse data on "
                    L"\"%wZ\" is not a valid mount point\n",
                    dirHandle.DirectoryStr);
      __leave;
    }

    if (!IsMatchingMountPointReparseTarget(reparseBuf + substOffset, substBytes,
                                           ExpectedTarget)) {
      status = STATUS_NOT_SAME_DEVICE;
      DokanLogInfo(&logger,
                   L"DeleteVerifiedDirectoryReparsePoint - Reparse target on "
                   L"\"%wZ\" does not match this Dokan volume; skipping "
                   L"delete.",
                   dirHandle.DirectoryStr);
      __leave;
    }

    REPARSE_GUID_DATA_BUFFER deleteInput;
    RtlZeroMemory(&deleteInput, sizeof(deleteInput));
    deleteInput.ReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
    status = ZwFsControlFile(dirHandle.Handle, NULL, NULL, NULL, &ioStatusBlock,
                             FSCTL_DELETE_REPARSE_POINT, &deleteInput,
                             REPARSE_GUID_DATA_BUFFER_HEADER_SIZE, NULL, 0);
    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status,
                    L"DeleteVerifiedDirectoryReparsePoint - "
                    L"FSCTL_DELETE_REPARSE_POINT on \"%wZ\" failed\n",
                    dirHandle.DirectoryStr);
      __leave;
    }
  } __finally {
    if (reparseBuf != NULL) {
      DokanFree(reparseBuf);
    }
    CloseDirectoryReparseHandle(&dirHandle);
  }

  return status;
}

static VOID DokanPublishMountManagerVolume(__in PDokanDCB Dcb,
                                           __in BOOLEAN IsDriveLetter,
                                           __in PDOKAN_LOGGER Logger) {
  BOOLEAN autoMountStateBackup = FALSE;
  BOOLEAN mountManagerLocked = FALSE;
  BOOLEAN autoMountDisabled = FALSE;
  __try {
    if (!IsDriveLetter) {
      KeEnterCriticalRegion();
      ExAcquireResourceExclusiveLite(&Dcb->Global->MountManagerLock, TRUE);
      mountManagerLocked = TRUE;
      // Query current AutoMount state so we can restore it afterward.
      NTSTATUS queryStatus = DokanQueryAutoMount(&autoMountStateBackup);
      if (!NT_SUCCESS(queryStatus)) {
        DokanLogError(Logger, queryStatus,
                      L"DokanQueryAutoMount failed; aborting Mount Manager "
                      L"volume arrival.");
        __leave;
      }

      // MountManager suggest workflow does not accept a path longer than a
      // drive letter mount point, so temporarily disable AutoMount to avoid
      // assigning a drive letter while creating our mount point.
      if (autoMountStateBackup) {
        NTSTATUS disableStatus = DokanSendAutoMount(FALSE);
        if (!NT_SUCCESS(disableStatus)) {
          DokanLogError(Logger, disableStatus,
                        L"DokanSendAutoMount(FALSE) failed; aborting Mount "
                        L"Manager volume arrival.");
          __leave;
        }
        autoMountDisabled = TRUE;
      }
    }
    NTSTATUS arrivalStatus =
        DokanSendVolumeArrivalNotification(Dcb->DiskDeviceName);
    if (!NT_SUCCESS(arrivalStatus)) {
      DokanLogError(Logger, arrivalStatus,
                    L"DokanSendVolumeArrivalNotification failed.");
    }
  } __finally {
    if (autoMountDisabled) {
      // Restore previous AutoMount state.
      NTSTATUS restoreStatus = DokanSendAutoMount(TRUE);
      if (!NT_SUCCESS(restoreStatus)) {
        DokanLogError(Logger, restoreStatus,
                      L"DokanSendAutoMount(TRUE) failed while restoring "
                      L"AutoMount state.");
      }
    }
    if (mountManagerLocked) {
      ExReleaseResourceLite(&Dcb->Global->MountManagerLock);
      KeLeaveCriticalRegion();
    }
  }
}

static VOID DokanPublishMountPoint(__in PDokanDCB Dcb,
                                   __in PDOKAN_LOGGER Logger) {
  if (ReadAcquire(&Dcb->Condition) >= DcbDismounting) {
    return;
  }
  BOOLEAN isDriveLetter = DokanIsDcbMountPointDriveLetter(Dcb);
  // Create mount point for the volume.
  if (ReadAcquire8((CHAR const volatile *)&Dcb->UseMountManager) != FALSE) {
    DokanPublishMountManagerVolume(Dcb, isDriveLetter, Logger);
  } else if (isDriveLetter) {
    NTSTATUS createStatus = DokanCreateMountPoint(Dcb);
    if (!NT_SUCCESS(createStatus)) {
      DokanLogError(Logger, createStatus,
                    L"DokanCreateMountPoint failed for legacy drive mount.");
    }
  }
}

// TODO: Change DDbgPrint in this function to DokanLogInfo when we have
// better logging.
NTSTATUS DokanMountVolume(__in PREQUEST_CONTEXT RequestContext) {
  PDokanDCB dcb = NULL;
  PDokanVCB vcb = NULL;
  PVPB vpb = NULL;
  PMOUNT_ENTRY mountEntry = NULL;
  PDEVICE_OBJECT volDeviceObject = NULL;
  PDRIVER_OBJECT driverObject = RequestContext->DeviceObject->DriverObject;
  NTSTATUS status = STATUS_UNRECOGNIZED_VOLUME;
  // Note: this can't live on DOKAN_GLOBAL because we can't reliably access that
  // in the case where we use this.
  static LONG hasMountedAnyDisk = 0;

  DOKAN_INIT_LOGGER(logger, driverObject, IRP_MJ_FILE_SYSTEM_CONTROL);
  DOKAN_LOG_FINE_IRP(RequestContext, "Mounting disk device.");

  PDEVICE_OBJECT targetDeviceObject =
      RequestContext->IrpSp->Parameters.MountVolume.DeviceObject;
  PDEVICE_OBJECT currentDeviceObject = targetDeviceObject;
  PDEVICE_OBJECT lowerDeviceObject = NULL;
  while (currentDeviceObject != NULL) {
    // Only inspect DeviceExtension after verifying the device belongs to this
    // driver; foreign drivers may have smaller or unrelated extensions.
    if (currentDeviceObject->DriverObject == driverObject) {
      PDokanDCB candidateDcb = currentDeviceObject->DeviceExtension;
      if (MatchDokanDCBType(RequestContext, candidateDcb, &logger,
                            /*LogFailures=*/!hasMountedAnyDisk)) {
        dcb = candidateDcb;
        break;
      }
    } else if (!hasMountedAnyDisk) {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "Skipping DeviceObject %p owned by a different driver (%p).",
          currentDeviceObject, currentDeviceObject->DriverObject);
    }

    PDEVICE_OBJECT nextDeviceObject =
        IoGetLowerDeviceObject(currentDeviceObject);
    if (lowerDeviceObject != NULL) {
      ObDereferenceObject(lowerDeviceObject);
    }
    lowerDeviceObject = nextDeviceObject;
    currentDeviceObject = lowerDeviceObject;
    if (currentDeviceObject != NULL && !hasMountedAnyDisk) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Processing the lower level DeviceObject, in case"
                         " this is a Dokan device wrapped by a filter.");
    }
  }
  if (lowerDeviceObject != NULL) {
    ObDereferenceObject(lowerDeviceObject);
  }
  if (dcb == NULL) {
    if (!hasMountedAnyDisk) {
      // We stop logging wrapped devices once we successfully mount any disk,
      // because otherwise these messages generate useless noise when the file
      // system gets random mount requests for non-dokan disks.
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "Not mounting because there is no matching DCB. This is"
          " expected, if a non-Dokan device is being mounted. If"
          " this prevents mounting, it may mean the Dokan"
          " device has its identity obscured by a filter driver.");
    }
    return STATUS_UNRECOGNIZED_VOLUME;
  }

  if (dcb->Global->DriverVersion != DOKAN_DRIVER_VERSION) {
    return DokanLogError(&logger, STATUS_UNRECOGNIZED_VOLUME,
                         L"The driver version of the disk does not match.");
  }

  NTSTATUS removeLockStatus =
      IoAcquireRemoveLock(&dcb->RemoveLock, RequestContext->Irp);
  if (!NT_SUCCESS(removeLockStatus)) {
    return DokanLogError(&logger, STATUS_DEVICE_REMOVED,
                         L"This is a remount try of the device.");
  }

  BOOLEAN isNetworkFileSystem = DokanIsNetworkFileSystem(dcb->VolumeDeviceType);
  BOOLEAN claimedMount = FALSE;
  BOOLEAN criticalRegionEntered = FALSE;
  BOOLEAN vcbListLocked = FALSE;
  BOOLEAN vcbResourceInitialized = FALSE;
  BOOLEAN posixRenameResourceInitialized = FALSE;
  BOOLEAN dirNotifyNameLockInitialized = FALSE;
  BOOLEAN notifySyncInitialized = FALSE;
  BOOLEAN volumeHeaderInitialized = FALSE;
  BOOLEAN timeoutThreadStarted = FALSE;
  BOOLEAN gcThreadStarted = FALSE;
  BOOLEAN vcbPublished = FALSE;

  __try {
    if (ReadAcquire(&dcb->Condition) >= DcbDismounting) {
      status = DokanLogError(&logger, STATUS_DEVICE_REMOVED,
                             L"This is a remount try of the device.");
      __leave;
    }

    KeEnterCriticalRegion();
    ExAcquireResourceExclusiveLite(&dcb->Resource, TRUE);
    if (ReadAcquire(&dcb->MountState) != DcbMountUnclaimed ||
        ReadPointerAcquire((PVOID const volatile *)&dcb->Vcb) != NULL ||
        ReadAcquire(&dcb->Condition) >= DcbDismounting) {
      ExReleaseResourceLite(&dcb->Resource);
      KeLeaveCriticalRegion();
      status = DokanLogError(&logger, STATUS_DEVICE_REMOVED,
                             L"This is a remount try of the device.");
      __leave;
    }
    InterlockedExchange(&dcb->MountState, DcbMountMounting);
    claimedMount = TRUE;
    DokanLogInfo(&logger,
                 L"Mounting volume using MountPoint \"%wZ\" device \"%wZ\"",
                 dcb->MountPoint, dcb->DiskDeviceName);
    ExReleaseResourceLite(&dcb->Resource);
    KeLeaveCriticalRegion();

    if (!isNetworkFileSystem) {
      status =
          IoCreateDevice(driverObject,                // DriverObject
                         sizeof(DokanVCB),            // DeviceExtensionSize
                         NULL,                        // DeviceName
                         dcb->VolumeDeviceType,       // DeviceType
                         dcb->DeviceCharacteristics,  // DeviceCharacteristics
                         FALSE,                       // Not Exclusive
                         &volDeviceObject);           // DeviceObject
    } else {
      status = DokanCreateSecureDevice(
          driverObject,                // DriverObject
          sizeof(DokanVCB),            // DeviceExtensionSize
          dcb->DiskDeviceName,         // DeviceName
          dcb->VolumeDeviceType,       // DeviceType
          dcb->DeviceCharacteristics,  // DeviceCharacteristics
          &sddl,                       // Default SDDL String
          &volDeviceObject);           // DeviceObject
    }

    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status,
                    isNetworkFileSystem ? L"DokanCreateSecureDevice failed."
                                        : L"IoCreateDevice failed.");
      __leave;
    }

    // Propagate the resolved per-mount sector size to both disk and network
    // (FILE_DEVICE_NETWORK_FILE_SYSTEM, Vpb == NULL) volume devices while
    // DO_DEVICE_INITIALIZING is still set so the I/O manager's
    // FO_NO_INTERMEDIATE_BUFFERING alignment checks and attaching filters see
    // it immediately.
    DokanSetDeviceSectorSize(volDeviceObject, dcb->SectorSize);

    if (isNetworkFileSystem && dcb->VolumeSecurityDescriptor != NULL) {
      status = DokanSetVolumeSecurity(volDeviceObject,
                                      dcb->VolumeSecurityDescriptor);
      if (!NT_SUCCESS(status)) {
        DokanLogError(&logger, status,
                      L"Failed to set network volume security descriptor.");
        __leave;
      }
      DokanLogInfo(&logger,
                   L"Set network volume security descriptor successfully.");
    }

    vcb = volDeviceObject->DeviceExtension;
    vcb->Identifier.Type = VCB;
    vcb->Identifier.Size = sizeof(DokanVCB);

    vcb->Global = dcb->Global;
    vcb->DeviceObject = volDeviceObject;
    // Owned by IopMountVolume until this routine returns NT_SUCCESS; do not
    // dereference on error exits.
    vcb->TargetDeviceObject = targetDeviceObject;
    vcb->Dcb = dcb;
    vcb->DispatchDriverLogs = dcb->DispatchDriverLogs;
    vcb->Condition = VcbNotMounted;
    vcb->OpenFileCount = 0;
    vcb->ResourceLogger.DriverObject = driverObject;
    vcb->ValidFcbMask = 0xffffffffffffffff;
    InitializeListHead(&vcb->VcbLinks);
    InitializeListHead(&vcb->ReplacedFcbList);
    InitializeListHead(&vcb->ActivePosixRenames);
    vcb->ActivePosixRenameCount = 0;
    vcb->ActivePosixRenameBytes = 0;

    status = ExInitializeResourceLite(&vcb->Resource);
    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status, L"Failed to initialize VCB resource.");
      __leave;
    }
    vcbResourceInitialized = TRUE;

    status = ExInitializeResourceLite(&vcb->PosixRenameResource);
    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status,
                    L"Failed to initialize VCB POSIX rename resource.");
      __leave;
    }
    posixRenameResourceInitialized = TRUE;

    RtlInitializeGenericTableAvl(&vcb->FcbTable, DokanCompareFcb,
                                 DokanAllocateFcbAvl, DokanFreeFcbAvl, vcb);

    status = ExInitializeResourceLite(&vcb->DirNotifyNameLock);
    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status,
                    L"Failed to initialize VCB dir notify name lock.");
      __leave;
    }
    dirNotifyNameLockInitialized = TRUE;

    InitializeListHead(&vcb->DirNotifyList);
    __try {
      FsRtlNotifyInitializeSync(&vcb->NotifySync);
      notifySyncInitialized = TRUE;
    } __except (GetExceptionCode() == STATUS_INSUFFICIENT_RESOURCES
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
      status = GetExceptionCode();
      DokanLogError(&logger, status, L"Failed to initialize VCB notify sync.");
      __leave;
    }

    ExInitializeFastMutex(&vcb->AdvancedFCBHeaderMutex);
    FsRtlSetupAdvancedHeader(&vcb->VolumeFileHeader,
                             &vcb->AdvancedFCBHeaderMutex);
    FsRtlSetupAdvancedHeader(&vcb->PreStartFileHeader,
                             &vcb->AdvancedFCBHeaderMutex);
    volumeHeaderInitialized = TRUE;

    KeInitializeEvent(&vcb->FcbGarbageCollectorStopEvent, NotificationEvent,
                      FALSE);
    // Initialize unconditionally so DokanStartFcbGarbageCollector is the sole
    // reader deciding whether to launch the GC thread.
    InitializeListHead(&vcb->FcbGarbageList);
    KeInitializeEvent(&vcb->FcbGarbageListNotEmpty, SynchronizationEvent,
                      FALSE);

    vcb->DismountWorkItem = IoAllocateWorkItem(volDeviceObject);
    if (vcb->DismountWorkItem == NULL) {
      status = DokanLogError(&logger, STATUS_INSUFFICIENT_RESOURCES,
                             L"Failed to allocate dismount retry work item.");
      __leave;
    }

    if (ReadAcquire(&dcb->Condition) >= DcbDismounting) {
      status = DokanLogError(&logger, STATUS_DEVICE_REMOVED,
                             L"This is a remount try of the device.");
      __leave;
    }

    // Start background threads before acquiring
    // VcbListLock/mountEntry->Resource so no ERESOURCE is held across
    // PsCreateSystemThread or failure-path joins.
    status = DokanStartCheckThread(dcb);
    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status, L"DokanStartCheckThread failed.");
      __leave;
    }
    timeoutThreadStarted = TRUE;

    status = DokanStartFcbGarbageCollector(vcb);
    if (!NT_SUCCESS(status)) {
      DokanLogError(&logger, status, L"DokanStartFcbGarbageCollector failed.");
      __leave;
    }
    gcThreadStarted = (vcb->FcbGarbageCollectorThread != NULL);

    // Acquire VcbListLock before FindMountEntryByName (MountPointListLock ->
    // MOUNT_ENTRY.Resource) to preserve the canonical lock hierarchy.
    KeEnterCriticalRegion();
    criticalRegionEntered = TRUE;
    ExAcquireResourceExclusiveLite(&dcb->Global->VcbListLock, TRUE);
    vcbListLocked = TRUE;

    mountEntry = FindMountEntryByName(dcb->Global, dcb->DiskDeviceName,
                                      /*ExclusiveLock=*/TRUE);
    if (mountEntry == NULL) {
      status = DokanLogError(&logger, STATUS_DEVICE_REMOVED,
                             L"MountEntry not found.");
      __leave;
    }
    if (ReadAcquire(&dcb->Condition) >= DcbDismounting) {
      status = DokanLogError(&logger, STATUS_DEVICE_REMOVED,
                             L"This is a remount try of the device.");
      __leave;
    }

    // All fallible steps succeeded; publish VCB/VPB state before setting
    // dcb->Vcb (full barrier) and clearing DO_DEVICE_INITIALIZING. Defer
    // MountControl.VolumeDeviceObject until after Mount Manager / MUP handoff.
    vpb = RequestContext->IrpSp->Parameters.MountVolume.Vpb;
    vcb->Vpb = vpb;
    SetLongFlag(volDeviceObject->Flags, DO_DIRECT_IO);
    InterlockedExchange(&vcb->Condition, VcbGood);
    InsertTailList(&dcb->Global->VcbList, &vcb->VcbLinks);
    DokanInitVpb(vpb, volDeviceObject);
    mountEntry->MountControl.MountOptions = dcb->MountOptions;
    InterlockedExchangePointer((PVOID volatile *)&dcb->Vcb, vcb);
    ClearLongFlag(volDeviceObject->Flags, DO_DEVICE_INITIALIZING);
    vcbPublished = TRUE;

    ExReleaseResourceLite(&mountEntry->Resource);
    mountEntry = NULL;
    ExReleaseResourceLite(&dcb->Global->VcbListLock);
    vcbListLocked = FALSE;
    KeLeaveCriticalRegion();
    criticalRegionEntered = FALSE;

    DokanPublishMountPoint(dcb, &logger);
    if (ReadAcquire(&dcb->Condition) < DcbDismounting) {
      DokanMaybeRegisterUncProvider(dcb);
    }

    KeEnterCriticalRegion();
    criticalRegionEntered = TRUE;
    mountEntry = FindMountEntryByName(dcb->Global, dcb->DiskDeviceName,
                                      /*ExclusiveLock=*/TRUE);
    if (mountEntry != NULL) {
      mountEntry->MountControl.VolumeDeviceObject = volDeviceObject;
      ExReleaseResourceLite(&mountEntry->Resource);
      mountEntry = NULL;
    }
    KeLeaveCriticalRegion();
    criticalRegionEntered = FALSE;

    InterlockedOr(&hasMountedAnyDisk, 1);
    DokanLogInfo(&logger, L"Mounting successfully done.");
    DOKAN_LOG_FINE_IRP(RequestContext, "Mounting successfully done.");
    status = STATUS_SUCCESS;
  } __finally {
    if (mountEntry != NULL) {
      ExReleaseResourceLite(&mountEntry->Resource);
    }
    if (vcbListLocked) {
      ExReleaseResourceLite(&dcb->Global->VcbListLock);
    }
    if (criticalRegionEntered) {
      KeLeaveCriticalRegion();
    }
    if (!vcbPublished) {
      if (gcThreadStarted) {
        DokanStopFcbGarbageCollectorThread(vcb);
      }
      if (timeoutThreadStarted) {
        DokanStopCheckThread(dcb);
      }
      if (vcb != NULL && vcb->DismountWorkItem != NULL) {
        IoFreeWorkItem(vcb->DismountWorkItem);
        vcb->DismountWorkItem = NULL;
      }
      if (volumeHeaderInitialized) {
        FsRtlTeardownPerStreamContexts(&vcb->PreStartFileHeader);
        FsRtlTeardownPerStreamContexts(&vcb->VolumeFileHeader);
      }
      if (notifySyncInitialized) {
        FsRtlNotifyUninitializeSync(&vcb->NotifySync);
      }
      if (dirNotifyNameLockInitialized) {
        ExDeleteResourceLite(&vcb->DirNotifyNameLock);
      }
      if (posixRenameResourceInitialized) {
        ExDeleteResourceLite(&vcb->PosixRenameResource);
      }
      if (vcbResourceInitialized) {
        ExDeleteResourceLite(&vcb->Resource);
      }
      if (volDeviceObject != NULL) {
        IoDeleteDevice(volDeviceObject);
      }
    }
    if (claimedMount) {
      if (!vcbPublished) {
        const NTSTATUS failStatus =
            NT_SUCCESS(status) ? STATUS_UNSUCCESSFUL : status;
        WriteRelease((LONG volatile *)&dcb->MountAttemptStatus,
                     (LONG)failStatus);
      }
      InterlockedExchange(&dcb->MountState,
                          vcbPublished ? DcbMountMounted : DcbMountFailed);
      KeSetEvent(&dcb->MountAttemptDoneEvent, 0, FALSE);
    }
    IoReleaseRemoveLock(&dcb->RemoveLock, RequestContext->Irp);
  }

  return status;
}

VOID DokanInitVpb(__in PVPB Vpb, __in PDEVICE_OBJECT VolumeDevice) {
  // VPB.VolumeLabel is a counted UTF-16 buffer (not NUL-terminated) of
  // MAXIMUM_VOLUME_LABEL_LENGTH bytes (32 WCHARs). Binding VOLUME_LABEL to a
  // WCHAR array rejects pointer and narrow-literal overrides at compile time,
  // and RtlCopyMemory preserves a full 32-WCHAR label without overwriting the
  // 32nd code unit with NUL.
  static const WCHAR kVolumeLabel[] = VOLUME_LABEL;
  // Compare against MAXIMUM_VOLUME_LABEL_LENGTH + sizeof(WCHAR) instead of
  // subtracting sizeof(WCHAR) so an empty L"" override does not fold to
  // 0 <= MAXIMUM_VOLUME_LABEL_LENGTH and trigger MSVC/WDK C4296.
  _Static_assert(
      sizeof(VOLUME_LABEL) >= sizeof(WCHAR) &&
          (sizeof(VOLUME_LABEL) % sizeof(WCHAR)) == 0 &&
          sizeof(VOLUME_LABEL) <= MAXIMUM_VOLUME_LABEL_LENGTH + sizeof(WCHAR),
      "VOLUME_LABEL exceeds VPB.VolumeLabel");
  _Static_assert(
      sizeof(kVolumeLabel) == sizeof(VOLUME_LABEL) &&
          MAXIMUM_VOLUME_LABEL_LENGTH <= RTL_FIELD_SIZE(VPB, VolumeLabel),
      "VOLUME_LABEL must fit VPB.VolumeLabel");
  if (Vpb != NULL) {
    const USHORT labelBytes = (USHORT)(sizeof(kVolumeLabel) - sizeof(WCHAR));
    Vpb->DeviceObject = VolumeDevice;
    RtlZeroMemory(Vpb->VolumeLabel, sizeof(Vpb->VolumeLabel));
    Vpb->VolumeLabelLength = labelBytes;
    RtlCopyMemory(Vpb->VolumeLabel, kVolumeLabel, labelBytes);
    Vpb->SerialNumber = 0x19831116;
  }
}

NTSTATUS
DokanDispatchFileSystemControl(__in PREQUEST_CONTEXT RequestContext) {
  switch (RequestContext->IrpSp->MinorFunction) {
    case IRP_MN_MOUNT_VOLUME:
      return DokanMountVolume(RequestContext);
    case IRP_MN_USER_FS_REQUEST:
      return DokanUserFsRequest(RequestContext);
  }
  DOKAN_LOG_FINE_IRP(RequestContext, "Unsupported MinorFunction %x",
                     RequestContext->IrpSp->MinorFunction);
  return STATUS_INVALID_DEVICE_REQUEST;
}
