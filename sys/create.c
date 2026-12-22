/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2025 Google, Inc.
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
#include "network.h"
#include "util/fcb.h"
#include "util/str.h"
#include "core/path_rules.h"

#ifdef ALLOC_PRAGMA
#pragma alloc_text(PAGE, DokanDispatchCreate)
#pragma alloc_text(PAGE, DokanCheckShareAccess)
#endif

static const UNICODE_STRING systemVolumeInformationFileName =
    RTL_CONSTANT_STRING(L"\\System Volume Information");

static const UNICODE_STRING snapvolCfgFileName =
    RTL_CONSTANT_STRING(L"\\snapvol.cfg");

// DokanAllocateCCB must be called with exlusive Fcb lock held.
PDokanCCB DokanAllocateCCB(__in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb) {
  PDokanCCB ccb = ExAllocateFromLookasideListEx(&g_DokanCCBLookasideList);

  if (ccb == NULL)
    return NULL;

  ASSERT(ccb != NULL);
  ASSERT(Fcb != NULL);

  RtlZeroMemory(ccb, sizeof(DokanCCB));

  ccb->Identifier.Type = CCB;
  ccb->Identifier.Size = sizeof(DokanCCB);

  ccb->Fcb = Fcb;
  DOKAN_LOG_FINE_IRP(RequestContext, "Allocated CCB=%p", ccb);

  InitializeListHead(&ccb->NextCCB);

  InsertTailList(&Fcb->NextCCB, &ccb->NextCCB);

  ccb->MountId = RequestContext->Dcb->MountId;
  ccb->ProcessId = PsGetCurrentProcessId();

  InterlockedIncrement(&Fcb->Vcb->CcbAllocated);
  return ccb;
}

VOID
DokanMaybeBackOutAtomicOplockRequest(__in PDokanCCB Ccb, __in PIRP Irp) {
  if (Ccb->AtomicOplockRequestPending) {
    FsRtlCheckOplockEx(DokanGetFcbOplock(Ccb->Fcb), Irp,
                       OPLOCK_FLAG_BACK_OUT_ATOMIC_OPLOCK, NULL, NULL,
                       NULL);
    Ccb->AtomicOplockRequestPending = FALSE;
    OplockDebugRecordFlag(Ccb->Fcb, DOKAN_OPLOCK_DEBUG_ATOMIC_BACKOUT);
  }
}

NTSTATUS
DokanFreeCCB(__in PREQUEST_CONTEXT RequestContext, __in PDokanCCB ccb) {
  PDokanFCB fcb;

  UNREFERENCED_PARAMETER(RequestContext);

  ASSERT(ccb != NULL);

  fcb = ccb->Fcb;
  if (!fcb) {
    return STATUS_SUCCESS;
  }

  DokanFCBLockRW(fcb);

  DOKAN_LOG_FINE_IRP(RequestContext, "Free CCB=%p", ccb);

  if (IsListEmpty(&ccb->NextCCB)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "WARNING. &ccb->NextCCB is empty. This should never happen, "
        "so check the behavior. Would produce BSOD ");
    DokanFCBUnlock(fcb);
    return STATUS_SUCCESS;
  } else {
    RemoveEntryList(&ccb->NextCCB);
    InitializeListHead(&ccb->NextCCB);
  }

  DokanFCBUnlock(fcb);

  if (ccb->SearchPattern) {
    DokanFree(ccb->SearchPattern);
  }

  ExFreeToLookasideListEx(&g_DokanCCBLookasideList, ccb);
  InterlockedIncrement(&fcb->Vcb->CcbFreed);

  return STATUS_SUCCESS;
}

static NTSTATUS DokanBuildCreateFileName(
    __in PREQUEST_CONTEXT RequestContext, __in PFILE_OBJECT FileObject,
    __in_opt const UNICODE_STRING *RelatedFileName, __out PWCHAR *OutFileName,
    __out ULONG *OutFileNameLength) {
  BOOLEAN needBackSlashAfterRelatedFile = FALSE;
  ULONG fileNameLength = 0;

  *OutFileName = NULL;
  *OutFileNameLength = 0;

  if (RelatedFileName != NULL) {
    if (FileObject->FileName.Length >= sizeof(WCHAR) &&
        FileObject->FileName.Buffer != NULL &&
        FileObject->FileName.Buffer[0] == L'\\') {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "When RelatedFileObject is specified, the file name should "
          "be relative path");
      return STATUS_INVALID_PARAMETER;
    }

    bool insertSeparator = false;
    size_t joinedBytes = 0;
    if (!DokanCorePlanRelativeName(
            (const uint16_t *)RelatedFileName->Buffer, RelatedFileName->Length,
            (const uint16_t *)FileObject->FileName.Buffer,
            FileObject->FileName.Length, &insertSeparator, &joinedBytes)) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Invalid or overlong relative file name composition "
                         "(RelatedLength=%hu, FileNameLength=%hu)",
                         RelatedFileName->Length, FileObject->FileName.Length);
      return STATUS_OBJECT_NAME_INVALID;
    }
    needBackSlashAfterRelatedFile = (BOOLEAN)insertSeparator;
    fileNameLength = (ULONG)joinedBytes;
  } else {
    if (FileObject->FileName.Length > 0 &&
        FileObject->FileName.Buffer == NULL) {
      return STATUS_OBJECT_NAME_INVALID;
    }
    fileNameLength = FileObject->FileName.Length;
  }

  // don't open file like stream
  if (!RequestContext->Dcb->UseAltStream &&
      DokanSearchUnicodeStringChar(&FileObject->FileName, L':') != -1) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Alternate stream");
    return STATUS_INVALID_PARAMETER;
  }

  // "+ sizeof(WCHAR)" is for the trailing NUL character.
  PWCHAR fileName = DokanAllocZero(fileNameLength + sizeof(WCHAR));
  if (fileName == NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Can't allocatePool for fileName");
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  if (RelatedFileName != NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext, "RelatedFileName=\"%wZ\"",
                       RelatedFileName);
    RtlCopyMemory(fileName, RelatedFileName->Buffer, RelatedFileName->Length);
    if (needBackSlashAfterRelatedFile) {
      fileName[RelatedFileName->Length / sizeof(WCHAR)] = L'\\';
    }
    if (FileObject->FileName.Length > 0) {
      RtlCopyMemory((PCHAR)fileName + RelatedFileName->Length +
                        (needBackSlashAfterRelatedFile ? sizeof(WCHAR) : 0),
                    FileObject->FileName.Buffer, FileObject->FileName.Length);
    }
    DOKAN_LOG_FINE_IRP(RequestContext, "Absolute FileName=\"%ls\"", fileName);
  } else if (FileObject->FileName.Length > 0) {
    RtlCopyMemory(fileName, FileObject->FileName.Buffer,
                  FileObject->FileName.Length);
  }

  // Remove possible UNCName prefix
  DokanStripUncPrefix(RequestContext->Dcb, fileName, &fileNameLength);

  if (!DokanCoreValidateCreatePath((const uint16_t *)fileName,
                                   fileNameLength)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Rejected malformed create path (Length=%lu)",
                       fileNameLength);
    DokanFree(fileName);
    return STATUS_OBJECT_NAME_INVALID;
  }

  // Strip a single trailing backslash only after validation so consecutive
  // trailing backslashes (e.g. \dir\\ or \\\ root) are rejected first.
  if (fileNameLength > sizeof(WCHAR) &&
      fileName[fileNameLength / sizeof(WCHAR) - 1] == L'\\') {
    fileNameLength -= sizeof(WCHAR);
    fileName[fileNameLength / sizeof(WCHAR)] = L'\0';
  }

  *OutFileName = fileName;
  *OutFileNameLength = fileNameLength;
  return STATUS_SUCCESS;
}

// Computes the Vcb->FcbTable lookup key (slice of FileName, no allocation) and
// whether the original FileName must be forwarded in EVENT_CONTEXT rather than
// Fcb->FileName. Returns STATUS_INVALID_PARAMETER when SL_OPEN_TARGET_DIRECTORY
// targets volume root `\` (no parent directory per [MS-FSA 2.1.5.1.2]).
static NTSTATUS DokanComputeCreateLookupKey(
    __in PDokanDCB Dcb, __in_bcount(FileNameLength) PWCHAR FileName,
    __in ULONG FileNameLength, __in BOOLEAN OpenTargetDirectory,
    __out PUNICODE_STRING OutLookupKey,
    __out BOOLEAN *OutUseOriginalFileNameForEvent) {
  OutLookupKey->Buffer = NULL;
  OutLookupKey->Length = 0;
  OutLookupKey->MaximumLength = 0;
  *OutUseOriginalFileNameForEvent = FALSE;

  size_t keyLength = FileNameLength;
  if (OpenTargetDirectory) {
    if (!DokanCoreParentSpan((const uint16_t *)FileName, FileNameLength,
                             &keyLength)) {
      return STATUS_INVALID_PARAMETER;
    }
    *OutUseOriginalFileNameForEvent = TRUE;
  } else if (Dcb->UseAltStream) {
    keyLength = DokanCoreTrimDefaultDataStream((const uint16_t *)FileName,
                                               FileNameLength);
    if (keyLength < FileNameLength) {
      *OutUseOriginalFileNameForEvent = TRUE;
    }
  }

  *OutLookupKey = DokanWrapUnicodeString(FileName, (USHORT)keyLength);
  return STATUS_SUCCESS;
}

