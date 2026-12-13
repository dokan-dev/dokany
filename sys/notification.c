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

/*
IRP_MJ_READ:
DokanDispatchRead
  DokanRegisterPendingIrp
    # add IRP_MJ_READ to PendingIrp list
    RegisterPendingIrpMain(PendingIrp)
    # put MJ_READ event into NotifyEvent
    DokanEventNotification(NotifyEvent, EventContext)

FSCTL_EVENT_PROCESS_N_PULL:
  DokanProcessAndPullEvents
    # Pull the previously registered event
    PullEvents(NotifyEvent)

FSCTL_EVENT_PROCESS_N_PULL:
  DokanProcessAndPullEvents
    # Complete the IRP process by userland
    DokanCompleteIrp
    # Pull the new registered event
    PullEvents(NotifyEvent)
*/

#include "dokan.h"
#include "network.h"
#include "util/fcb.h"
#include "util/irp_buffer_helper.h"

VOID SetCommonEventContext(__in PREQUEST_CONTEXT RequestContext,
                           __in PEVENT_CONTEXT EventContext,
                           __in_opt PDokanCCB Ccb) {
  EventContext->MountId = RequestContext->Dcb->MountId;
  EventContext->MajorFunction = RequestContext->IrpSp->MajorFunction;
  EventContext->MinorFunction = RequestContext->IrpSp->MinorFunction;
  EventContext->Flags = RequestContext->IrpSp->Flags;

  if (Ccb) {
    EventContext->FileFlags = DokanCCBFlagsGet(Ccb);
  }

  EventContext->ProcessId = RequestContext->ProcessId;
}

PEVENT_CONTEXT
AllocateEventContextRaw(__in ULONG EventContextLength) {
  ULONG driverContextLength;
  PDRIVER_EVENT_CONTEXT driverEventContext;
  PEVENT_CONTEXT eventContext;

  if (EventContextLength < sizeof(EVENT_CONTEXT) ||
      EventContextLength > MAXULONG - sizeof(DRIVER_EVENT_CONTEXT)) {
    DOKAN_LOG("Invalid EventContextLength requested.");
    return NULL;
  }

  driverContextLength =
      EventContextLength - sizeof(EVENT_CONTEXT) + sizeof(DRIVER_EVENT_CONTEXT);
  driverEventContext = DokanAllocZero(driverContextLength);
  if (driverEventContext == NULL) {
    return NULL;
  }

  InitializeListHead(&driverEventContext->ListEntry);

  eventContext = &driverEventContext->EventContext;
  eventContext->Length = EventContextLength;

  return eventContext;
}

PEVENT_CONTEXT
AllocateEventContext(__in PREQUEST_CONTEXT RequestContext,
                     __in ULONG EventContextLength, __in_opt PDokanCCB Ccb) {
  PEVENT_CONTEXT eventContext;
  eventContext = AllocateEventContextRaw(EventContextLength);
  if (eventContext == NULL) {
    return NULL;
  }
  SetCommonEventContext(RequestContext, eventContext, Ccb);
  return eventContext;
}

VOID DokanFreeEventContext(__in PEVENT_CONTEXT EventContext) {
  PDRIVER_EVENT_CONTEXT driverEventContext =
      CONTAINING_RECORD(EventContext, DRIVER_EVENT_CONTEXT, EventContext);
  DokanFree(driverEventContext);
}

VOID DokanSignalNotifyIrpEventQueue(__in PDokanDCB Dcb) {
  ASSERT(KeGetCurrentIrql() == DISPATCH_LEVEL);
  if (!IsFlagOn(Dcb->Flags, DCB_DELETE_PENDING) &&
      !KeReadStateQueue(&Dcb->NotifyIrpEventQueue)) {
    KeInsertQueue(&Dcb->NotifyIrpEventQueue, &Dcb->NotifyIrpEventQueueList);
  }
}

VOID DokanEventNotification(__in PREQUEST_CONTEXT RequestContext,
                            __in PIRP_LIST NotifyEvent,
                            __in PEVENT_CONTEXT EventContext) {
  PDRIVER_EVENT_CONTEXT driverEventContext =
      CONTAINING_RECORD(EventContext, DRIVER_EVENT_CONTEXT, EventContext);

  InitializeListHead(&driverEventContext->ListEntry);

  ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL);

  KIRQL oldIrql;
  KeAcquireSpinLock(&NotifyEvent->ListLock, &oldIrql);
  InsertTailList(&NotifyEvent->ListHead, &driverEventContext->ListEntry);
  DokanSignalNotifyIrpEventQueue(RequestContext->Dcb);
  KeReleaseSpinLock(&NotifyEvent->ListLock, oldIrql);
}