static BOOLEAN DokanDoesFcbMatchKey(__in PDokanDCB Dcb, __in PDokanFCB Fcb,
                                    __in const UNICODE_STRING *ExpectedKey) {
  return RtlEqualUnicodeString(
      &Fcb->FileName, ExpectedKey,
      !(Dcb->MountOptions & DOKAN_EVENT_CASE_SENSITIVE));
}

static BOOLEAN DokanIsFcbDetachedOrUnlinked(__in PDokanFCB Fcb) {
  return (
      BOOLEAN)(ReadAcquire8((CHAR const volatile *)&Fcb->Unlinked) != FALSE ||
               ReadAcquire8((CHAR const volatile *)&Fcb->ReplacedByRename) !=
                   FALSE);
}

// Must be called with DokanFCBLockRW(Fcb) held exclusively. Releases the FCB
// lock before calling DokanFreeFCB so Vcb->Resource -> Fcb->MainResource order
// is strictly preserved.
static VOID DokanUnwindRetryCreateState(__in PREQUEST_CONTEXT RequestContext,
                                        __in PFILE_OBJECT FileObject,
                                        __in PDokanCCB Ccb,
                                        __in PDokanFCB Fcb) {
  ASSERT(!Ccb->PendingCreateCounted);
  Ccb->OplockBreakInProgress = FALSE;
  DokanMaybeBackOutAtomicOplockRequest(Ccb, RequestContext->Irp);
  DokanRemoveShareAccessIfAdded(FileObject, Ccb);
  DokanFreeCCB(RequestContext, Ccb);
  FileObject->FsContext = NULL;
  FileObject->FsContext2 = NULL;
  FileObject->SectionObjectPointer = NULL;
  DokanFCBUnlock(Fcb);
  DokanFreeFCB(RequestContext->Vcb, Fcb);
}

// Bounded retry limit for re-resolving an FCB when a concurrent rename or final
// delete cleanup invalidates the lookup between DokanGetFCB and DokanFCBLockRW.
#define DOKAN_CREATE_FCB_LOOKUP_ATTEMPTS 8

// Validates a parked retry CCB/FCB under Fcb->MainResource. Returns TRUE with
// *OutFcb exclusively locked and *OutCcb set when the parked FCB is still live
// and matches ExpectedKey; returns FALSE when not a retry or after unwinding a
// stale retry CCB/FCB.
static BOOLEAN DokanTryReuseRetryCreateFcb(
    __in PREQUEST_CONTEXT RequestContext, __in PFILE_OBJECT FileObject,
    __in const UNICODE_STRING *ExpectedKey, __out PDokanFCB *OutFcb,
    __out PDokanCCB *OutCcb) {
  *OutFcb = NULL;
  *OutCcb = NULL;

  if (FileObject->FsContext2 == NULL) {
    return FALSE;
  }
  PDokanCCB retryCcb = FileObject->FsContext2;
  if (GetIdentifierType(retryCcb) != CCB ||
      !DokanCCBFlagsIsSet(retryCcb, DOKAN_RETRY_CREATE)) {
    return FALSE;
  }

  DokanCCBFlagsClearBit(retryCcb, DOKAN_RETRY_CREATE);
  PDokanFCB retryFcb = retryCcb->Fcb;
  OplockDebugRecordFlag(retryFcb, DOKAN_OPLOCK_DEBUG_CREATE_RETRIED);

  DokanFCBLockRW(retryFcb);
  BOOLEAN stale =
      DokanIsFcbDetachedOrUnlinked(retryFcb) ||
      !DokanDoesFcbMatchKey(RequestContext->Dcb, retryFcb, ExpectedKey);
  if (!stale) {
    *OutFcb = retryFcb;
    *OutCcb = retryCcb;
    return TRUE;
  }

  DOKAN_LOG_FINE_IRP(
      RequestContext,
      "Retried create FCB=%p is stale (Unlinked=%u Detached=%u "
      "FcbName=\"%wZ\"); unwinding to fresh lookup",
      retryFcb,
      (ULONG)(ReadAcquire8((CHAR const volatile *)&retryFcb->Unlinked) !=
              FALSE),
      (ULONG)(ReadAcquire8(
                  (CHAR const volatile *)&retryFcb->ReplacedByRename) != FALSE),
      &retryFcb->FileName);
  DokanUnwindRetryCreateState(RequestContext, FileObject, retryCcb, retryFcb);
  return FALSE;
}

// Resolves and exclusively locks a live, key-matching FCB for IRP_MJ_CREATE.
// On STATUS_SUCCESS, *OutFcb is locked exclusively; *OutCcb is non-NULL if the
// retry CCB was reused, or NULL if the caller must allocate a new CCB.
static NTSTATUS DokanResolveAndLockCreateFcb(
    __in PREQUEST_CONTEXT RequestContext, __in PFILE_OBJECT FileObject,
    __in BOOLEAN OpenTargetDirectory,
    __in_bcount(FileNameLength) PWCHAR FileName, __in ULONG FileNameLength,
    __out PDokanFCB *OutFcb, __out PDokanCCB *OutCcb,
    __out BOOLEAN *OutUseOriginalFileNameForEvent) {
  *OutFcb = NULL;
  *OutCcb = NULL;
  *OutUseOriginalFileNameForEvent = FALSE;

  UNICODE_STRING lookupKey;
  BOOLEAN useOrigName = FALSE;
  NTSTATUS keyStatus = DokanComputeCreateLookupKey(
      RequestContext->Dcb, FileName, FileNameLength, OpenTargetDirectory,
      &lookupKey, &useOrigName);
  if (!NT_SUCCESS(keyStatus)) {
    return keyStatus;
  }

  if (DokanTryReuseRetryCreateFcb(RequestContext, FileObject, &lookupKey,
                                  OutFcb, OutCcb)) {
    *OutUseOriginalFileNameForEvent = useOrigName;
    return STATUS_SUCCESS;
  }

  for (ULONG attempt = 0; attempt < DOKAN_CREATE_FCB_LOOKUP_ATTEMPTS;
       ++attempt) {
    PDokanFCB fcb = DokanGetFCB(RequestContext, &lookupKey);
    if (fcb == NULL) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    DOKAN_LOG_FINE_IRP(RequestContext, "Use FCB=%p", fcb);

    DokanFCBLockRW(fcb);
    BOOLEAN stale = DokanIsFcbDetachedOrUnlinked(fcb) ||
                    !DokanDoesFcbMatchKey(RequestContext->Dcb, fcb, &lookupKey);
    if (!stale) {
      *OutFcb = fcb;
      *OutUseOriginalFileNameForEvent = useOrigName;
      return STATUS_SUCCESS;
    }

    DokanFCBUnlock(fcb);
    DokanFreeFCB(RequestContext->Vcb, fcb);
  }

  // Strictly bounded failure under extreme rename/unlink churn: parent-dir
  // target opens map missing parent to STATUS_OBJECT_PATH_NOT_FOUND to match
  // dokan/create.c; regular opens fail with STATUS_OBJECT_NAME_NOT_FOUND.
  return OpenTargetDirectory ? STATUS_OBJECT_PATH_NOT_FOUND
                             : STATUS_OBJECT_NAME_NOT_FOUND;
}

/*
 * When the mount point is a reparse point (not a drive letter) on builds older
 * than Win10 1803 (build 17134), file names in FILE_OBJECTs initially have an
 * 'unparsed' portion that is all uppercase. This function changes them to the
 * right case by getting it from an undocumented extra create parameter. See:
 * https://community.osr.com/discussion/287522
 */
void FixFileNameForReparseMountPoint(__in PDokanDCB Dcb, __in PIRP Irp,
                                     __in PIO_STACK_LOCATION IrpSp) {
  if (!g_FixFileNameForReparseMountPoint) {
    return;
  }

  PECP_LIST ecpList;
  struct SYMLINK_ECP_CONTEXT *ecpContext;
  // IopSymlinkECPGuid "73d5118a-88ba-439f-92f4-46d38952d250";
  static const GUID iopSymlinkECPGuid = {
      0x73d5118a,
      0x88ba,
      0x439f,
      {0x92, 0xf4, 0x46, 0xd3, 0x89, 0x52, 0xd2, 0x50}};

  if (!NT_SUCCESS(FsRtlGetEcpListFromIrp(Irp, &ecpList)) || !ecpList) {
    return;
  }
  if (!NT_SUCCESS(FsRtlFindExtraCreateParameter(ecpList, &iopSymlinkECPGuid,
                                                (void **)&ecpContext, 0))) {
    return;
  }
  if (FsRtlIsEcpFromUserMode(ecpContext) ||
      !ecpContext->FlagsMountPoint.MountPoint.MountPoint) {
    return;
  }

  // Only revert when a reparse point is used (check after the lock-free ECP
  // checks so opens without a kernel mount-point ECP avoid Dcb->Resource).
  if (DokanIsDcbMountPointDriveLetter(Dcb)) {
    return;
  }
  USHORT unparsedNameLength = ecpContext->UnparsedNameLength;
  if (unparsedNameLength == 0) {
    return;
  }

  PUNICODE_STRING FileName = &IrpSp->FileObject->FileName;
  USHORT fileNameLength = FileName->Length;
  USHORT ecpNameLength = ecpContext->Name.Length;
  if (unparsedNameLength > ecpNameLength ||
      unparsedNameLength > fileNameLength) {
    return;
  }

  PWSTR unparsedNameInFileObject = (PWSTR)RtlOffsetToPointer(
      FileName->Buffer, fileNameLength - unparsedNameLength);
  UNICODE_STRING unparsedNameInFileObjectUS =
      DokanWrapUnicodeString(unparsedNameInFileObject, unparsedNameLength);

  PWSTR unparsedNameInEcp = (PWSTR)RtlOffsetToPointer(
      ecpContext->Name.Buffer, ecpNameLength - unparsedNameLength);
  UNICODE_STRING unparsedNameInEcpUS =
      DokanWrapUnicodeString(unparsedNameInEcp, unparsedNameLength);

  if (RtlEqualUnicodeString(&unparsedNameInFileObjectUS, &unparsedNameInEcpUS,
                            /*CaseInSensitive=*/TRUE)) {
    RtlCopyMemory(unparsedNameInFileObject, unparsedNameInEcp,
                  unparsedNameLength);
  }
}

VOID SetFileObjectForVCB(__in PFILE_OBJECT FileObject, __in PDokanVCB Vcb) {
  FileObject->SectionObjectPointer = &Vcb->SectionObjectPointers;
  FileObject->FsContext = &Vcb->VolumeFileHeader;
}

NTSTATUS
DokanCheckShareAccess(_In_ PREQUEST_CONTEXT RequestContext,
                      _In_ PFILE_OBJECT FileObject, _In_ PDokanFCB FcbOrDcb,
                      _In_ ACCESS_MASK DesiredAccess, _In_ ULONG ShareAccess)

/*++
Routine Description:
This routine checks conditions that may result in a sharing violation.
Arguments:
FileObject - Pointer to the file object of the current open request.
FcbOrDcb - Supplies a pointer to the Fcb/Dcb.
DesiredAccess - Desired access of current open request.
ShareAccess - Shared access requested by current open request.
Return Value:
If the accessor has access to the file, STATUS_SUCCESS is returned.
Otherwise, STATUS_SHARING_VIOLATION is returned.

--*/

{
  NTSTATUS status;
  PAGED_CODE();

  UNREFERENCED_PARAMETER(RequestContext);

  // Cannot open a file with delete pending
  if ((FcbOrDcb->Identifier.Type == FCB) && DokanFCBIsPendingDeletion(FcbOrDcb))
    return STATUS_DELETE_PENDING;

  //
  //  Do an extra test for writeable user sections if the user did not allow
  //  write sharing - this is necessary since a section may exist with no
  //  handles
  //  open to the file its based against.
  //
  if ((FcbOrDcb->Identifier.Type == FCB) &&
      !FlagOn(ShareAccess, FILE_SHARE_WRITE) &&
      FlagOn(DesiredAccess, FILE_EXECUTE | FILE_READ_DATA | FILE_WRITE_DATA |
                                FILE_APPEND_DATA | DELETE | MAXIMUM_ALLOWED) &&
      MmDoesFileHaveUserWritableReferences(&FcbOrDcb->SectionObjectPointers)) {

    DOKAN_LOG_FINE_IRP(RequestContext, "FCB has no write shared access");
    return STATUS_SHARING_VIOLATION;
  }

  //
  //  Check if the Fcb has the proper share access.
  //
  //  Pass FALSE for update.  We will update it later.
  status = IoCheckShareAccess(DesiredAccess, ShareAccess, FileObject,
                              &FcbOrDcb->ShareAccess, FALSE);

  return status;
}

// Oplock break completion routine used for async oplock breaks that are
// triggered in DokanDispatchCreate. This either queues the IRP_MJ_CREATE to get
// re-dispatched or queues it to get failed asynchronously by calling
// DokanCompleteCreate in a safe context.
VOID DokanRetryCreateAfterOplockBreak(__in PVOID Context, __in PIRP Irp) {
  PIRP_ENTRY cancelEntry = (PIRP_ENTRY)Context;
  ASSERT(cancelEntry != NULL);
  PDEVICE_OBJECT deviceObject = cancelEntry->RequestContext.DeviceObject;
  REQUEST_CONTEXT requestContext;
  NTSTATUS status = DokanBuildRequestContext(
      deviceObject, Irp, /*IsTopLevelIrp=*/FALSE, &requestContext);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_("Failed to build request context for IRP=%p Status=%s", Irp,
               DokanGetNTSTATUSStr(status));
    DokanFreeIrpEntry(cancelEntry);
    return;
  }
  if (NT_SUCCESS(Irp->IoStatus.Status)) {
    DokanRegisterPendingRetryIrp(&requestContext, cancelEntry);
  } else {
    DokanRegisterAsyncCreateFailure(&requestContext, cancelEntry,
                                    Irp->IoStatus.Status);
  }
}

// Evaluates oplock breaks against open and in-flight admitted creates and, when
// FILE_OPEN_REQUIRING_OPLOCK is set and no break is in progress, reserves the
// atomic oplock. Preserves FsRtlCheckOplock errors (such as
// STATUS_CANNOT_BREAK_OPLOCK) and latches STATUS_OPLOCK_BREAK_IN_PROGRESS on
// Ccb for DokanCompleteCreate. Must be called with DokanFCBLockRW(Fcb) held
// exclusively.
static NTSTATUS DokanEvaluateCreateOplockState(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in PDokanCCB Ccb, __in BOOLEAN OpenRequiringOplock) {
  NTSTATUS oplockStatus = STATUS_SUCCESS;
  ULONG activeOrPendingCreates =
      (ULONG)Fcb->UncleanCount + (ULONG)Fcb->PendingCreateCount;

  if (activeOrPendingCreates != 0) {
    PIRP_ENTRY cancelEntry =
        DokanAllocateCreateCancelEntry(RequestContext->DeviceObject);
    if (cancelEntry == NULL) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }

    oplockStatus = FsRtlCheckOplock(
        DokanGetFcbOplock(Fcb), RequestContext->Irp, cancelEntry,
        DokanRetryCreateAfterOplockBreak, DokanPrePostIrp);
    if (oplockStatus == STATUS_PENDING) {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "FsRtlCheckOplock returned STATUS_PENDING, fcb = %p, "
          "OpenCount = %ld, UncleanCount = %ld, PendingCreateCount = %ld",
          Fcb, Fcb->OpenCount, Fcb->UncleanCount, Fcb->PendingCreateCount);
      return STATUS_PENDING;
    }
    DokanFreeIrpEntry(cancelEntry);
    if (oplockStatus != STATUS_SUCCESS &&
        oplockStatus != STATUS_OPLOCK_BREAK_IN_PROGRESS) {
      DOKAN_LOG_FINE_IRP(RequestContext, "FsRtlCheckOplock returned 0x%x %s",
                         oplockStatus, DokanGetNTSTATUSStr(oplockStatus));
      return NT_SUCCESS(oplockStatus) ? STATUS_DRIVER_INTERNAL_ERROR
                                      : oplockStatus;
    }
  }

  if (OpenRequiringOplock) {
    DOKAN_LOG_FINE_IRP(RequestContext, "OpenRequiringOplock");
    OplockDebugRecordAtomicRequest(Fcb);

    // Reserve the atomic oplock only when FsRtlCheckOplock returned
    // STATUS_SUCCESS (not STATUS_OPLOCK_BREAK_IN_PROGRESS), including
    // in-flight admitted creates in the open count.
    if (oplockStatus == STATUS_SUCCESS) {
      oplockStatus =
          FsRtlOplockFsctrl(DokanGetFcbOplock(Fcb), RequestContext->Irp,
                            activeOrPendingCreates + 1);
    }

    if (oplockStatus != STATUS_SUCCESS &&
        oplockStatus != STATUS_OPLOCK_BREAK_IN_PROGRESS) {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "FsRtlOplockFsctrl failed with 0x%x %s, fcb = %p, "
          "OpenCount = %ld, UncleanCount = %ld, PendingCreateCount = %ld",
          oplockStatus, DokanGetNTSTATUSStr(oplockStatus), Fcb, Fcb->OpenCount,
          Fcb->UncleanCount, Fcb->PendingCreateCount);
      return NT_SUCCESS(oplockStatus) ? STATUS_DRIVER_INTERNAL_ERROR
                                      : oplockStatus;
    }

    if (oplockStatus == STATUS_SUCCESS) {
      Ccb->AtomicOplockRequestPending = TRUE;
    }
  }

  Ccb->OplockBreakInProgress =
      (BOOLEAN)(oplockStatus == STATUS_OPLOCK_BREAK_IN_PROGRESS);
  if (Ccb->OplockBreakInProgress) {
    DOKAN_LOG_FINE_IRP(RequestContext, "STATUS_OPLOCK_BREAK_IN_PROGRESS");
  }
  return oplockStatus;
}