// Moves the contents of the given Source list to Dest, discarding IRPs that
// have been canceled while waiting in the list. The IRPs that end up in Dest
// should then be acted on in some way that leads to their completion. The
// Source list is still usable and is empty after this function returns.
VOID MoveIrpList(__in PIRP_LIST Source, __out LIST_ENTRY* Dest) {
  PLIST_ENTRY listHead;
  PIRP_ENTRY irpEntry;
  KIRQL oldIrql;
  PIRP irp;

  InitializeListHead(Dest);

  ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL);
  KeAcquireSpinLock(&Source->ListLock, &oldIrql);

  while (!IsListEmpty(&Source->ListHead)) {
    listHead = RemoveHeadList(&Source->ListHead);
    irpEntry = CONTAINING_RECORD(listHead, IRP_ENTRY, ListEntry);
    irp = irpEntry->RequestContext.Irp;
    if (irp == NULL) {
      // this IRP has already been canceled
      ASSERT(irpEntry->CancelRoutineFreeMemory == FALSE);
      DokanFreeIrpEntry(irpEntry);
      continue;
    }

    if (IoSetCancelRoutine(irp, NULL) == NULL) {
      if (irpEntry->RequestContext.ForcedCanceled) {
        // DokanCreateIrpCancelRoutine already ran and set ForcedCanceled,
        // expecting the timeout thread to call DokanCancelCreateIrp. Forward
        // this entry to the destination so the caller can complete the IRP
        // rather than leaving it permanently orphaned.
        irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;
        InsertTailList(Dest, &irpEntry->ListEntry);
      } else {
        // Cancel routine will run as soon as we release the lock
        InitializeListHead(&irpEntry->ListEntry);
        irpEntry->CancelRoutineFreeMemory = TRUE;
      }
      continue;
    }
    irp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;
    InsertTailList(Dest, &irpEntry->ListEntry);
  }

  KeClearEvent(&Source->NotEmpty);
  KeReleaseSpinLock(&Source->ListLock, oldIrql);
}

VOID DokanCancelPendingIrp(__in PREQUEST_CONTEXT RequestContext,
                           __in NTSTATUS Status) {
  if (RequestContext->IrpSp->MajorFunction == IRP_MJ_CREATE &&
      RequestContext->IrpSp->FileObject != NULL &&
      RequestContext->IrpSp->FileObject->FsContext2 != NULL &&
      GetIdentifierType(RequestContext->IrpSp->FileObject->FsContext2) == CCB) {
    DokanCancelCreateIrp(RequestContext, Status);
  } else {
    if (RequestContext->IrpSp->MajorFunction == IRP_MJ_CLEANUP) {
      FsRtlEnterFileSystem();
      DokanExecuteCleanup(RequestContext);
      FsRtlExitFileSystem();
      // Windows FSDs must never fail IRP_MJ_CLEANUP once local handle state
      // has been torn down (see DokanDispatchCleanup).
      Status = STATUS_SUCCESS;
    } else if (RequestContext->IrpSp->MajorFunction == IRP_MJ_WRITE) {
      DokanFreePendingWriteEventContext(RequestContext->Irp);
    }
    RequestContext->Irp->IoStatus.Information = 0;
    DokanCompleteIrpRequest(RequestContext->Irp, Status);
  }
}

VOID ReleasePendingIrp(__in PIRP_LIST PendingIrp) {
  PLIST_ENTRY listHead;
  LIST_ENTRY completeList;
  LIST_ENTRY deferredList;
  PIRP_ENTRY irpEntry;
  REQUEST_CONTEXT requestContext;

  MoveIrpList(PendingIrp, &completeList);
  InitializeListHead(&deferredList);
  // Complete lock-free paging I/O first, then cancel remaining entries (with
  // CREATE/CLEANUP deferred to their pre-allocated CancelWorkItem) so unmount
  // never deadlocks on Fcb->MainResource behind a flush waiting on a paging
  // write that sits later in completeList.
  while (!IsListEmpty(&completeList)) {
    listHead = RemoveHeadList(&completeList);
    irpEntry = CONTAINING_RECORD(listHead, IRP_ENTRY, ListEntry);
    if (!DokanIsPagingIoIrp(irpEntry)) {
      InsertTailList(&deferredList, &irpEntry->ListEntry);
      continue;
    }
    requestContext = irpEntry->RequestContext;
    DOKAN_LOG_("[%s][%s] FileObject=%p",
               DokanGetMajorFunctionStr(requestContext.IrpSp->MajorFunction),
               DokanGetMinorFunctionStr(requestContext.IrpSp->MajorFunction,
                                        requestContext.IrpSp->MinorFunction),
               requestContext.IrpSp->FileObject);
    DokanCancelPendingIrp(&requestContext, STATUS_CANCELLED);
    DokanFreeIrpEntry(irpEntry);
  }
  while (!IsListEmpty(&deferredList)) {
    listHead = RemoveHeadList(&deferredList);
    irpEntry = CONTAINING_RECORD(listHead, IRP_ENTRY, ListEntry);
    requestContext = irpEntry->RequestContext;
    DOKAN_LOG_("[%s][%s] FileObject=%p",
               DokanGetMajorFunctionStr(requestContext.IrpSp->MajorFunction),
               DokanGetMinorFunctionStr(requestContext.IrpSp->MajorFunction,
                                        requestContext.IrpSp->MinorFunction),
               requestContext.IrpSp->FileObject);
    DokanQueueAsyncCancelPendingIrp(irpEntry, STATUS_CANCELLED);
  }
}

VOID ReleaseNotifyEvent(__in PIRP_LIST NotifyEvent) {
  PDRIVER_EVENT_CONTEXT driverEventContext;
  PLIST_ENTRY listHead;
  KIRQL oldIrql;

  ASSERT(KeGetCurrentIrql() <= DISPATCH_LEVEL);
  KeAcquireSpinLock(&NotifyEvent->ListLock, &oldIrql);

  while (!IsListEmpty(&NotifyEvent->ListHead)) {
    listHead = RemoveHeadList(&NotifyEvent->ListHead);
    driverEventContext =
        CONTAINING_RECORD(listHead, DRIVER_EVENT_CONTEXT, ListEntry);
    DokanFree(driverEventContext);
  }

  KeClearEvent(&NotifyEvent->NotEmpty);
  KeReleaseSpinLock(&NotifyEvent->ListLock, oldIrql);
}