NTSTATUS
DokanDispatchCreate(__in PREQUEST_CONTEXT RequestContext)

/*++

Routine Description:

                This device control dispatcher handles create & close IRPs.

Arguments:

                DeviceObject - Context for the activity.
                Irp          - The device control argument block.

Return Value:

                NTSTATUS

--*/
{
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PFILE_OBJECT fileObject = NULL;
  PEVENT_CONTEXT eventContext = NULL;
  PFILE_OBJECT relatedFileObject;
  ULONG fileNameLength = 0;
  ULONG eventLength;
  PDokanFCB fcb = NULL;
  PDokanFCB relatedFcb = NULL;
  PDokanCCB ccb = NULL;
  PWCHAR fileName = NULL;
  BOOLEAN useOriginalFileNameForEvent = FALSE;
  ULONG securityDescriptorSize = 0;
  ULONG alignedEventContextSize = 0;
  ULONG alignedObjectNameSize =
      PointerAlignSize(sizeof(DOKAN_UNICODE_STRING_INTERMEDIATE));
  ULONG alignedObjectTypeNameSize =
      PointerAlignSize(sizeof(DOKAN_UNICODE_STRING_INTERMEDIATE));
  PDOKAN_UNICODE_STRING_INTERMEDIATE intermediateUnicodeStr = NULL;
  PUNICODE_STRING relatedFileName = NULL;
  PSECURITY_DESCRIPTOR newFileSecurityDescriptor = NULL;
  BOOLEAN openRequiringOplock = FALSE;
  BOOLEAN checkedShareAccess = FALSE;
  BOOLEAN eventContextConsumed = FALSE;
  DWORD disposition = 0;
  BOOLEAN fcbLocked = FALSE;
  DOKAN_INIT_LOGGER(logger, RequestContext->DeviceObject->DriverObject,
                    IRP_MJ_CREATE);

  PAGED_CODE();

  __try {
    fileObject = RequestContext->IrpSp->FileObject;
    if (fileObject == NULL) {
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    relatedFileObject = fileObject->RelatedFileObject;

    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "FileObject=%p RelatedFileObject=%p FileName=\"%wZ\" Flags=%x "
        "DesiredAccess=%lx Options=%lx "
        "FileAttributes=%x ShareAccess=%x",
        fileObject, relatedFileObject, &fileObject->FileName,
        RequestContext->IrpSp->Flags,
        RequestContext->IrpSp->Parameters.Create.SecurityContext->DesiredAccess,
        RequestContext->IrpSp->Parameters.Create.Options,
        RequestContext->IrpSp->Parameters.Create.FileAttributes,
        RequestContext->IrpSp->Parameters.Create.ShareAccess);

    disposition =
        (RequestContext->IrpSp->Parameters.Create.Options >> 24) & 0x000000ff;

    if (RequestContext->Vcb == NULL) {
      status = STATUS_SUCCESS;
      __leave;
    }

    ASSERT(RequestContext->OwnsVcbOpenRef);

    if (ReadAcquire(&RequestContext->Vcb->Condition) != VcbGood) {
      DOKAN_LOG_FINE_IRP(RequestContext, "IdentifierType is VCB which is not mounted");
      status = STATUS_NO_SUCH_DEVICE;
      __leave;
    }

    FixFileNameForReparseMountPoint(RequestContext->Dcb, RequestContext->Irp,
                                    RequestContext->IrpSp);

    BOOLEAN isNetworkFileSystem =
        DokanIsNetworkFileSystem(RequestContext->Dcb->VolumeDeviceType);

    if (!isNetworkFileSystem) {
      // Match IopParseDevice: a relative open whose RelatedFileObject carries
      // FO_DIRECT_DEVICE_OPEN (for example a direct open of the disk device
      // used as FILE_RENAME_INFORMATION.RootDirectory) calls
      // IopCheckVpbMounted and takes a fresh VPB reference instead of keeping
      // RelatedFileObject->Vpb (NULL). Copying NULL would skip
      // IopDecrementVpbRefCount in IopDeleteFile and pin the volume forever.
      if (relatedFileObject != NULL &&
          !FlagOn(relatedFileObject->Flags, FO_DIRECT_DEVICE_OPEN)) {
        fileObject->Vpb = relatedFileObject->Vpb;
      } else if (!FlagOn(fileObject->Flags, FO_DIRECT_DEVICE_OPEN)) {
        fileObject->Vpb = RequestContext->Vcb->Vpb;
      }
    }

    if (!DokanHasEventWait(RequestContext->Vcb)) {
      // Reached by the driver's internal ZwCreateFile mount trigger and by
      // early kernel/filter opens (such as antivirus) arriving before user
      // mode starts pulling events.
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Pre-event-loop open before startup is finished.");
      if (fileObject->FileName.Length > 0) {
        DOKAN_LOG_FINE_IRP(
            RequestContext,
            "Verify if the system tries to access System Volume");
        if (StartsWith(&fileObject->FileName,
                       &systemVolumeInformationFileName)) {
          DOKAN_LOG_FINE_IRP(RequestContext,
                             "It's an access to System Volume, so don't return "
                             "SUCCESS. We don't have one.");
          status = STATUS_NO_SUCH_FILE;
          __leave;
        }
        // VMware App Volumes Agent would immediately issue an unmount request
        // if a dummy handle were returned for this file before startup
        // finishes, which can deadlock in that mount context.
        if (RtlEqualUnicodeString(&fileObject->FileName, &snapvolCfgFileName,
                                  /*CaseInsensitive=*/TRUE)) {
          DokanLogInfo(&logger,
                       L"Failing open request for snapvol.cfg before "
                       L"IOCTL_EVENT_WAIT");
          status = STATUS_NO_SUCH_FILE;
          __leave;
        }
      }
      BOOLEAN isInternalRootOpen =
          (BOOLEAN)(RequestContext->Irp->RequestorMode == KernelMode &&
                    (fileObject->FileName.Length == 0 ||
                     (fileObject->FileName.Length == sizeof(WCHAR) &&
                      fileObject->FileName.Buffer != NULL &&
                      fileObject->FileName.Buffer[0] == L'\\')));
      if (isInternalRootOpen) {
        DOKAN_LOG_FINE_IRP(
            RequestContext,
            "Handle created before IOCTL_EVENT_WAIT for file \"%wZ\"",
            &fileObject->FileName);
      } else {
        DokanLogInfo(&logger,
                     L"Handle created before IOCTL_EVENT_WAIT for file \"%wZ\"",
                     &fileObject->FileName);
      }
      fileObject->FsContext = &RequestContext->Vcb->PreStartFileHeader;
      status = STATUS_SUCCESS;
      __leave;
    }

    if (RequestContext->IrpSp->Flags & SL_CASE_SENSITIVE) {
      DOKAN_LOG_FINE_IRP(RequestContext, "IrpSp->Flags SL_CASE_SENSITIVE");
    }
    if (RequestContext->IrpSp->Flags & SL_FORCE_ACCESS_CHECK) {
      DOKAN_LOG_FINE_IRP(RequestContext, "IrpSp->Flags SL_FORCE_ACCESS_CHECK");
    }
    if (RequestContext->IrpSp->Flags & SL_OPEN_PAGING_FILE) {
      DOKAN_LOG_FINE_IRP(RequestContext, "IrpSp->Flags SL_OPEN_PAGING_FILE");
    }
    if (RequestContext->IrpSp->Flags & SL_OPEN_TARGET_DIRECTORY) {
      DOKAN_LOG_FINE_IRP(RequestContext, "IrpSp->Flags SL_OPEN_TARGET_DIRECTORY");
    }

    if ((fileObject->FileName.Length > sizeof(WCHAR)) &&
        (fileObject->FileName.Buffer[1] == L'\\') &&
        (fileObject->FileName.Buffer[0] == L'\\')) {

      fileObject->FileName.Length -= sizeof(WCHAR);

      RtlMoveMemory(&fileObject->FileName.Buffer[0],
                    &fileObject->FileName.Buffer[1],
                    fileObject->FileName.Length);
    }

    // Get RelatedFileObject filename.
    if (relatedFileObject != NULL && relatedFileObject->FsContext2) {
      // Using relatedFileObject->FileName is not safe here, use cached filename
      // from context.
      PDokanCCB relatedCcb = (PDokanCCB)relatedFileObject->FsContext2;
      if (relatedCcb->Fcb) {
        relatedFcb = relatedCcb->Fcb;
        DokanFCBLockRO(relatedFcb);
        if (relatedFcb->FileName.Length > 0 &&
            relatedFcb->FileName.Buffer != NULL) {
          relatedFileName = DokanAlloc(sizeof(UNICODE_STRING));
          if (relatedFileName == NULL) {
            DOKAN_LOG_FINE_IRP(RequestContext, "Can't allocatePool for relatedFileName");
            status = STATUS_INSUFFICIENT_RESOURCES;
            DokanFCBUnlock(relatedFcb);
            __leave;
          }
          relatedFileName->Buffer =
              DokanAlloc(relatedFcb->FileName.MaximumLength);
          if (relatedFileName->Buffer == NULL) {
            DOKAN_LOG_FINE_IRP(RequestContext, "Can't allocatePool for relatedFileName buffer");
            DokanFree(relatedFileName);
            relatedFileName = NULL;
            status = STATUS_INSUFFICIENT_RESOURCES;
            DokanFCBUnlock(relatedFcb);
            __leave;
          }
          relatedFileName->MaximumLength = relatedFcb->FileName.MaximumLength;
          relatedFileName->Length = relatedFcb->FileName.Length;
          RtlUnicodeStringCopy(relatedFileName, &relatedFcb->FileName);
        }
        DokanFCBUnlock(relatedFcb);
      }
    }

    if (relatedFileName == NULL && fileObject->FileName.Length == 0) {

      DOKAN_LOG_FINE_IRP(RequestContext, "Request for FS device");

      if (RequestContext->IrpSp->Parameters.Create.Options &
          FILE_DIRECTORY_FILE) {
        status = STATUS_NOT_A_DIRECTORY;
      } else {
        SetFileObjectForVCB(fileObject, RequestContext->Vcb);
        RequestContext->Irp->IoStatus.Information = FILE_OPENED;
        status = STATUS_SUCCESS;
      }
      __leave;
    }

    status =
        DokanBuildCreateFileName(RequestContext, fileObject, relatedFileName,
                                 &fileName, &fileNameLength);
    if (!NT_SUCCESS(status)) {
      __leave;
    }

    // Fail if device is read-only and request involves a write operation
    if (IS_DEVICE_READ_ONLY(RequestContext->DeviceObject) &&
        ((disposition == FILE_SUPERSEDE) || (disposition == FILE_CREATE) ||
         (disposition == FILE_OVERWRITE) ||
         (disposition == FILE_OVERWRITE_IF) ||
         (RequestContext->IrpSp->Parameters.Create.Options &
          FILE_DELETE_ON_CLOSE))) {

      DOKAN_LOG_FINE_IRP(RequestContext, "Media is write protected");
      status = STATUS_MEDIA_WRITE_PROTECTED;
      __leave;
    }

    // Cannot create a directory temporary
    if (FlagOn(RequestContext->IrpSp->Parameters.Create.Options,
               FILE_DIRECTORY_FILE) &&
        FlagOn(RequestContext->IrpSp->Parameters.Create.FileAttributes,
               FILE_ATTRIBUTE_TEMPORARY) &&
        (FILE_CREATE == disposition || FILE_OPEN_IF == disposition)) {
      status = STATUS_INVALID_PARAMETER;
      __leave;
    }

    if (RequestContext->IrpSp->Flags & SL_OPEN_PAGING_FILE) {
      // Paging file is not supported
      // We would have otherwise set FSRTL_FLAG2_IS_PAGING_FILE
      // and clear FSRTL_FLAG2_SUPPORTS_FILTER_CONTEXTS on
      // fcb->AdvancedFCBHeader.Flags2
      status = STATUS_ACCESS_DENIED;
      __leave;
    }

    BOOLEAN openTargetDirectory =
        BooleanFlagOn(RequestContext->IrpSp->Flags, SL_OPEN_TARGET_DIRECTORY);
    status = DokanResolveAndLockCreateFcb(
        RequestContext, fileObject, openTargetDirectory, fileName,
        fileNameLength, &fcb, &ccb, &useOriginalFileNameForEvent);
    if (!NT_SUCCESS(status)) {
      __leave;
    }
    fcbLocked = TRUE;

    // Enforce delete-pending before FILE_CREATE collision checks
    // ([MS-FSA 2.1.5.1.2]) and regardless of OpenCount. Confirmed user-mode
    // final delete publishes Unlinked (causing DokanGetFCB to detach the FCB);
    // if a local/canceled teardown left DELETE_PENDING set while mapped
    // sections still pin OpenCount > 0, conservatively reject reuse until
    // OpenCount drops to 0.
    if (DokanFCBIsPendingDeletion(fcb)) {
      status = STATUS_DELETE_PENDING;
      __leave;
    }

    // Cannot create a file already open (for SL_OPEN_TARGET_DIRECTORY, fcb is
    // the parent directory, so its open handles must not reject target opens).
    if (!openTargetDirectory && fcb->UncleanCount != 0 &&
        disposition == FILE_CREATE) {
      status = STATUS_OBJECT_NAME_COLLISION;
      __leave;
    }

    if (ccb == NULL) {
      ccb = DokanAllocateCCB(RequestContext, fcb);
    }

    if (ccb == NULL) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Was not able to allocate CCB");
      status = STATUS_INSUFFICIENT_RESOURCES;
      __leave;
    }

    if (RequestContext->IrpSp->Parameters.Create.Options &
        FILE_OPEN_FOR_BACKUP_INTENT) {
      DOKAN_LOG_FINE_IRP(RequestContext, "FILE_OPEN_FOR_BACKUP_INTENT");
    }

    fileObject->FsContext = &fcb->AdvancedFCBHeader;
    fileObject->FsContext2 = ccb;
    fileObject->PrivateCacheMap = NULL;
    fileObject->SectionObjectPointer = &fcb->SectionObjectPointers;
    // fileObject->Flags |= FILE_NO_INTERMEDIATE_BUFFERING;

    alignedEventContextSize = PointerAlignSize(sizeof(EVENT_CONTEXT));

    if (RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState) {

      if (RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState
              ->SecurityDescriptor) {
        // (CreateOptions & FILE_DIRECTORY_FILE) == FILE_DIRECTORY_FILE
        if (SeAssignSecurity(
                NULL,  // we don't keep track of parents, this will have to be
                       // handled in user mode
                RequestContext->IrpSp->Parameters.Create.SecurityContext
                    ->AccessState->SecurityDescriptor,
                &newFileSecurityDescriptor,
                (RequestContext->IrpSp->Parameters.Create.Options &
                 FILE_DIRECTORY_FILE) ||
                    (RequestContext->IrpSp->Flags & SL_OPEN_TARGET_DIRECTORY),
                &RequestContext->IrpSp->Parameters.Create.SecurityContext
                     ->AccessState->SubjectSecurityContext,
                IoGetFileObjectGenericMapping(), PagedPool) == STATUS_SUCCESS) {
          securityDescriptorSize = PointerAlignSize(
              RtlLengthSecurityDescriptor(newFileSecurityDescriptor));
        } else {
          newFileSecurityDescriptor = NULL;
        }
      }

      if (RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState
              ->ObjectName
              .Length > 0) {
        // add 1 WCHAR for NULL
        alignedObjectNameSize = PointerAlignSize(
            sizeof(DOKAN_UNICODE_STRING_INTERMEDIATE) +
            RequestContext->IrpSp->Parameters.Create.SecurityContext
                ->AccessState->ObjectName.Length +
            sizeof(WCHAR));
      }
      // else alignedObjectNameSize =
      // PointerAlignSize(sizeof(DOKAN_UNICODE_STRING_INTERMEDIATE)) SEE
      // DECLARATION

      if (RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState
              ->ObjectTypeName
              .Length > 0) {
        // add 1 WCHAR for NULL
        alignedObjectTypeNameSize =
            PointerAlignSize(sizeof(DOKAN_UNICODE_STRING_INTERMEDIATE) +
            RequestContext->IrpSp->Parameters.Create.SecurityContext
                                 ->AccessState->ObjectTypeName.Length +
                             sizeof(WCHAR));
      }
      // else alignedObjectTypeNameSize =
      // PointerAlignSize(sizeof(DOKAN_UNICODE_STRING_INTERMEDIATE)) SEE
      // DECLARATION
    }

    eventLength = alignedEventContextSize + securityDescriptorSize;
    eventLength += alignedObjectNameSize;
    eventLength += alignedObjectTypeNameSize;
    eventLength +=
        (useOriginalFileNameForEvent ? fileNameLength : fcb->FileName.Length) +
        sizeof(WCHAR);  // add WCHAR for NULL

    eventContext =
        AllocateEventContext(RequestContext, eventLength, ccb);

    if (eventContext == NULL) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Was not able to allocate eventContext");
      status = STATUS_INSUFFICIENT_RESOURCES;
      __leave;
    }

    RtlZeroMemory((char *)eventContext + alignedEventContextSize,
                  eventLength - alignedEventContextSize);

    if (RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState) {
      // Copy security context
      eventContext->Operation.Create.SecurityContext.AccessState
          .SecurityEvaluated =
          RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState
              ->SecurityEvaluated;
      eventContext->Operation.Create.SecurityContext.AccessState.GenerateAudit =
          RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState
              ->GenerateAudit;
      eventContext->Operation.Create.SecurityContext.AccessState
          .GenerateOnClose = RequestContext->IrpSp->Parameters.Create
                                 .SecurityContext->AccessState->GenerateOnClose;
      eventContext->Operation.Create.SecurityContext.AccessState
          .AuditPrivileges = RequestContext->IrpSp->Parameters.Create
                                 .SecurityContext->AccessState->AuditPrivileges;
      eventContext->Operation.Create.SecurityContext.AccessState.Flags =
          RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState
              ->Flags;
      eventContext->Operation.Create.SecurityContext.AccessState
          .RemainingDesiredAccess =
          RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState
              ->RemainingDesiredAccess;
      eventContext->Operation.Create.SecurityContext.AccessState
          .PreviouslyGrantedAccess =
          RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState
              ->PreviouslyGrantedAccess;
      eventContext->Operation.Create.SecurityContext.AccessState
          .OriginalDesiredAccess =
          RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState
              ->OriginalDesiredAccess;

      // NOTE: AccessState offsets are relative to the start address of
      // AccessState

      if (securityDescriptorSize > 0) {
        eventContext->Operation.Create.SecurityContext.AccessState
            .SecurityDescriptorOffset =
            (ULONG)(((char *)eventContext + alignedEventContextSize) -
                    (char *)&eventContext->Operation.Create.SecurityContext
                        .AccessState);
      }

      eventContext->Operation.Create.SecurityContext.AccessState
          .UnicodeStringObjectNameOffset = (ULONG)(
          ((char *)eventContext + alignedEventContextSize +
           securityDescriptorSize) -
          (char *)&eventContext->Operation.Create.SecurityContext.AccessState);
      eventContext->Operation.Create.SecurityContext.AccessState
          .UnicodeStringObjectTypeOffset =
          eventContext->Operation.Create.SecurityContext.AccessState
              .UnicodeStringObjectNameOffset +
          alignedObjectNameSize;
    }

    OplockDebugRecordCreateRequest(
        fcb,
        RequestContext->IrpSp->Parameters.Create.SecurityContext->DesiredAccess,
        RequestContext->IrpSp->Parameters.Create.ShareAccess);

    // Other SecurityContext attributes
    eventContext->Operation.Create.SecurityContext.DesiredAccess =
        RequestContext->IrpSp->Parameters.Create.SecurityContext->DesiredAccess;

    // Other Create attributes
    eventContext->Operation.Create.FileAttributes =
        RequestContext->IrpSp->Parameters.Create.FileAttributes;
    eventContext->Operation.Create.CreateOptions =
        RequestContext->IrpSp->Parameters.Create.Options;
    if (IS_DEVICE_READ_ONLY(
            RequestContext->DeviceObject) &&  // do not reorder eval as
        disposition == FILE_OPEN_IF) {
      // Substitute FILE_OPEN for FILE_OPEN_IF
      // We check on return from userland in DokanCompleteCreate below
      // and if file didn't exist, return write-protected status
      eventContext->Operation.Create.CreateOptions &=
          ((FILE_OPEN << 24) | 0x00FFFFFF);
    }
    eventContext->Operation.Create.ShareAccess =
        RequestContext->IrpSp->Parameters.Create.ShareAccess;
    eventContext->Operation.Create.FileNameLength =
        useOriginalFileNameForEvent ? fileNameLength : fcb->FileName.Length;
    eventContext->Operation.Create.FileNameOffset =
        (ULONG)(((char *)eventContext + alignedEventContextSize +
                 securityDescriptorSize + alignedObjectNameSize +
                 alignedObjectTypeNameSize) -
                (char *)&eventContext->Operation.Create);
    eventContext->Operation.Create.FcbId = fcb->FcbId;

    if (newFileSecurityDescriptor != NULL) {
      // Copy security descriptor
      RtlCopyMemory((char *)eventContext + alignedEventContextSize,
                    newFileSecurityDescriptor,
                    RtlLengthSecurityDescriptor(newFileSecurityDescriptor));
      SeDeassignSecurity(&newFileSecurityDescriptor);
      newFileSecurityDescriptor = NULL;
    }

    if (RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState) {
      // Object name
      intermediateUnicodeStr = (PDOKAN_UNICODE_STRING_INTERMEDIATE)(
          (char *)&eventContext->Operation.Create.SecurityContext.AccessState +
          eventContext->Operation.Create.SecurityContext.AccessState
              .UnicodeStringObjectNameOffset);
      intermediateUnicodeStr->Length =
          RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState
              ->ObjectName.Length;
      intermediateUnicodeStr->MaximumLength = (USHORT)alignedObjectNameSize;

      if (RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState
              ->ObjectName.Length > 0) {
        RtlCopyMemory(intermediateUnicodeStr->Buffer,
                      RequestContext->IrpSp->Parameters.Create.SecurityContext
                          ->AccessState->ObjectName.Buffer,
                      RequestContext->IrpSp->Parameters.Create.SecurityContext
                          ->AccessState->ObjectName.Length);

        *(WCHAR *)((char *)intermediateUnicodeStr->Buffer +
                   intermediateUnicodeStr->Length) = 0;
      } else {
        intermediateUnicodeStr->Buffer[0] = 0;
      }

      // Object type name
      intermediateUnicodeStr = (PDOKAN_UNICODE_STRING_INTERMEDIATE)(
          (char *)intermediateUnicodeStr + alignedObjectNameSize);
      intermediateUnicodeStr->Length =
          RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState
              ->ObjectTypeName.Length;
      intermediateUnicodeStr->MaximumLength = (USHORT)alignedObjectTypeNameSize;

      if (RequestContext->IrpSp->Parameters.Create.SecurityContext->AccessState
              ->ObjectTypeName.Length > 0) {
        RtlCopyMemory(intermediateUnicodeStr->Buffer,
                      RequestContext->IrpSp->Parameters.Create.SecurityContext
                          ->AccessState->ObjectTypeName.Buffer,
                      RequestContext->IrpSp->Parameters.Create.SecurityContext
                          ->AccessState->ObjectTypeName.Length);

        *(WCHAR *)((char *)intermediateUnicodeStr->Buffer +
                   intermediateUnicodeStr->Length) = 0;
      } else {
        intermediateUnicodeStr->Buffer[0] = 0;
      }
    }

    // other context info
    eventContext->Context = 0;
    eventContext->FileFlags |= DokanFCBFlagsGet(fcb);

    // copy the file name

    RtlCopyMemory(
        ((char *)&eventContext->Operation.Create +
         eventContext->Operation.Create.FileNameOffset),
        useOriginalFileNameForEvent ? fileName : fcb->FileName.Buffer,
        useOriginalFileNameForEvent ? fileNameLength : fcb->FileName.Length);
    *(PWCHAR)((char *)&eventContext->Operation.Create +
              eventContext->Operation.Create.FileNameOffset +
              (useOriginalFileNameForEvent ? fileNameLength
                                           : fcb->FileName.Length)) = 0;

    // The FCB lock used to be released here, but that creates a race condition
    // with oplock allocation, which is done lazily during calls like
    // FsRtlOplockFsctrl. The OPLOCK struct is really just an opaque pointer to
    // a NONOPAQUE_OPLOCK that is lazily allocated, and the OPLOCK is changed to
    // point to that without any hidden locking. Once it exists, changes to the
    // oplock state are automatically guarded by a mutex inside the
    // NONOPAQUE_OPLOCK.

    //
    // Oplock
    //

    openRequiringOplock =
        BooleanFlagOn(RequestContext->IrpSp->Parameters.Create.Options,
                                        FILE_OPEN_REQUIRING_OPLOCK);
    if (FlagOn(RequestContext->IrpSp->Parameters.Create.Options,
               FILE_COMPLETE_IF_OPLOCKED)) {
      OplockDebugRecordFlag(fcb, DOKAN_OPLOCK_DEBUG_COMPLETE_IF_OPLOCKED);
    }

    // Store any caller-supplied oplock key on the FILE_OBJECT before share and
    // oplock break checks so same-key opens do not self-break.
    // OPLOCK_FLAG_OPLOCK_KEY_CHECK_ONLY never initiates a break or blocks.
    status =
        FsRtlCheckOplockEx(DokanGetFcbOplock(fcb), RequestContext->Irp,
                           OPLOCK_FLAG_OPLOCK_KEY_CHECK_ONLY, NULL, NULL, NULL);
    if (!NT_SUCCESS(status)) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "FsRtlCheckOplockEx key check failed: 0x%08x", status);
      __leave;
    }

    // Share access support

    if (fcb->OpenCount > 1) {

      //
      //  Check if the Fcb has the proper share access.  This routine will
      //  also
      //  check for writable user sections if the user did not allow write
      //  sharing.
      //

      // DokanCheckShareAccess() validates share access with Update=FALSE.
      // Share access is committed to fcb->ShareAccess after oplock checks
      // complete synchronously so a create parked in FsRtlCheckOplock does not
      // double-count or self-conflict on retry.

      status = DokanCheckShareAccess(
          RequestContext, fileObject, fcb,
          eventContext->Operation.Create.SecurityContext.DesiredAccess,
          eventContext->Operation.Create.ShareAccess);

      if (!NT_SUCCESS(status)) {

        DOKAN_LOG_FINE_IRP(RequestContext, "DokanCheckShareAccess failed with 0x%x %s",
                         status, DokanGetNTSTATUSStr(status));

        NTSTATUS OplockBreakStatus = STATUS_SUCCESS;

        //
        //  If we got a sharing violation try to break outstanding
        //  handle
        //  oplocks and retry the sharing check.  If the caller
        //  specified
        //  FILE_COMPLETE_IF_OPLOCKED we don't bother breaking the
        //  oplock;
        //  we just return the sharing violation.
        //
        if ((status == STATUS_SHARING_VIOLATION) &&
            !FlagOn(RequestContext->IrpSp->Parameters.Create.Options,
                    FILE_COMPLETE_IF_OPLOCKED)) {

          POPLOCK oplock = DokanGetFcbOplock(fcb);
          // This may enter a wait state!

          OplockDebugRecordFlag(fcb,
                                DOKAN_OPLOCK_DEBUG_EXPLICIT_BREAK_IN_CREATE);
          OplockDebugRecordProcess(fcb);

          PIRP_ENTRY cancelEntry =
              DokanAllocateCreateCancelEntry(RequestContext->DeviceObject);
          if (cancelEntry == NULL) {
            status = STATUS_INSUFFICIENT_RESOURCES;
            __leave;
          }

          OplockBreakStatus = FsRtlOplockBreakH(
              oplock, RequestContext->Irp, 0, cancelEntry,
              DokanRetryCreateAfterOplockBreak, DokanPrePostIrp);

          //
          //  If FsRtlOplockBreakH returned STATUS_PENDING,
          //  then the IRP
          //  has been posted and we need to stop working.
          //
          if (OplockBreakStatus == STATUS_PENDING) {
            DOKAN_LOG_FINE_IRP(RequestContext, "FsRtlOplockBreakH returned STATUS_PENDING");
            status = STATUS_PENDING;
            __leave;
            //
            //  If FsRtlOplockBreakH returned an error
            //  we want to return that now.
            //
          }
          DokanFreeIrpEntry(cancelEntry);
          if (!NT_SUCCESS(OplockBreakStatus)) {
            DOKAN_LOG_FINE_IRP(RequestContext, "FsRtlOplockBreakH returned 0x%x %s",
                          OplockBreakStatus,
                          DokanGetNTSTATUSStr(OplockBreakStatus));
            status = OplockBreakStatus;
            __leave;

            //
            //  Otherwise FsRtlOplockBreakH returned
            //  STATUS_SUCCESS, indicating
            //  that there is no oplock to be broken.
            //  The sharing violation is
            //  returned in that case.
            //
            //  We actually now pass null for the callback to
            //  FsRtlOplockBreakH so it will block until
            //  the oplock break is sent to holder of the oplock.
            //  This doesn't necessarily mean that the
            //  resourc was freed (file was closed) yet,
            //  but we check share access again in case it was
            //  to see if we can proceed normally or if we
            //  still have to reutrn a sharing violation.
          } else {
            status = DokanCheckShareAccess(
                RequestContext, fileObject, fcb,
                eventContext->Operation.Create.SecurityContext.DesiredAccess,
                eventContext->Operation.Create.ShareAccess);
            DOKAN_LOG_FINE_IRP(RequestContext, "Checked share access again, status = 0x%08x",
                      status);
            NT_ASSERT(OplockBreakStatus == STATUS_SUCCESS);
            if (status != STATUS_SUCCESS)
              __leave;
          }

          // The initial sharing check failed with something other than
          // STATUS_SHARING_VIOLATION, or it hit STATUS_SHARING_VIOLATION while
          // FILE_COMPLETE_IF_OPLOCKED was set (which bypasses
          // FsRtlOplockBreakH here and fails immediately without entering user
          // mode). Either way this create is over.
        } else {

          if (status == STATUS_SHARING_VIOLATION &&
              FlagOn(RequestContext->IrpSp->Parameters.Create.Options,
                     FILE_COMPLETE_IF_OPLOCKED)) {
            DOKAN_LOG_FINE_IRP(
                RequestContext,
                "Failing a create with FILE_COMPLETE_IF_OPLOCKED because "
                "of sharing violation");
          }

          DOKAN_LOG_FINE_IRP(RequestContext,
                             "Create: sharing/oplock failed, status = 0x%08x",
                             status);
          __leave;
        }
      }
      checkedShareAccess = TRUE;
    }

    status = DokanEvaluateCreateOplockState(RequestContext, fcb, ccb,
                                            openRequiringOplock);
    if (status == STATUS_PENDING || !NT_SUCCESS(status)) {
      __leave;
    }

    // Commit share access only after oplock checks complete synchronously so
    // parked creates never leave stale or duplicate reservations in
    // fcb->ShareAccess.
    if (!ccb->ShareAccessAdded) {
      if (checkedShareAccess) {
        IoUpdateShareAccess(fileObject, &fcb->ShareAccess);
      } else {
        IoSetShareAccess(
            eventContext->Operation.Create.SecurityContext.DesiredAccess,
            eventContext->Operation.Create.ShareAccess, fileObject,
            &fcb->ShareAccess);
      }
      ccb->ShareAccessAdded = TRUE;
    }

    // Count this admitted create while it is pending in user mode so
    // concurrent exclusive oplock requests and creates observe it before
    // DokanCompleteCreate increments UncleanCount.
    if (!ccb->PendingCreateCounted) {
      ++fcb->PendingCreateCount;
      ccb->PendingCreateCounted = TRUE;
    }

    // register this IRP to waiting IPR list
    status = DokanRegisterPendingIrp(RequestContext, eventContext);

    eventContextConsumed = TRUE;
  } __finally {
    // Getting here by __leave isn't always a failure,
    // so we shouldn't necessarily clean up only because
    // AbnormalTermination() returns true

    //
    //  If we're not getting out with success, and if the caller wanted
    //  atomic create-with-oplock semantics make sure we back out any
    //  oplock that may have been granted.
    //
    //  Also unwind any share access that was added to the fcb

    if (!NT_SUCCESS(status)) {
      if (ccb != NULL) {
        ASSERT(!ccb->PendingCreateCounted || fcbLocked);
        DokanReleasePendingCreateIfCounted(ccb);
        ccb->OplockBreakInProgress = FALSE;
        DokanMaybeBackOutAtomicOplockRequest(ccb, RequestContext->Irp);
        ASSERT(!ccb->ShareAccessAdded || fcbLocked);
        DokanRemoveShareAccessIfAdded(fileObject, ccb);
      }
    }

    if (fcbLocked)
      DokanFCBUnlock(fcb);

    if (relatedFileName) {
      DokanFree(relatedFileName->Buffer);
      DokanFree(relatedFileName);
    }

    if (newFileSecurityDescriptor != NULL) {
      SeDeassignSecurity(&newFileSecurityDescriptor);
      newFileSecurityDescriptor = NULL;
    }

    // DokanRegisterPendingIrp consumes eventContext. Free it on every exit path
    // where it was not handed off, including STATUS_PENDING from async oplock
    // breaks (where NT_SUCCESS(status) is TRUE).
    if (!eventContextConsumed && eventContext) {
      DokanFreeEventContext(eventContext);
    }

    if (!NT_SUCCESS(status)) {
      if (RequestContext->IsRetryCreate && ccb == NULL && fileObject != NULL &&
          fileObject->FsContext2 != NULL &&
          GetIdentifierType(fileObject->FsContext2) == CCB) {
        EVENT_INFORMATION eventInfo;
        RtlZeroMemory(&eventInfo, sizeof(eventInfo));
        eventInfo.Status = status;
        DokanCompleteCreate(RequestContext, &eventInfo);
        status = RequestContext->Irp->IoStatus.Status;
      } else {
        if (ccb) {
          DokanFreeCCB(RequestContext, ccb);
        }
        if (fcb) {
          DokanFreeFCB(RequestContext->Vcb, fcb);
        }
      }

      // Since we have just un-referenced the CCB and FCB, don't leave the
      // contexts on the FILE_OBJECT pointing to them, or they might be misused
      // later.
      if (fileObject != NULL) {
        fileObject->FsContext = NULL;
        fileObject->FsContext2 = NULL;
        fileObject->SectionObjectPointer = NULL;
      }
    }

    // Free fileName (owned by DokanDispatchCreate across lookup and retries).
    if (fileName != NULL) {
      DokanFree(fileName);
    }
  }

  return status;
}