VOID RetryIrps(__in PIRP_LIST PendingRetryIrp) {
  PLIST_ENTRY listHead;
  LIST_ENTRY retryList;
  PIRP_ENTRY irpEntry;

  MoveIrpList(PendingRetryIrp, &retryList);
  while (!IsListEmpty(&retryList)) {
    listHead = RemoveHeadList(&retryList);
    irpEntry = CONTAINING_RECORD(listHead, IRP_ENTRY, ListEntry);
    REQUEST_CONTEXT requestContext = irpEntry->RequestContext;
    if (requestContext.ForcedCanceled) {
      DokanCancelCreateIrp(&requestContext, STATUS_CANCELLED);
    } else if (IsUnmountPendingVcb(requestContext.Vcb)) {
      DokanCancelPendingIrp(&requestContext, STATUS_NO_SUCH_DEVICE);
    } else {
      DokanBuildRequest(requestContext.DeviceObject, requestContext.Irp);
    }
    // Keep irpEntry alive across retry/cancel so CancelWorkRundown is not
    // released before completion finishes.
    DokanFreeIrpEntry(irpEntry);
  }
}

KSTART_ROUTINE NotificationThread;
VOID NotificationThread(__in PVOID pDcb) {
  PKEVENT events[2];
  PKWAIT_BLOCK waitBlock;
  NTSTATUS status;
  PDokanDCB Dcb = pDcb;

  DOKAN_LOG("Start");

  waitBlock = DokanAlloc(sizeof(KWAIT_BLOCK) * 6);
  if (waitBlock == NULL) {
    DOKAN_LOG("Can't allocate WAIT_BLOCK");
    return;
  }
  events[0] = &Dcb->ReleaseEvent;
  events[1] = &Dcb->PendingRetryIrp.NotEmpty;
  do {
    status = KeWaitForMultipleObjects(2, events, WaitAny, Executive, KernelMode,
                                      FALSE, NULL, waitBlock);
    if (status == STATUS_WAIT_1) {
      RetryIrps(&Dcb->PendingRetryIrp);
    }
  } while (status != STATUS_WAIT_0);

  DokanFree(waitBlock);
  DOKAN_LOG("Stop");
}

NTSTATUS
DokanStartEventNotificationThread(__in PDokanDCB Dcb) {
  NTSTATUS status;
  HANDLE thread;

  KeResetEvent(&Dcb->ReleaseEvent);

  status = PsCreateSystemThread(&thread, THREAD_ALL_ACCESS, NULL, NULL, NULL,
                                (PKSTART_ROUTINE)NotificationThread, Dcb);

  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("Failed to create Thread %s", DokanGetNTSTATUSStr(status));
    return status;
  }

  ObReferenceObjectByHandle(thread, THREAD_ALL_ACCESS, NULL, KernelMode,
                            (PVOID *)&Dcb->EventNotificationThread, NULL);

  ZwClose(thread);

  return STATUS_SUCCESS;
}

VOID DokanStopEventNotificationThread(__in PDokanDCB Dcb) {
  DokanStopSystemThread(&Dcb->ReleaseEvent, &Dcb->EventNotificationThread);
}

VOID DokanCleanupAllChangeNotificationWaiters(__in PDokanVCB Vcb) {
  DokanVCBLockRW(Vcb);
  DOKAN_INIT_LOGGER(logger, Vcb->Dcb->DeviceObject->DriverObject, 0);
  DokanLogInfo(&logger, L"Cleaning up all change notification waiters.");
  FsRtlNotifyCleanupAll(Vcb->NotifySync, &Vcb->DirNotifyList);
  DokanVCBUnlock(Vcb);
}

VOID DokanStopFcbGarbageCollectorThread(__in PDokanVCB Vcb) {
  PKTHREAD gcThread = Vcb->FcbGarbageCollectorThread;
  if (gcThread != NULL) {
    ASSERT(KeGetCurrentIrql() <= APC_LEVEL);
    KeWaitForSingleObject(gcThread, Executive, KernelMode, FALSE, NULL);
    DokanVCBLockRW(Vcb);
    DokanForceFcbGarbageCollection(Vcb);
    Vcb->FcbGarbageCollectorThread = NULL;
    DokanVCBUnlock(Vcb);
    ObDereferenceObject(gcThread);
  }
}