// Finalizes FCB/CCB state for a successful IRP_MJ_CREATE completion while
// holding DokanFCBLockRW(Fcb) exclusively.
static VOID DokanFinalizeSuccessfulCreate(__in PREQUEST_CONTEXT RequestContext,
                                          __in PEVENT_INFORMATION EventInfo,
                                          __in PDokanFCB Fcb,
                                          __in PDokanCCB Ccb,
                                          __in ULONG Options) {
  if ((Options & FILE_DIRECTORY_FILE) ||
      (EventInfo->Operation.Create.Flags & DOKAN_FILE_DIRECTORY)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "%s %p",
                       (Options & FILE_DIRECTORY_FILE) ? "FILE_DIRECTORY_FILE"
                                                       : "DOKAN_FILE_DIRECTORY",
                       Fcb);
    DokanFCBFlagsSetBit(Fcb, DOKAN_FILE_DIRECTORY);
  }

  DokanCCBFlagsSetBit(Ccb, DOKAN_FILE_OPENED);

  // On Windows 8 and above, you can mark the file for delete-on-close at
  // create time, which is acted on during cleanup. For
  // SL_OPEN_TARGET_DIRECTORY, the FCB/CCB refers to the parent directory
  // opened for target inspection rather than the child path, so
  // FILE_DELETE_ON_CLOSE must not mark the parent directory for deletion.
  if ((Options & FILE_DELETE_ON_CLOSE) &&
      !FlagOn(RequestContext->IrpSp->Flags, SL_OPEN_TARGET_DIRECTORY)) {
    DokanCCBFlagsSetBit(Ccb, DOKAN_DELETE_ON_CLOSE);
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "FILE_DELETE_ON_CLOSE is set so remember for delete in cleanup");
  }

  InterlockedIncrement(&Fcb->UncleanCount);
  DokanReleasePendingCreateIfCounted(Ccb);
  if (RequestContext->Irp->IoStatus.Information == FILE_CREATED) {
    ULONG notifyFilter = DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY)
                             ? FILE_NOTIFY_CHANGE_DIR_NAME
                             : FILE_NOTIFY_CHANGE_FILE_NAME;
    DokanNotifyReportChange(RequestContext, Fcb, notifyFilter,
                            FILE_ACTION_ADDED);
  }
  Ccb->AtomicOplockRequestPending = FALSE;
  if (Ccb->OplockBreakInProgress) {
    Ccb->OplockBreakInProgress = FALSE;
    RequestContext->Irp->IoStatus.Status = STATUS_OPLOCK_BREAK_IN_PROGRESS;
  }
}