NTSTATUS DokanEventRelease(__in_opt PREQUEST_CONTEXT RequestContext,
                           __in PDEVICE_OBJECT DeviceObject) {
  PDokanDCB dcb;
  PDokanVCB vcb;
  NTSTATUS status = STATUS_SUCCESS;
  DOKAN_INIT_LOGGER(logger,
                    DeviceObject == NULL ? NULL
                                         : DeviceObject->DriverObject,
                    0);

  if (DeviceObject == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  DokanLogInfo(&logger, L"Entered event release.");

  vcb = DeviceObject->DeviceExtension;
  if (GetIdentifierType(vcb) != VCB) {
    return DokanLogError(&logger, STATUS_INVALID_PARAMETER,
                         L"VCB being released has wrong identifier type.");
  }
  if (InterlockedCompareExchange(&vcb->ReleaseStarted, 1, 0) != 0 ||
      IsDeletePending(vcb->Dcb->DeviceObject) || IsUnmountPendingVcb(vcb)) {
    DokanLogInfo(&logger, L"Event release is already running for this volume.");
    return STATUS_SUCCESS;
  }
  dcb = vcb->Dcb;

  status = IoAcquireRemoveLock(&dcb->RemoveLock, RequestContext);
  if (!NT_SUCCESS(status)) {
    DokanLogError(&logger, status, L"IoAcquireRemoveLock failed in release.");
    return STATUS_DEVICE_REMOVED;
  }

  // as first delete the mountpoint
  // in case of MountManager some request because of delete
  // must be handled properly
  DokanDeleteMountPoint(RequestContext, dcb);

  // then mark the device for unmount pending
  SetLongFlag(vcb->Flags, VCB_DISMOUNT_PENDING);
  SetLongFlag(dcb->Flags, DCB_DELETE_PENDING);

  DokanLogInfo(&logger, L"Starting unmount for device \"%wZ\"",
                        dcb->DiskDeviceName);

  // Spinlock barrier: drain any in-flight NotifyEvent->ListLock holder
  // (DokanEventNotification / PullEvents) and publish DCB_DELETE_PENDING so
  // no KeInsertQueue call can race with or follow KeRundownQueue.
  {
    KIRQL oldIrql;
    KeAcquireSpinLock(&dcb->NotifyEvent.ListLock, &oldIrql);
    KeReleaseSpinLock(&dcb->NotifyEvent.ListLock, oldIrql);
  }

  // Wake all blocked pull threads regardless of KQUEUE::MaximumCount and
  // detach KQUEUE::ThreadListHead, then wait for all active/late pullers to
  // release PullEventRundown before draining lists or deleting devices.
  KeRundownQueue(&dcb->NotifyIrpEventQueue);
  ExWaitForRundownProtectionRelease(&dcb->PullEventRundown);

  ReleasePendingIrp(&dcb->PendingIrp);
  ReleasePendingIrp(&dcb->PendingRetryIrp);
  ReleaseNotifyEvent(&dcb->NotifyEvent);
  DokanStopCheckThread(dcb);
  DokanStopEventNotificationThread(dcb);

  // Note that the garbage collector thread also gets signalled to stop by
  // DokanStopEventNotificationThread. TODO: maybe separate out
  // the signal to stop.
  DokanStopFcbGarbageCollectorThread(vcb);
  ClearLongFlag(vcb->Flags, VCB_MOUNTED);

  // Wait for all in-flight cancel work items before tearing down device
  // objects.
  ExWaitForRundownProtectionRelease(&dcb->CancelWorkRundown);
  DokanCleanupAllChangeNotificationWaiters(vcb);
  IoReleaseRemoveLockAndWait(&dcb->RemoveLock, RequestContext);

  DokanDeleteDeviceObject(RequestContext, dcb);

  DokanLogInfo(&logger, L"Finished event release.");

  return status;
}

ULONG GetCurrentSessionId(__in PREQUEST_CONTEXT RequestContext) {
  ULONG sessionNumber;
  NTSTATUS status;

  status = IoGetRequestorSessionId(RequestContext->Irp, &sessionNumber);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "IoGetRequestorSessionId failed %s",
                       DokanGetNTSTATUSStr(status));
    return DOKAN_GLOBAL_SESSION_ID;
  }
  DOKAN_LOG_FINE_IRP(RequestContext, "Session number: %lu", sessionNumber);
  return sessionNumber;
}

// Returns TRUE (fail-closed) when the caller token is restricted, an
// AppContainer token, or runs below Medium integrity level. Because
// FSCTL_EVENT_RELEASE and FSCTL_SET_DEBUG_MODE use FILE_ANY_ACCESS on the
// global control device (DOKAN_GLOBAL_DEVICE_NAME, default Medium IL
// NO_WRITE_UP), a Low/Untrusted-IL, AppContainer, or restricted child process
// running as the same user can open the control device for
// FILE_READ_ATTRIBUTES and issue privileged control FSCTLs. Rejecting
// sandboxed tokens before both privilege and owner checks prevents sandboxed
// processes from unmounting volumes or changing the global debug mode.
static BOOLEAN IsSandboxedTokenHandle(__in HANDLE TokenHandle) {
  ULONG isAppContainer = 0;
  ULONG returnLength = 0;
  NTSTATUS status =
      ZwQueryInformationToken(TokenHandle, TokenIsAppContainer, &isAppContainer,
                              sizeof(isAppContainer), &returnLength);
  if (!NT_SUCCESS(status) || returnLength < sizeof(isAppContainer) ||
      isAppContainer != 0) {
    return TRUE;
  }

  union {
    TOKEN_MANDATORY_LABEL Label;
    UCHAR Buffer[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE];
  } labelStorage;
  RtlZeroMemory(&labelStorage, sizeof(labelStorage));
  status =
      ZwQueryInformationToken(TokenHandle, TokenIntegrityLevel, &labelStorage,
                              sizeof(labelStorage), &returnLength);
  if (!NT_SUCCESS(status) || returnLength < sizeof(TOKEN_MANDATORY_LABEL) ||
      labelStorage.Label.Label.Sid == NULL ||
      !RtlValidSid(labelStorage.Label.Label.Sid)) {
    return TRUE;
  }

  PUCHAR subAuthorityCount =
      RtlSubAuthorityCountSid(labelStorage.Label.Label.Sid);
  if (*subAuthorityCount == 0) {
    return TRUE;
  }

  ULONG integrityRid = *RtlSubAuthoritySid(labelStorage.Label.Label.Sid,
                                           (ULONG)(*subAuthorityCount - 1));
  return integrityRid < SECURITY_MANDATORY_MEDIUM_RID;
}

static BOOLEAN IsSandboxedCallerToken(__in PACCESS_TOKEN Token) {
  if (SeTokenIsRestricted(Token)) {
    return TRUE;
  }

  HANDLE tokenHandle = NULL;
  NTSTATUS status =
      ObOpenObjectByPointer(Token, OBJ_KERNEL_HANDLE, NULL, TOKEN_QUERY,
                            *SeTokenObjectType, KernelMode, &tokenHandle);
  if (!NT_SUCCESS(status) || tokenHandle == NULL) {
    return TRUE;
  }

  BOOLEAN sandboxed = IsSandboxedTokenHandle(tokenHandle);
  ZwClose(tokenHandle);
  return sandboxed;
}

// Checks whether the captured caller subject context represents an unsandboxed
// administrator or holds SeLoadDriverPrivilege (with at least
// SecurityImpersonation when impersonating). Optionally outputs the effective
// token so callers that perform additional owner checks avoid a second capture.
static BOOLEAN IsCallerPrivilegedSubjectContext(
    __inout PSECURITY_SUBJECT_CONTEXT SubjectContext,
    __in KPROCESSOR_MODE AccessMode, __out_opt PACCESS_TOKEN *EffectiveToken) {
  if (EffectiveToken != NULL) {
    *EffectiveToken = NULL;
  }

  // Reject anonymous/identification-level impersonation tokens before
  // inspecting privileges, group membership, or token user identity.
  if (SubjectContext->ClientToken != NULL &&
      SubjectContext->ImpersonationLevel < SecurityImpersonation) {
    return FALSE;
  }

  PACCESS_TOKEN token = SeQuerySubjectContextToken(SubjectContext);
  if (token == NULL || IsSandboxedCallerToken(token)) {
    return FALSE;
  }

  if (EffectiveToken != NULL) {
    *EffectiveToken = token;
  }

  // Elevated administrators (and LocalSystem) have BUILTIN\Administrators
  // enabled in their effective token even when SeLoadDriverPrivilege has not
  // been explicitly enabled in user mode.
  if (SeTokenIsAdmin(token)) {
    return TRUE;
  }

  PRIVILEGE_SET privilegeSet;
  privilegeSet.PrivilegeCount = 1;
  privilegeSet.Control = PRIVILEGE_SET_ALL_NECESSARY;
  privilegeSet.Privilege[0].Luid =
      RtlConvertLongToLuid(SE_LOAD_DRIVER_PRIVILEGE);
  privilegeSet.Privilege[0].Attributes = 0;

  SeLockSubjectContext(SubjectContext);
  BOOLEAN hasLoadDriverPrivilege =
      SePrivilegeCheck(&privilegeSet, SubjectContext, AccessMode);
  SeUnlockSubjectContext(SubjectContext);
  return hasLoadDriverPrivilege;
}

BOOLEAN DokanIsCallerPrivileged(__in PREQUEST_CONTEXT RequestContext) {
  if (RequestContext->Irp->RequestorMode == KernelMode) {
    return TRUE;
  }

  SECURITY_SUBJECT_CONTEXT subjectContext;
  SeCaptureSubjectContext(&subjectContext);
  BOOLEAN privileged = IsCallerPrivilegedSubjectContext(
      &subjectContext, RequestContext->Irp->RequestorMode,
      /*EffectiveToken=*/NULL);
  SeReleaseSubjectContext(&subjectContext);
  return privileged;
}

BOOLEAN DokanIsCallerAuthorizedForRelease(__in PREQUEST_CONTEXT RequestContext,
                                          __in_opt PDokanDCB Dcb) {
  if (RequestContext->Irp->RequestorMode == KernelMode) {
    return TRUE;
  }

  BOOLEAN authorized = FALSE;
  SECURITY_SUBJECT_CONTEXT subjectContext;
  PACCESS_TOKEN token = NULL;
  PTOKEN_USER callerUser = NULL;

  SeCaptureSubjectContext(&subjectContext);
  __try {
    if (IsCallerPrivilegedSubjectContext(
            &subjectContext, RequestContext->Irp->RequestorMode, &token)) {
      authorized = TRUE;
      __leave;
    }

    if (token == NULL || Dcb == NULL ||
        ReadAcquire(&Dcb->AuthContext.HasOwnerSid) == 0) {
      __leave;
    }

    // Compare against the immutable TokenOwner SID captured at UserMode
    // FSCTL_EVENT_START rather than querying the live device SD: a permissive
    // VolumeSecurityDescriptor granting WRITE_OWNER or WRITE_DAC on a disk
    // device would otherwise allow a non-owner to replace the device owner SID.
    // TokenOwner matches ObAssignSecurity (user SID for standard users;
    // BUILTIN\Administrators for elevated admins, keeping filtered admin tokens
    // rejected because they fail SeTokenIsAdmin above).
    NTSTATUS status =
        SeQueryInformationToken(token, TokenUser, (PVOID *)&callerUser);
    if (NT_SUCCESS(status) && callerUser != NULL &&
        callerUser->User.Sid != NULL &&
        RtlEqualSid(callerUser->User.Sid, (PSID)Dcb->AuthContext.OwnerSid)) {
      authorized = TRUE;
    }
  } __finally {
    if (callerUser != NULL) {
      ExFreePoolWithTag(callerUser, 0);
    }
    SeReleaseSubjectContext(&subjectContext);
  }

  return authorized;
}

static __inline LONG64 LuidToInt64(__in LUID Value) {
  return (LONG64)(((ULONG64)(ULONG)Value.HighPart << 32) |
                  (ULONG64)Value.LowPart);
}

static __inline LONG64 ReadModifiedId(__in LONG64 const volatile *Target) {
#if defined(_WIN64)
  return ReadNoFence64(Target);
#else
  return InterlockedCompareExchange64((LONG64 volatile *)Target, 0, 0);
#endif
}