VOID DokanCompleteCreate(__in PREQUEST_CONTEXT RequestContext,
                         __in PEVENT_INFORMATION EventInfo) {
  PDokanCCB ccb = NULL;
  PDokanFCB fcb = NULL;

  ccb = RequestContext->IrpSp->FileObject->FsContext2;
  ASSERT(ccb != NULL);

  fcb = ccb->Fcb;
  ASSERT(fcb != NULL);

  DokanFCBLockRW(fcb);

  ccb->UserContext = EventInfo->Context;
  RequestContext->Irp->IoStatus.Status = EventInfo->Status;
  RequestContext->Irp->IoStatus.Information =
      EventInfo->Operation.Create.Information;
  DOKAN_LOG_FINE_IRP(
      RequestContext, "FileObject=%p CreateInformation=%s",
      RequestContext->IrpSp->FileObject,
      DokanGetCreateInformationStr(RequestContext->Irp->IoStatus.Information));

  ULONG options = RequestContext->IrpSp->Parameters.Create.Options;

  // If volume is write-protected, we subbed FILE_OPEN for FILE_OPEN_IF
  // before call to userland in DokanDispatchCreate.
  // In this case, a not found error should return write protected status.
  if ((RequestContext->Irp->IoStatus.Information == FILE_DOES_NOT_EXIST) &&
      (IS_DEVICE_READ_ONLY(RequestContext->IrpSp->DeviceObject))) {
    DWORD disposition = (options >> 24) & 0x000000ff;
    if (disposition == FILE_OPEN_IF) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Media is write protected");
      RequestContext->Irp->IoStatus.Status = STATUS_MEDIA_WRITE_PROTECTED;
    }
  }

  // Allow only STATUS_SUCCESS among NT_SUCCESS user-mode create replies so
  // STATUS_PENDING, STATUS_REPARSE, STATUS_REPARSE_OBJECT,
  // STATUS_REPARSE_GLOBAL, and other non-zero informational codes cannot bypass
  // failure cleanup or leak Vcb->OpenFileCount.
  if (NT_SUCCESS(RequestContext->Irp->IoStatus.Status) &&
      RequestContext->Irp->IoStatus.Status != STATUS_SUCCESS) {
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    RequestContext->Irp->IoStatus.Information = 0;
  }

  if (NT_SUCCESS(RequestContext->Irp->IoStatus.Status)) {
    DokanFinalizeSuccessfulCreate(RequestContext, EventInfo, fcb, ccb, options);
  } else {
    ccb->OplockBreakInProgress = FALSE;
    DokanReleasePendingCreateIfCounted(ccb);
    DokanMaybeBackOutAtomicOplockRequest(ccb, RequestContext->Irp);
    DokanRemoveShareAccessIfAdded(RequestContext->IrpSp->FileObject, ccb);
    DokanFreeCCB(RequestContext, ccb);
    DokanFCBUnlock(fcb);
    DokanFreeFCB(RequestContext->Vcb, fcb);
    fcb = NULL;
    RequestContext->IrpSp->FileObject->FsContext = NULL;
    RequestContext->IrpSp->FileObject->FsContext2 = NULL;
    RequestContext->IrpSp->FileObject->SectionObjectPointer = NULL;
  }

  if (fcb)
    DokanFCBUnlock(fcb);
}