// Ensures the cached process primary token itself satisfies the same policy as
// DokanIsCallerAuthorizedForRelease against AuthContext->OwnerSid (ignoring
// SeLoadDriverPrivilege, which safely falls back to the slow path).
static BOOLEAN IsPrimaryTokenAuthorizedForOwner(
    __in PACCESS_TOKEN PrimaryToken, __in HANDLE TokenHandle,
    __in PDOKAN_AUTH_CONTEXT AuthContext) {
  if (SeTokenIsAdmin(PrimaryToken)) {
    return TRUE;
  }
  if (ReadAcquire(&AuthContext->HasOwnerSid) == 0) {
    return FALSE;
  }
  union {
    TOKEN_USER User;
    UCHAR Buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
  } userStorage;
  ULONG returnLength = 0;
  NTSTATUS status = ZwQueryInformationToken(
      TokenHandle, TokenUser, &userStorage, sizeof(userStorage), &returnLength);
  return NT_SUCCESS(status) && returnLength >= sizeof(TOKEN_USER) &&
         userStorage.User.User.Sid != NULL &&
         RtlValidSid(userStorage.User.User.Sid) &&
         RtlEqualSid(userStorage.User.User.Sid, (PSID)AuthContext->OwnerSid);
}

// Reads TokenStatistics.ModifiedId BEFORE validating sandbox and owner/admin
// status so any concurrent in-place downgrade advances the live ModifiedId past
// *ModifiedIdOut and forces a subsequent cache miss. Caller must have already
// confirmed !SeTokenIsRestricted(PrimaryToken) (immutable per token object).
static BOOLEAN ValidateAndReadPrimaryTokenModifiedId(
    __in PACCESS_TOKEN PrimaryToken, __in HANDLE TokenHandle,
    __in PDOKAN_AUTH_CONTEXT AuthContext, __out PLONG64 ModifiedIdOut) {
  TOKEN_STATISTICS stats;
  ULONG returnLength = 0;
  NTSTATUS statStatus = ZwQueryInformationToken(
      TokenHandle, TokenStatistics, &stats, sizeof(stats), &returnLength);
  if (!NT_SUCCESS(statStatus) || returnLength < sizeof(stats)) {
    return FALSE;
  }
  if (IsSandboxedTokenHandle(TokenHandle) ||
      !IsPrimaryTokenAuthorizedForOwner(PrimaryToken, TokenHandle,
                                        AuthContext)) {
    return FALSE;
  }
  *ModifiedIdOut = LuidToInt64(stats.ModifiedId);
  return TRUE;
}

NTSTATUS
DokanCaptureStartAuthContext(__in PREQUEST_CONTEXT RequestContext,
                             __out PDOKAN_AUTH_CONTEXT AuthContext) {
  RtlZeroMemory(AuthContext, sizeof(*AuthContext));
  if (RequestContext->Irp->RequestorMode == KernelMode) {
    return STATUS_SUCCESS;
  }

  NTSTATUS status = STATUS_ACCESS_DENIED;
  SECURITY_SUBJECT_CONTEXT subjectContext;
  PTOKEN_OWNER tokenOwner = NULL;
  PACCESS_TOKEN primaryToken = NULL;
  HANDLE tokenHandle = NULL;

  SeCaptureSubjectContext(&subjectContext);
  __try {
    if (subjectContext.ClientToken != NULL &&
        subjectContext.ImpersonationLevel < SecurityImpersonation) {
      status = STATUS_ACCESS_DENIED;
      __leave;
    }

    PACCESS_TOKEN effectiveToken = SeQuerySubjectContextToken(&subjectContext);
    if (effectiveToken == NULL || IsSandboxedCallerToken(effectiveToken)) {
      status = STATUS_ACCESS_DENIED;
      __leave;
    }

    NTSTATUS ownerStatus = SeQueryInformationToken(effectiveToken, TokenOwner,
                                                   (PVOID *)&tokenOwner);
    if (!NT_SUCCESS(ownerStatus) || tokenOwner == NULL ||
        tokenOwner->Owner == NULL || !RtlValidSid(tokenOwner->Owner)) {
      status =
          NT_SUCCESS(ownerStatus) ? STATUS_INVALID_SECURITY_DESCR : ownerStatus;
      __leave;
    }

    ULONG sidLength = RtlLengthSid(tokenOwner->Owner);
    if (sidLength > sizeof(AuthContext->OwnerSid)) {
      status = STATUS_INVALID_SECURITY_DESCR;
      __leave;
    }

    RtlCopyMemory(AuthContext->OwnerSid, tokenOwner->Owner, sidLength);
    AuthContext->HasOwnerSid = 1;
    status = STATUS_SUCCESS;

    // Cache the calling process and its primary token only when the primary
    // token itself is unsandboxed and authorized for AuthContext->OwnerSid
    // (preserving the fast path for elevated/SYSTEM services impersonating a
    // user and for same-user mounts without ever widening access beyond
    // DokanIsCallerAuthorizedForRelease).
    PEPROCESS process = PsGetCurrentProcess();
    primaryToken = PsReferencePrimaryToken(process);
    if (primaryToken != NULL && !SeTokenIsRestricted(primaryToken)) {
      NTSTATUS openStatus = ObOpenObjectByPointer(
          primaryToken, OBJ_KERNEL_HANDLE, NULL, TOKEN_QUERY,
          *SeTokenObjectType, KernelMode, &tokenHandle);
      if (NT_SUCCESS(openStatus) && tokenHandle != NULL) {
        LONG64 modifiedId = 0;
        if (ValidateAndReadPrimaryTokenModifiedId(primaryToken, tokenHandle,
                                                  AuthContext, &modifiedId)) {
          ObReferenceObject(process);
          AuthContext->Process = process;
          AuthContext->PrimaryToken = primaryToken;
          AuthContext->PrimaryTokenHandle = tokenHandle;
          AuthContext->PrimaryTokenModifiedId = modifiedId;
          primaryToken = NULL;
          tokenHandle = NULL;
        }
      }
    }
  } __finally {
    if (tokenOwner != NULL) {
      ExFreePoolWithTag(tokenOwner, 0);
    }
    if (tokenHandle != NULL) {
      ZwClose(tokenHandle);
    }
    if (primaryToken != NULL) {
      PsDereferencePrimaryToken(primaryToken);
    }
    SeReleaseSubjectContext(&subjectContext);
  }

  return status;
}

VOID DokanCommitDcbAuthContext(__inout PDokanDCB Dcb,
                               __inout PDOKAN_AUTH_CONTEXT Source) {
  if (Dcb == NULL || Source == NULL) {
    ASSERT(FALSE);
    return;
  }
  ASSERT(Dcb->AuthContext.Process == NULL &&
         Dcb->AuthContext.PrimaryToken == NULL &&
         Dcb->AuthContext.PrimaryTokenHandle == NULL &&
         Dcb->AuthContext.HasOwnerSid == 0);
  if (Source->HasOwnerSid != 0) {
    RtlCopyMemory(Dcb->AuthContext.OwnerSid, Source->OwnerSid,
                  sizeof(Dcb->AuthContext.OwnerSid));
    WriteRelease(&Dcb->AuthContext.HasOwnerSid, 1);
  }
  WritePointerNoFence((PVOID volatile *)&Dcb->AuthContext.PrimaryToken,
                      Source->PrimaryToken);
  WritePointerNoFence((PVOID volatile *)&Dcb->AuthContext.PrimaryTokenHandle,
                      Source->PrimaryTokenHandle);
  Dcb->AuthContext.PrimaryTokenModifiedId = Source->PrimaryTokenModifiedId;
  WritePointerRelease((PVOID volatile *)&Dcb->AuthContext.Process,
                      Source->Process);
  RtlZeroMemory(Source, sizeof(*Source));
}

VOID DokanReleaseAuthContext(__inout PDOKAN_AUTH_CONTEXT AuthContext) {
  if (AuthContext == NULL) {
    return;
  }
  // Keep OwnerSid and HasOwnerSid intact so DokanGlobalEventRelease callers
  // holding only an Ob pointer reference to DiskDeviceObject never race reads.
  PEPROCESS process = (PEPROCESS)InterlockedExchangePointer(
      (PVOID volatile *)&AuthContext->Process, NULL);
  HANDLE tokenHandle = (HANDLE)InterlockedExchangePointer(
      (PVOID volatile *)&AuthContext->PrimaryTokenHandle, NULL);
  PACCESS_TOKEN primaryToken = (PACCESS_TOKEN)InterlockedExchangePointer(
      (PVOID volatile *)&AuthContext->PrimaryToken, NULL);
  if (tokenHandle != NULL) {
    ZwClose(tokenHandle);
  }
  if (primaryToken != NULL) {
    PsDereferencePrimaryToken(primaryToken);
  }
  if (process != NULL) {
    ObDereferenceObject(process);
  }
}

static BOOLEAN MatchesCachedMountAuth(__in PDokanDCB Dcb) {
  ASSERT(KeGetCurrentIrql() == PASSIVE_LEVEL);
  PEPROCESS mountProcess = (PEPROCESS)ReadPointerAcquire(
      (PVOID const volatile *)&Dcb->AuthContext.Process);
  if (mountProcess == NULL || PsGetCurrentProcess() != mountProcess) {
    return FALSE;
  }
  BOOLEAN copyOnOpen = FALSE;
  BOOLEAN effectiveOnly = FALSE;
  SECURITY_IMPERSONATION_LEVEL impersonationLevel = SecurityAnonymous;
  PACCESS_TOKEN impersonationToken = PsReferenceImpersonationToken(
      PsGetCurrentThread(), &copyOnOpen, &effectiveOnly, &impersonationLevel);
  if (impersonationToken != NULL) {
    PsDereferenceImpersonationToken(impersonationToken);
    return FALSE;
  }
  PACCESS_TOKEN mountPrimaryToken = (PACCESS_TOKEN)ReadPointerNoFence(
      (PVOID const volatile *)&Dcb->AuthContext.PrimaryToken);
  HANDLE tokenHandle = (HANDLE)ReadPointerNoFence(
      (PVOID const volatile *)&Dcb->AuthContext.PrimaryTokenHandle);
  if (mountPrimaryToken == NULL || tokenHandle == NULL) {
    return FALSE;
  }
  PACCESS_TOKEN currentToken = PsReferencePrimaryToken(mountProcess);
  if (currentToken == NULL) {
    return FALSE;
  }
  if (currentToken != mountPrimaryToken) {
    PsDereferencePrimaryToken(currentToken);
    return FALSE;
  }
  BOOLEAN match = FALSE;
  TOKEN_STATISTICS stats;
  ULONG returnLength = 0;
  NTSTATUS status = ZwQueryInformationToken(
      tokenHandle, TokenStatistics, &stats, sizeof(stats), &returnLength);
  if (NT_SUCCESS(status) && returnLength >= sizeof(stats)) {
    LONG64 currentId = LuidToInt64(stats.ModifiedId);
    LONG64 refreshedId = 0;
    if (currentId == ReadModifiedId(&Dcb->AuthContext.PrimaryTokenModifiedId)) {
      match = TRUE;
    } else if (ValidateAndReadPrimaryTokenModifiedId(currentToken, tokenHandle,
                                                     &Dcb->AuthContext,
                                                     &refreshedId)) {
      InterlockedExchange64(&Dcb->AuthContext.PrimaryTokenModifiedId,
                            refreshedId);
      match = TRUE;
    }
  }
  PsDereferencePrimaryToken(currentToken);
  return match;
}

NTSTATUS
DokanAuthorizeDiskControlCaller(__in PREQUEST_CONTEXT RequestContext) {
  PDokanDCB dcb = RequestContext->Dcb;
  if (dcb == NULL) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  if (DokanIsNetworkFileSystem(dcb->VolumeDeviceType) &&
      RequestContext->Vcb == NULL) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  if (RequestContext->Irp->RequestorMode == KernelMode ||
      MatchesCachedMountAuth(dcb)) {
    return STATUS_SUCCESS;
  }
  if (!DokanIsCallerAuthorizedForRelease(RequestContext, dcb)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext, "Caller is not authorized for disk control FSCTL 0x%lx",
        RequestContext->IrpSp->Parameters.FileSystemControl.FsControlCode);
    return STATUS_ACCESS_DENIED;
  }
  return STATUS_SUCCESS;
}

NTSTATUS DokanGlobalEventRelease(__in PREQUEST_CONTEXT RequestContext) {
  PDOKAN_UNICODE_STRING_INTERMEDIATE szMountPoint;
  DOKAN_CONTROL dokanControl;
  PMOUNT_ENTRY mountEntry;

  GET_IRP_UNICODE_STRING_INTERMEDIATE_OR_RETURN(RequestContext->Irp,
                                                szMountPoint);

  RtlZeroMemory(&dokanControl, sizeof(DOKAN_CONTROL));
  RtlStringCchCopyW(dokanControl.MountPoint, MAXIMUM_FILENAME_LENGTH,
                    L"\\DosDevices\\");
  if ((szMountPoint->Length / sizeof(WCHAR)) < 4) {
    dokanControl.MountPoint[12] = towupper(szMountPoint->Buffer[0]);
    dokanControl.MountPoint[13] = L':';
    dokanControl.MountPoint[14] = L'\0';
  } else {
    if ((szMountPoint->Length % sizeof(WCHAR)) != 0 ||
        szMountPoint->Length >=
            sizeof(dokanControl.MountPoint) - 12 * sizeof(WCHAR)) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Mount point buffer has invalid size");
      return STATUS_BUFFER_OVERFLOW;
    }
    RtlCopyMemory(&dokanControl.MountPoint[12], szMountPoint->Buffer,
                  szMountPoint->Length);
  }

  // FindMountEntry enforces session scoping for session-scoped mounts
  // (matching the caller's session or global DOKAN_GLOBAL_SESSION_ID).
  ULONG sessionId = GetCurrentSessionId(RequestContext);
  if (RequestContext->Irp->RequestorMode != KernelMode &&
      sessionId == DOKAN_GLOBAL_SESSION_ID) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Unable to resolve requestor session ID for %ws",
                       dokanControl.MountPoint);
    return STATUS_ACCESS_DENIED;
  }
  dokanControl.SessionId = sessionId;
  mountEntry = FindMountEntry(RequestContext->DokanGlobal, &dokanControl,
                              /*ExclusiveLock=*/FALSE);
  if (mountEntry == NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Cannot found device associated to mount point %ws",
                  dokanControl.MountPoint);
    return STATUS_BUFFER_TOO_SMALL;
  }

  // Pin DiskDeviceObject (holding inline immutable AuthContext.OwnerSid) and
  // VolumeDeviceObject before releasing mountEntry->Resource.
  PDEVICE_OBJECT volumeDeviceObject =
      mountEntry->MountControl.VolumeDeviceObject;
  PDEVICE_OBJECT diskDeviceObject = mountEntry->MountControl.DiskDeviceObject;
  if (volumeDeviceObject != NULL) {
    ObReferenceObject(volumeDeviceObject);
  }
  if (diskDeviceObject != NULL && diskDeviceObject != volumeDeviceObject) {
    ObReferenceObject(diskDeviceObject);
  }
  ExReleaseResourceLite(&mountEntry->Resource);

  PDokanDCB dcb =
      (diskDeviceObject != NULL && diskDeviceObject->DeviceExtension != NULL &&
       GetIdentifierType(diskDeviceObject->DeviceExtension) == DCB)
          ? (PDokanDCB)diskDeviceObject->DeviceExtension
          : NULL;
  NTSTATUS status;
  if (!DokanIsCallerAuthorizedForRelease(RequestContext, dcb)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Caller is not authorized to release mount point %ws",
                       dokanControl.MountPoint);
    status = STATUS_ACCESS_DENIED;
  } else if (volumeDeviceObject == NULL ||
             IsDeletePending(volumeDeviceObject)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Device is deleted");
    status = STATUS_DEVICE_REMOVED;
  } else if (!IsMounted(volumeDeviceObject)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Device is still not mounted, so an unmount not possible at this "
        "point");
    status = STATUS_DEVICE_BUSY;
  } else {
    status = DokanEventRelease(RequestContext, volumeDeviceObject);
  }

  if (diskDeviceObject != NULL && diskDeviceObject != volumeDeviceObject) {
    ObDereferenceObject(diskDeviceObject);
  }
  if (volumeDeviceObject != NULL) {
    ObDereferenceObject(volumeDeviceObject);
  }
  return status;
}
