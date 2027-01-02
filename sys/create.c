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
#include "core/create_rules.h"
#include "core/path_rules.h"
#include "core/wire_validate.h"

_Static_assert(DOKAN_CORE_FILE_ALL_ACCESS == FILE_ALL_ACCESS,
               "DOKAN_CORE_FILE_ALL_ACCESS drift");
_Static_assert(DOKAN_CORE_ACCESS_SYSTEM_SECURITY == ACCESS_SYSTEM_SECURITY,
               "DOKAN_CORE_ACCESS_SYSTEM_SECURITY drift");
_Static_assert(DOKAN_CORE_MAXIMUM_ALLOWED == MAXIMUM_ALLOWED,
               "DOKAN_CORE_MAXIMUM_ALLOWED drift");
_Static_assert(DOKAN_CORE_GENERIC_ALL == GENERIC_ALL,
               "DOKAN_CORE_GENERIC_ALL drift");
_Static_assert(DOKAN_CORE_GENERIC_EXECUTE == GENERIC_EXECUTE,
               "DOKAN_CORE_GENERIC_EXECUTE drift");
_Static_assert(DOKAN_CORE_GENERIC_WRITE == GENERIC_WRITE,
               "DOKAN_CORE_GENERIC_WRITE drift");
_Static_assert(DOKAN_CORE_GENERIC_READ == GENERIC_READ,
               "DOKAN_CORE_GENERIC_READ drift");
_Static_assert(DOKAN_CORE_GENERIC_ACCESS_MASK ==
                   (GENERIC_READ | GENERIC_WRITE | GENERIC_EXECUTE |
                    GENERIC_ALL),
               "DOKAN_CORE_GENERIC_ACCESS_MASK drift");
_Static_assert(DOKAN_CORE_CREATE_REPLY_DIRECTORY ==
                   DOKAN_CREATE_REPLY_DIRECTORY,
               "DOKAN_CORE_CREATE_REPLY_DIRECTORY drift");
_Static_assert(DOKAN_CORE_CREATE_REPLY_HAS_GRANTED_ACCESS ==
                   DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS,
               "DOKAN_CORE_CREATE_REPLY_HAS_GRANTED_ACCESS drift");
_Static_assert(DOKAN_CORE_CREATE_REPLY_HAS_SIZES ==
                   DOKAN_CREATE_REPLY_HAS_SIZES,
               "DOKAN_CORE_CREATE_REPLY_HAS_SIZES drift");
_Static_assert(DOKAN_CORE_CREATE_REPLY_VALID_FLAGS ==
                   DOKAN_CREATE_REPLY_VALID_FLAGS,
               "DOKAN_CORE_CREATE_REPLY_VALID_FLAGS drift");
_Static_assert(DOKAN_CORE_FILE_SUPERSEDED == FILE_SUPERSEDED,
               "DOKAN_CORE_FILE_SUPERSEDED drift");
_Static_assert(DOKAN_CORE_FILE_OPENED == FILE_OPENED,
               "DOKAN_CORE_FILE_OPENED drift");
_Static_assert(DOKAN_CORE_FILE_CREATED == FILE_CREATED,
               "DOKAN_CORE_FILE_CREATED drift");
_Static_assert(DOKAN_CORE_FILE_OVERWRITTEN == FILE_OVERWRITTEN,
               "DOKAN_CORE_FILE_OVERWRITTEN drift");
_Static_assert(DOKAN_CORE_FILE_EXISTS == FILE_EXISTS,
               "DOKAN_CORE_FILE_EXISTS drift");
_Static_assert(DOKAN_CORE_FILE_DOES_NOT_EXIST == FILE_DOES_NOT_EXIST,
               "DOKAN_CORE_FILE_DOES_NOT_EXIST drift");
_Static_assert(DOKAN_CORE_FILE_NON_DIRECTORY_FILE == FILE_NON_DIRECTORY_FILE,
               "DOKAN_CORE_FILE_NON_DIRECTORY_FILE drift");
_Static_assert(DOKAN_CORE_STATUS_OBJECT_NAME_COLLISION ==
                   (uint32_t)STATUS_OBJECT_NAME_COLLISION,
               "DOKAN_CORE_STATUS_OBJECT_NAME_COLLISION drift");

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

  ASSERT(!ccb->AttributeOnlyCounted);
  ASSERT(!DokanCCBFlagsIsSet(ccb, DOKAN_CCB_PROVISIONAL_DELETE_PENDING));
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

  if (ccb->SearchPattern != NULL || ccb->SearchPatternQuotaProcess != NULL) {
    DokanFreeSearchPattern(ccb->SearchPattern, ccb->SearchPatternQuotaProcess,
                           ccb->SearchPatternQuotaBytes);
    ccb->SearchPattern = NULL;
    ccb->SearchPatternQuotaProcess = NULL;
    ccb->SearchPatternQuotaBytes = 0;
  }

  ExFreeToLookasideListEx(&g_DokanCCBLookasideList, ccb);
  InterlockedIncrement(&fcb->Vcb->CcbFreed);

  return STATUS_SUCCESS;
}

static BOOLEAN DokanIsValidRootedCreateName(
    _In_ const UNICODE_STRING *FileName) {
  return (BOOLEAN)(FileName->Length > 0 &&
                   (FileName->Length % sizeof(WCHAR)) == 0 &&
                   FileName->Buffer != NULL && FileName->Buffer[0] == L'\\');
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
  } else if (!DokanIsValidRootedCreateName(&FileObject->FileName)) {
    return STATUS_OBJECT_NAME_INVALID;
  } else {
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
  } else {
    RtlCopyMemory(fileName, FileObject->FileName.Buffer,
                  FileObject->FileName.Length);
    // Strip a leading UNCName prefix only when RelatedFileName is NULL:
    // FCB-relative names are already volume-relative, while
    // FO_DIRECT_DEVICE_OPEN leaves RelatedFileName NULL so rooted
    // direct-device-relative UNC opens still strip.
    DokanStripUncPrefix(RequestContext->Dcb, fileName, &fileNameLength);
  }

  if (!DokanCoreValidateCreatePath((const uint16_t *)fileName,
                                   fileNameLength) ||
      fileName[0] != L'\\') {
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

// Must be called with DokanFCBLockRW(Fcb) held exclusively. Releases the FCB
// lock before calling DokanFreeFCB so Vcb->Resource -> Fcb->MainResource order
// is strictly preserved.
static VOID DokanUnwindRetryCreateState(__in PREQUEST_CONTEXT RequestContext,
                                        __in PFILE_OBJECT FileObject,
                                        __in PDokanCCB Ccb,
                                        __in PDokanFCB Fcb) {
  ASSERT(!Ccb->PendingCreateCounted);
  ASSERT(!Ccb->AttributeOnlyCounted);
  ASSERT(!Ccb->PendingOverwriteCounted);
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

static BOOLEAN DokanIsRelatedCreateFcbPosixUnlinked(
    __in_opt PFILE_OBJECT RelatedFileObject) {
  if (RelatedFileObject == NULL || RelatedFileObject->FsContext2 == NULL ||
      GetIdentifierType(RelatedFileObject->FsContext2) != CCB) {
    return FALSE;
  }
  const DokanCCB *relatedCcb = (const DokanCCB *)RelatedFileObject->FsContext2;
  return (BOOLEAN)(relatedCcb->Fcb != NULL &&
                   DokanFCBIsPosixUnlinked(relatedCcb->Fcb));
}

static NTSTATUS DokanWaitAndDerefCreateFence(
    __in PREQUEST_CONTEXT RequestContext, __in PFILE_OBJECT FileObject,
    __in PDOKAN_POSIX_RENAME_FENCE Fence, __inout PULONG FenceWaits) {
  if (DokanIsRelatedCreateFcbPosixUnlinked(FileObject->RelatedFileObject)) {
    DokanDereferencePosixRenameFence(Fence);
    return STATUS_DELETE_PENDING;
  }
  if (*FenceWaits >= DOKAN_POSIX_RENAME_FENCE_WAIT_LIMIT) {
    DokanDereferencePosixRenameFence(Fence);
    return STATUS_SHARING_VIOLATION;
  }
  ++(*FenceWaits);
  NTSTATUS status =
      DokanWaitForPosixRenameEvent(RequestContext, &Fence->DoneEvent);
  DokanDereferencePosixRenameFence(Fence);
  if (NT_SUCCESS(status) &&
      DokanIsRelatedCreateFcbPosixUnlinked(FileObject->RelatedFileObject)) {
    return STATUS_DELETE_PENDING;
  }
  return status;
}

// Validates a parked retry CCB/FCB under Fcb->MainResource. Returns TRUE with
// *OutFcb exclusively locked and *OutCcb set when the parked FCB is still live,
// matches ExpectedKey, and is not fenced by an active POSIX node-replacing
// rename; returns FALSE when not a retry or after unwinding a stale/fenced
// retry CCB/FCB (setting *OutFence if fenced so the caller waits unlocked).
static BOOLEAN DokanTryReuseRetryCreateFcb(
    __in PREQUEST_CONTEXT RequestContext, __in PFILE_OBJECT FileObject,
    __in const UNICODE_STRING *ExpectedKey, __out PDokanFCB *OutFcb,
    __out PDokanCCB *OutCcb,
    _Outptr_result_maybenull_ PDOKAN_POSIX_RENAME_FENCE *OutFence) {
  *OutFcb = NULL;
  *OutCcb = NULL;
  *OutFence = NULL;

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
  PDOKAN_POSIX_RENAME_FENCE fence = DokanFindAndRefPosixRenameFence(
      RequestContext->Vcb, ExpectedKey, /*MatchStreams=*/TRUE);
  BOOLEAN stale =
      fence != NULL || DokanFCBIsDetachedOrUnlinked(retryFcb) ||
      DokanIsRelatedCreateFcbPosixUnlinked(FileObject->RelatedFileObject) ||
      !DokanDoesFcbMatchKey(RequestContext->Dcb, retryFcb, ExpectedKey);
  if (!stale) {
    *OutFcb = retryFcb;
    *OutCcb = retryCcb;
    return TRUE;
  }

  DOKAN_LOG_FINE_IRP(
      RequestContext,
      "Retried create FCB=%p is stale (Unlinked=%u RenameUnknown=%u "
      "Detached=%u Fenced=%u FcbName=\"%wZ\"); unwinding to fresh lookup",
      retryFcb,
      (ULONG)(ReadAcquire8((CHAR const volatile *)&retryFcb->Unlinked) !=
              FALSE),
      (ULONG)(ReadAcquire8(
                  (CHAR const volatile *)&retryFcb->RenameOutcomeUnknown) !=
              FALSE),
      (ULONG)(ReadAcquire8(
                  (CHAR const volatile *)&retryFcb->ReplacedByRename) != FALSE),
      (ULONG)(fence != NULL), &retryFcb->FileName);
  DokanUnwindRetryCreateState(RequestContext, FileObject, retryCcb, retryFcb);
  *OutFence = fence;
  return FALSE;
}

// Performs one fenced FCB lookup-and-lock step for IRP_MJ_CREATE. On
// STATUS_SUCCESS, either *OutFcb is non-NULL (locked RW, live, key-matching,
// unfenced, and with RelatedFileObject still linked) or *OutFcb is NULL to
// request another iteration (*OutStale is TRUE when a stale FCB consumed a
// lookup attempt, FALSE after a POSIX rename fence wait).
static NTSTATUS DokanLookupAndLockCreateFcbOnce(
    __in PREQUEST_CONTEXT RequestContext, __in PFILE_OBJECT FileObject,
    __in const UNICODE_STRING *LookupKey, __inout PULONG FenceWaits,
    _Outptr_result_maybenull_ PDokanFCB *OutFcb, __out PBOOLEAN OutStale) {
  *OutFcb = NULL;
  *OutStale = FALSE;
  // Re-check RelatedFileObject before lookup and again under MainResource RW so
  // an empty-name reopen or relative open that waited on a POSIX rename fence
  // (or raced displacement after copying the related name) never binds to the
  // replacement object.
  if (DokanIsRelatedCreateFcbPosixUnlinked(FileObject->RelatedFileObject)) {
    return STATUS_DELETE_PENDING;
  }
  // Wait before DokanGetFCB so a create on an absent POSIX-rename target does
  // not allocate a transient FCB, and re-check under Fcb->MainResource RW (held
  // continuously through PendingCreateCount increment) so a create can never
  // slip past a concurrently inserted fence.
  PDOKAN_POSIX_RENAME_FENCE fence = DokanFindAndRefPosixRenameFence(
      RequestContext->Vcb, LookupKey, /*MatchStreams=*/TRUE);
  if (fence != NULL) {
    return DokanWaitAndDerefCreateFence(RequestContext, FileObject, fence,
                                        FenceWaits);
  }

  PDokanFCB fcb = DokanGetFCB(RequestContext, LookupKey);
  if (fcb == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  DOKAN_LOG_FINE_IRP(RequestContext, "Use FCB=%p", fcb);

  DokanFCBLockRW(fcb);
  fence = DokanFindAndRefPosixRenameFence(RequestContext->Vcb, LookupKey,
                                          /*MatchStreams=*/TRUE);
  if (fence != NULL) {
    DokanFCBUnlock(fcb);
    DokanFreeFCB(RequestContext->Vcb, fcb);
    return DokanWaitAndDerefCreateFence(RequestContext, FileObject, fence,
                                        FenceWaits);
  }
  if (DokanIsRelatedCreateFcbPosixUnlinked(FileObject->RelatedFileObject)) {
    DokanFCBUnlock(fcb);
    DokanFreeFCB(RequestContext->Vcb, fcb);
    return STATUS_DELETE_PENDING;
  }
  if (DokanFCBIsDetachedOrUnlinked(fcb) ||
      !DokanDoesFcbMatchKey(RequestContext->Dcb, fcb, LookupKey)) {
    DokanFCBUnlock(fcb);
    DokanFreeFCB(RequestContext->Vcb, fcb);
    *OutStale = TRUE;
    return STATUS_SUCCESS;
  }
  *OutFcb = fcb;
  return STATUS_SUCCESS;
}

// Resolves and exclusively locks a live, key-matching, unfenced FCB for
// IRP_MJ_CREATE. On STATUS_SUCCESS, *OutFcb is locked exclusively; *OutCcb is
// non-NULL if the retry CCB was reused, or NULL if the caller must allocate a
// new CCB.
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

  ULONG fenceWaits = 0;
  PDOKAN_POSIX_RENAME_FENCE fence = NULL;
  if (DokanTryReuseRetryCreateFcb(RequestContext, FileObject, &lookupKey,
                                  OutFcb, OutCcb, &fence)) {
    *OutUseOriginalFileNameForEvent = useOrigName;
    return STATUS_SUCCESS;
  }
  if (fence != NULL) {
    NTSTATUS waitStatus = DokanWaitAndDerefCreateFence(
        RequestContext, FileObject, fence, &fenceWaits);
    if (!NT_SUCCESS(waitStatus)) {
      return waitStatus;
    }
  }

  for (ULONG attempt = 0; attempt < DOKAN_CREATE_FCB_LOOKUP_ATTEMPTS;) {
    PDokanFCB fcb = NULL;
    BOOLEAN stale = FALSE;
    NTSTATUS stepStatus = DokanLookupAndLockCreateFcbOnce(
        RequestContext, FileObject, &lookupKey, &fenceWaits, &fcb, &stale);
    if (!NT_SUCCESS(stepStatus)) {
      return stepStatus;
    }
    if (fcb != NULL) {
      *OutFcb = fcb;
      *OutUseOriginalFileNameForEvent = useOrigName;
      return STATUS_SUCCESS;
    }
    if (stale) {
      ++attempt;
    }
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
    Irp->IoStatus.Information = 0;
    DokanCompleteIrpRequest(Irp, status);
    return;
  }
  if (NT_SUCCESS(Irp->IoStatus.Status)) {
    DokanRegisterPendingRetryIrp(&requestContext, cancelEntry);
  } else {
    DokanRegisterAsyncCreateFailure(&requestContext, cancelEntry,
                                    Irp->IoStatus.Status);
  }
}

// Calls DokanCheckOplock for IRP_MJ_CREATE with a pre-allocated cancel entry so
// DokanRetryCreateAfterOplockBreak can retry or fail the IRP without
// failure-time allocations. Frees the cancel entry on every non-STATUS_PENDING
// return and on exception unwind. Caller must hold DokanFCBLockRW(Fcb)
// exclusively.
static NTSTATUS DokanCheckCreateOplockWithCancelEntry(
    __in const REQUEST_CONTEXT *RequestContext, __in PDokanFCB Fcb) {
  PIRP_ENTRY cancelEntry =
      DokanAllocateCreateCancelEntry(RequestContext->DeviceObject);
  if (cancelEntry == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  NTSTATUS oplockStatus = STATUS_UNSUCCESSFUL;
  __try {
    oplockStatus =
        DokanCheckOplock(Fcb, RequestContext->Irp, cancelEntry,
                         DokanRetryCreateAfterOplockBreak, DokanPrePostIrp);
    if (oplockStatus == STATUS_PENDING) {
      cancelEntry = NULL;
    }
  } __finally {
    if (cancelEntry != NULL) {
      DokanFreeIrpEntry(cancelEntry);
    }
  }
  return oplockStatus;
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
    oplockStatus = DokanCheckCreateOplockWithCancelEntry(RequestContext, Fcb);
    if (oplockStatus == STATUS_PENDING) {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "FsRtlCheckOplock returned STATUS_PENDING, fcb = %p, "
          "OpenCount = %ld, UncleanCount = %ld, PendingCreateCount = %ld",
          Fcb, Fcb->OpenCount, Fcb->UncleanCount, Fcb->PendingCreateCount);
      return STATUS_PENDING;
    }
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

static BOOLEAN DokanIsDestructiveFileCreate(__in PDokanFCB Fcb,
                                            __in ULONG Disposition,
                                            __in BOOLEAN OpenTargetDirectory) {
  BOOLEAN isDestructive = (BOOLEAN)(Disposition == FILE_OVERWRITE ||
                                    Disposition == FILE_OVERWRITE_IF ||
                                    Disposition == FILE_SUPERSEDE);
  return (BOOLEAN)(isDestructive && !OpenTargetDirectory &&
                   !DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY));
}

// Declared in WDK ntifs.h under NTDDI_WIN10_FE (build 20348); sys/sys.vcxproj
// targets NTDDI_VERSION=0x0A000000, so provide the fallback constant and pass
// it only to g_FsRtlOplockBreakH2 when resolved in DriverEntry.
#ifndef OPLOCK_FLAG_BREAKING_FOR_SHARING_VIOLATION
#define OPLOCK_FLAG_BREAKING_FOR_SHARING_VIOLATION 0x00000080
#endif

// Returns a conservative superset of the requested and privilege-granted create
// access bits; any extra bit only keeps the open counted or breaks a handle
// oplock. Must run at PASSIVE_LEVEL because ACCESS_STATE may reside in paged
// pool.
static ACCESS_MASK DokanGetEffectiveCreateAccess(
    __in const IO_STACK_LOCATION *IrpSp,
    __in const EVENT_CONTEXT *EventContext) {
  ACCESS_MASK access =
      EventContext->Operation.Create.SecurityContext.DesiredAccess;
  const ACCESS_STATE *accessState =
      IrpSp->Parameters.Create.SecurityContext->AccessState;
  if (accessState != NULL) {
    // Include PreviouslyGrantedAccess (such as ACCESS_SYSTEM_SECURITY
    // granted via SeSecurityPrivilege), RemainingDesiredAccess, and
    // OriginalDesiredAccess so stripped or unmapped bits stay visible.
    access |= accessState->RemainingDesiredAccess |
              accessState->PreviouslyGrantedAccess |
              accessState->OriginalDesiredAccess;
  }
  return access;
}

// Requests an asynchronous handle-level oplock break after a sharing violation
// in IRP_MJ_CREATE. On build 20348+, calls FsRtlOplockBreakH2 with the
// incoming access and share masks so share-compatible RH/atomic holders are
// skipped (FsRtlOplockBreakH alone ignores the flag without those masks).
// Returns STATUS_PENDING if the IRP was parked for retry, STATUS_SUCCESS if no
// handle oplock needed breaking, or an error status (such as
// STATUS_CANNOT_BREAK_OPLOCK or STATUS_INSUFFICIENT_RESOURCES). Caller must
// run at PASSIVE_LEVEL holding DokanFCBLockRW(Fcb) exclusively with no
// committed share access, pending counts, or atomic oplock reservation on the
// CCB.
static NTSTATUS DokanBreakHandleOplockForSharingViolation(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in const EVENT_CONTEXT *EventContext) {
  OplockDebugRecordFlag(Fcb, DOKAN_OPLOCK_DEBUG_EXPLICIT_BREAK_IN_CREATE);
  OplockDebugRecordProcess(Fcb);

  PIRP_ENTRY cancelEntry =
      DokanAllocateCreateCancelEntry(RequestContext->DeviceObject);
  if (cancelEntry == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  NTSTATUS breakStatus = STATUS_UNSUCCESSFUL;
  __try {
    if (g_FsRtlOplockBreakH2 != NULL) {
      ACCESS_MASK grantedAccess =
          DokanGetEffectiveCreateAccess(RequestContext->IrpSp, EventContext);
      if (FlagOn(grantedAccess, MAXIMUM_ALLOWED)) {
        // dokan3.sys does not run SeAccessCheck in kernel, so expand
        // MAXIMUM_ALLOWED to all share-checked rights to avoid skipping a
        // conflicting handle oplock (matching DokanCheckShareAccess).
        grantedAccess = (grantedAccess & ~(ACCESS_MASK)MAXIMUM_ALLOWED) |
                        FILE_READ_DATA | FILE_WRITE_DATA | FILE_APPEND_DATA |
                        FILE_EXECUTE | DELETE;
      }
      USHORT shareAccess = RequestContext->IrpSp->Parameters.Create.ShareAccess;
      breakStatus =
          g_FsRtlOplockBreakH2(DokanGetFcbOplock(Fcb), RequestContext->Irp,
                               OPLOCK_FLAG_BREAKING_FOR_SHARING_VIOLATION,
                               cancelEntry, DokanRetryCreateAfterOplockBreak,
                               DokanPrePostIrp, &grantedAccess, &shareAccess);
    } else {
      breakStatus = FsRtlOplockBreakH(
          DokanGetFcbOplock(Fcb), RequestContext->Irp, 0u, cancelEntry,
          DokanRetryCreateAfterOplockBreak, DokanPrePostIrp);
    }
    if (breakStatus == STATUS_PENDING) {
      cancelEntry = NULL;
    }
  } __finally {
    if (cancelEntry != NULL) {
      DokanFreeIrpEntry(cancelEntry);
    }
  }
  if (breakStatus == STATUS_PENDING) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "FsRtlOplockBreakH returned STATUS_PENDING");
    return STATUS_PENDING;
  }

  if (breakStatus != STATUS_SUCCESS) {
    DOKAN_LOG_FINE_IRP(RequestContext, "FsRtlOplockBreakH returned 0x%x %s",
                       breakStatus, DokanGetNTSTATUSStr(breakStatus));
    return NT_SUCCESS(breakStatus) ? STATUS_DRIVER_INTERNAL_ERROR : breakStatus;
  }
  return STATUS_SUCCESS;
}

// Handles a failed DokanCheckShareAccess result in IRP_MJ_CREATE. On
// STATUS_SHARING_VIOLATION without FILE_COMPLETE_IF_OPLOCKED, requests an async
// handle-oplock break; if none is active, re-checks share access. Caller must
// hold DokanFCBLockRW(Fcb) exclusively.
static NTSTATUS DokanHandleCreateShareAccessFailure(
    __in PREQUEST_CONTEXT RequestContext, __in PFILE_OBJECT FileObject,
    __in PDokanFCB Fcb, __in const EVENT_CONTEXT *EventContext,
    __in NTSTATUS ShareStatus) {
  DOKAN_LOG_FINE_IRP(RequestContext,
                     "DokanCheckShareAccess failed with 0x%x %s", ShareStatus,
                     DokanGetNTSTATUSStr(ShareStatus));

  const BOOLEAN completeIfOplocked =
      BooleanFlagOn(RequestContext->IrpSp->Parameters.Create.Options,
                    FILE_COMPLETE_IF_OPLOCKED);
  if (ShareStatus != STATUS_SHARING_VIOLATION || completeIfOplocked) {
    if (ShareStatus == STATUS_SHARING_VIOLATION) {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "Failing a create with FILE_COMPLETE_IF_OPLOCKED because "
          "of sharing violation");
    }
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Create: sharing/oplock failed, status = 0x%08x",
                       ShareStatus);
    return ShareStatus;
  }

  NTSTATUS breakStatus = DokanBreakHandleOplockForSharingViolation(
      RequestContext, Fcb, EventContext);
  if (breakStatus != STATUS_SUCCESS) {
    return breakStatus;
  }

  NTSTATUS recheckStatus = DokanCheckShareAccess(
      RequestContext, FileObject, Fcb,
      RequestContext->IrpSp->Parameters.Create.SecurityContext->DesiredAccess,
      EventContext->Operation.Create.ShareAccess);
  DOKAN_LOG_FINE_IRP(RequestContext,
                     "Checked share access again, status = 0x%08x",
                     recheckStatus);
  return recheckStatus;
}

// Rejects a destructive create against an active SEC_IMAGE mapping with
// STATUS_SHARING_VIOLATION, breaking any conflicting handle-level oplock first
// unless FILE_COMPLETE_IF_OPLOCKED is set. Must run at PASSIVE_LEVEL with
// DokanFCBLockRW(Fcb) held exclusively and neither Vcb->Resource nor
// Fcb->PagingIoResource held.
static NTSTATUS DokanCheckDestructiveImageSection(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in PDokanCCB Ccb, __in const EVENT_CONTEXT *EventContext) {
  if (Fcb->SectionObjectPointers.ImageSectionObject == NULL ||
      MmFlushImageSection(&Fcb->SectionObjectPointers, MmFlushForWrite)) {
    return STATUS_SUCCESS;
  }

  DOKAN_LOG_FINE_IRP(RequestContext,
                     "Cannot overwrite/supersede active image section FCB=%p",
                     Fcb);
  if (FlagOn(RequestContext->IrpSp->Parameters.Create.Options,
             FILE_COMPLETE_IF_OPLOCKED) ||
      (Fcb->UncleanCount == 0 && Fcb->PendingCreateCount == 0)) {
    return STATUS_SHARING_VIOLATION;
  }

  // Clear any latched break flag and back out any atomic oplock reservation
  // before FsRtlOplockBreakH can park the IRP or inspect our own reservation.
  Ccb->OplockBreakInProgress = FALSE;
  DokanMaybeBackOutAtomicOplockRequest(Ccb, RequestContext->Irp);

  NTSTATUS breakStatus = DokanBreakHandleOplockForSharingViolation(
      RequestContext, Fcb, EventContext);
  return (breakStatus == STATUS_SUCCESS) ? STATUS_SHARING_VIOLATION
                                         : breakStatus;
}

// Evaluates create oplock state and active SEC_IMAGE checks in NTFS order.
// With FILE_OPEN_REQUIRING_OPLOCK and no active legacy batch/filter oplock,
// the image-section check runs first so non-handle oplocks (R, RW, Level 1)
// fail with STATUS_SHARING_VIOLATION without breaking, while handle and atomic
// oplocks go through FsRtlOplockBreakH. Otherwise FsRtlCheckOplock runs first
// so plain and FILE_COMPLETE_IF_OPLOCKED creates start the oplock break before
// MmFlushImageSection rejects the create. Caller must run at PASSIVE_LEVEL with
// DokanFCBLockRW(Fcb) held exclusively and neither Vcb->Resource nor
// Fcb->PagingIoResource held.
static NTSTATUS DokanEvaluateCreateOplockAndImageSection(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in PDokanCCB Ccb, __in const EVENT_CONTEXT *EventContext,
    __in BOOLEAN OpenRequiringOplock, __in BOOLEAN IsDestructiveCreate) {
  const BOOLEAN checkImageFirst =
      (BOOLEAN)(IsDestructiveCreate && OpenRequiringOplock &&
                !FsRtlCurrentBatchOplock(DokanGetFcbOplock(Fcb)));
  NTSTATUS status = STATUS_SUCCESS;

  if (checkImageFirst) {
    status = DokanCheckDestructiveImageSection(RequestContext, Fcb, Ccb,
                                               EventContext);
    if (status == STATUS_PENDING || !NT_SUCCESS(status)) {
      return status;
    }
  }

  status = DokanEvaluateCreateOplockState(RequestContext, Fcb, Ccb,
                                          OpenRequiringOplock);
  if (status == STATUS_PENDING || !NT_SUCCESS(status)) {
    return status;
  }

  if (IsDestructiveCreate && !checkImageFirst) {
    NTSTATUS imageStatus = DokanCheckDestructiveImageSection(
        RequestContext, Fcb, Ccb, EventContext);
    if (imageStatus == STATUS_PENDING || !NT_SUCCESS(imageStatus)) {
      return imageStatus;
    }
  }

  return status;
}

// Validates data-section constraints and flushes/purges cached data before
// dispatching a destructive FILE_OVERWRITE, FILE_OVERWRITE_IF, or
// FILE_SUPERSEDE create to user mode. ImageSectionObject was already checked
// by DokanEvaluateCreateOplockAndImageSection under the same exclusive
// DokanFCBLockRW(Fcb). Must be called on a create dispatch or oplock-retry
// thread at PASSIVE_LEVEL (never on a user-mode pull thread) with
// DokanFCBLockRW(Fcb) held exclusively and neither Vcb->Resource nor
// Fcb->PagingIoResource held.
static NTSTATUS DokanPrepareOverwriteOrSupersedeCreate(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in BOOLEAN IsDestructiveCreate) {
  if (!IsDestructiveCreate) {
    return STATUS_SUCCESS;
  }

  if (Fcb->SectionObjectPointers.DataSectionObject != NULL) {
    LARGE_INTEGER zero = {0};
    if (!MmCanFileBeTruncated(&Fcb->SectionObjectPointers, &zero)) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Cannot overwrite/supersede user-mapped file FCB=%p",
                         Fcb);
      return STATUS_USER_MAPPED_FILE;
    }
    NTSTATUS flushStatus = DokanFlushAndPurgeFcbChecked(RequestContext, Fcb);
    if (!NT_SUCCESS(flushStatus)) {
      return flushStatus;
    }
  }

  return STATUS_SUCCESS;
}

// Validates destructive overwrite/supersede data-section constraints and
// commits share-access, pending-create, attribute-only, and pending-overwrite
// admission state. Must be called on a create dispatch or oplock-retry thread
// at PASSIVE_LEVEL (never on a user-mode pull thread) with
// DokanFCBLockRW(Fcb) held exclusively and neither Vcb->Resource nor
// Fcb->PagingIoResource held.
static NTSTATUS DokanPrepareAndAdmitCreate(
    __in PREQUEST_CONTEXT RequestContext, __in PFILE_OBJECT FileObject,
    __in PDokanFCB Fcb, __in PDokanCCB Ccb,
    __in const EVENT_CONTEXT *EventContext, __in BOOLEAN IsDestructiveCreate,
    __in BOOLEAN CheckedShareAccess) {
  NTSTATUS status = DokanPrepareOverwriteOrSupersedeCreate(RequestContext, Fcb,
                                                           IsDestructiveCreate);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  // Commit share access only after oplock and overwrite section checks succeed
  // so parked or rejected creates never leave stale or duplicate reservations
  // in Fcb->ShareAccess.
  if (!Ccb->ShareAccessAdded) {
    if (CheckedShareAccess) {
      IoUpdateShareAccess(FileObject, &Fcb->ShareAccess);
    } else {
      IoSetShareAccess(
          EventContext->Operation.Create.SecurityContext.DesiredAccess,
          EventContext->Operation.Create.ShareAccess, FileObject,
          &Fcb->ShareAccess);
    }
    Ccb->ShareAccessAdded = TRUE;
  }

  // Count this admitted create while it is pending in user mode so concurrent
  // exclusive oplock requests and creates observe it before
  // DokanCompleteCreate increments UncleanCount.
  if (!Ccb->PendingCreateCounted) {
    if (Fcb->PendingCreateCount == 0) {
      KeClearEvent(&Fcb->PendingCreateDoneEvent);
    }
    ++Fcb->PendingCreateCount;
    Ccb->PendingCreateCounted = TRUE;
    ASSERT(!Ccb->AttributeOnlyCounted);
    const ACCESS_MASK effectiveAccess =
        DokanGetEffectiveCreateAccess(RequestContext->IrpSp, EventContext);
    if (DokanCoreIsAttributeOnlyAccess(effectiveAccess,
                                       IsDestructiveCreate != FALSE)) {
      ++Fcb->AttributeOnlyOpenCount;
      Ccb->AttributeOnlyCounted = TRUE;
    }
    DokanUpdateFcbOpenOrPendingCreateLocked(Fcb);
  }

  // Serialize concurrent SyncTypeCreateSection attempts and non-paging write
  // EOF updates while this destructive create executes in user mode. Track the
  // concurrent write high-water mark per pending CCB (starting at 0 here) so
  // writes completed before this create starts are not carried into it, while
  // a failed overlapping create leaves sibling pending CCBs untouched.
  if (IsDestructiveCreate && !Ccb->PendingOverwriteCounted) {
    InterlockedExchange64(&Ccb->OverwriteConcurrentWriteEnd, 0);
    DokanAcquirePendingOverwriteRef(Fcb);
    Ccb->PendingOverwriteCounted = TRUE;
  }

  return STATUS_SUCCESS;
}

static BOOLEAN DokanIsPreStartSystemVolumeInfoPath(
    __in const UNICODE_STRING *FileName) {
  if (FileName->Length < systemVolumeInformationFileName.Length ||
      FileName->Buffer == NULL) {
    return FALSE;
  }
  if (!RtlPrefixUnicodeString(&systemVolumeInformationFileName, FileName,
                              /*CaseInSensitive=*/TRUE)) {
    return FALSE;
  }
  if (FileName->Length == systemVolumeInformationFileName.Length) {
    return TRUE;
  }
  if (FileName->Length <
      systemVolumeInformationFileName.Length + sizeof(WCHAR)) {
    return FALSE;
  }
  WCHAR nextChar =
      FileName->Buffer[systemVolumeInformationFileName.Length / sizeof(WCHAR)];
  return (BOOLEAN)(nextChar == L'\\' || nextChar == L':');
}

// Handles IRP_MJ_CREATE on device objects without a VCB (the three global
// control devices and direct opens of a per-mount disk device object). None of
// these devices expose a file namespace, so reject trailing-name and relative
// opens and report FILE_OPENED for bare opens.
static NTSTATUS DokanHandleNonVolumeCreate(__in PREQUEST_CONTEXT RequestContext,
                                           __in const FILE_OBJECT *FileObject) {
  RequestContext->Irp->IoStatus.Information = 0;
  if (FileObject->FileName.Length != 0) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejecting non-empty FileName (Length=%lu) on non-volume device",
        (ULONG)FileObject->FileName.Length);
    return STATUS_OBJECT_NAME_INVALID;
  }
  if (FileObject->RelatedFileObject != NULL) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejecting relative open (RelatedFileObject=%p) on non-volume device",
        FileObject->RelatedFileObject);
    return STATUS_INVALID_PARAMETER;
  }
  RequestContext->Irp->IoStatus.Information = FILE_OPENED;
  return STATUS_SUCCESS;
}

// Handles early IRP_MJ_CREATE requests arriving before user mode starts
// pulling events (internal mount trigger, pre-mount root FileFs* probes, and
// early minifilter opens). Rejects System Volume Information (case-insensitive)
// and snapvol.cfg without deadlocking mount startup; returns FILE_OPENED for
// accepted pre-start opens.
static NTSTATUS DokanHandlePreStartCreate(__in PREQUEST_CONTEXT RequestContext,
                                          __in PFILE_OBJECT FileObject,
                                          __in PDOKAN_LOGGER Logger) {
  DOKAN_LOG_FINE_IRP(RequestContext,
                     "Pre-event-loop open before startup is finished.");
  if (FileObject->FileName.Length > 0 && FileObject->FileName.Buffer != NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Verify if the system tries to access System Volume");
    if (DokanIsPreStartSystemVolumeInfoPath(&FileObject->FileName)) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "It's an access to System Volume, so don't return "
                         "SUCCESS. We don't have one.");
      return STATUS_NO_SUCH_FILE;
    }
    // VMware App Volumes Agent would immediately issue an unmount request if a
    // dummy handle were returned for this file before startup finishes, which
    // can deadlock in that mount context.
    if (RtlEqualUnicodeString(&FileObject->FileName, &snapvolCfgFileName,
                              /*CaseInsensitive=*/TRUE)) {
      DokanLogInfo(Logger,
                   L"Failing open request for snapvol.cfg before "
                   L"IOCTL_EVENT_WAIT");
      return STATUS_NO_SUCH_FILE;
    }
  }
  BOOLEAN isInternalRootOpen =
      (BOOLEAN)(RequestContext->Irp->RequestorMode == KernelMode &&
                (FileObject->FileName.Length == 0 ||
                 (FileObject->FileName.Length == sizeof(WCHAR) &&
                  FileObject->FileName.Buffer != NULL &&
                  FileObject->FileName.Buffer[0] == L'\\')));
  if (isInternalRootOpen) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Handle created before IOCTL_EVENT_WAIT for file \"%wZ\"",
        &FileObject->FileName);
  } else {
    DokanLogInfo(Logger,
                 L"Handle created before IOCTL_EVENT_WAIT for file \"%wZ\"",
                 &FileObject->FileName);
  }
  FileObject->FsContext = &RequestContext->Vcb->PreStartFileHeader;
  RequestContext->Irp->IoStatus.Information = FILE_OPENED;
  return STATUS_SUCCESS;
}

// Resolves the base name for a relative IRP_MJ_CREATE. For non-FCB handles
// (FsContext2 == NULL), allows rooted targets on FO_DIRECT_DEVICE_OPEN (used
// by direct-device relative rename) and empty-name volume reopens, rejecting
// non-empty relative names against volume handles and all other non-FCB
// handles with STATUS_INVALID_PARAMETER (matching NTFS).
static NTSTATUS DokanResolveRelatedCreateFileName(
    __in PREQUEST_CONTEXT RequestContext, __in PFILE_OBJECT FileObject,
    __in_opt PFILE_OBJECT RelatedFileObject,
    __out PUNICODE_STRING *OutRelatedFileName) {
  *OutRelatedFileName = NULL;
  if (RelatedFileObject == NULL) {
    return STATUS_SUCCESS;
  }

  if (RelatedFileObject->FsContext2 == NULL) {
    if (FileObject->FileName.Length == 0) {
      if (RelatedFileObject->FsContext ==
          &RequestContext->Vcb->VolumeFileHeader) {
        return STATUS_SUCCESS;
      }
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "Rejecting empty-name relative create against non-volume "
          "RelatedFileObject=%p",
          RelatedFileObject);
      return STATUS_INVALID_PARAMETER;
    }
    BOOLEAN isRooted = (BOOLEAN)(FileObject->FileName.Length >= sizeof(WCHAR) &&
                                 FileObject->FileName.Buffer != NULL &&
                                 FileObject->FileName.Buffer[0] == L'\\');
    if (isRooted && FlagOn(RelatedFileObject->Flags, FO_DIRECT_DEVICE_OPEN)) {
      return STATUS_SUCCESS;
    }
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejecting relative create against non-FCB RelatedFileObject=%p "
        "(Flags=0x%lx, FileName=\"%wZ\")",
        RelatedFileObject, RelatedFileObject->Flags, &FileObject->FileName);
    return STATUS_INVALID_PARAMETER;
  }

  if (GetIdentifierType(RelatedFileObject->FsContext2) != CCB) {
    return STATUS_INVALID_PARAMETER;
  }
  // Using relatedFileObject->FileName is not safe here; copy the cached FCB
  // name under Fcb->MainResource shared.
  PDokanCCB relatedCcb = (PDokanCCB)RelatedFileObject->FsContext2;
  PDokanFCB relatedFcb = relatedCcb->Fcb;
  if (relatedFcb == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  DokanFCBLockRO(relatedFcb);
  if (DokanFCBIsPosixUnlinked(relatedFcb)) {
    // Reject relative opens (including empty-name reopens, which Dokan's
    // path-based create contract cannot bind back to the detached object) so
    // they never resolve against the replacement at relatedFcb->FileName.
    DokanFCBUnlock(relatedFcb);
    return STATUS_DELETE_PENDING;
  }
  if (relatedFcb->FileName.Length == 0 || relatedFcb->FileName.Buffer == NULL) {
    DokanFCBUnlock(relatedFcb);
    return STATUS_INVALID_PARAMETER;
  }
  PUNICODE_STRING relatedFileName = DokanAlloc(sizeof(UNICODE_STRING));
  if (relatedFileName == NULL) {
    DokanFCBUnlock(relatedFcb);
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Can't allocatePool for relatedFileName");
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  relatedFileName->Buffer = DokanAlloc(relatedFcb->FileName.MaximumLength);
  if (relatedFileName->Buffer == NULL) {
    DokanFCBUnlock(relatedFcb);
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Can't allocatePool for relatedFileName buffer");
    DokanFree(relatedFileName);
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  relatedFileName->MaximumLength = relatedFcb->FileName.MaximumLength;
  relatedFileName->Length = relatedFcb->FileName.Length;
  RtlUnicodeStringCopy(relatedFileName, &relatedFcb->FileName);
  DokanFCBUnlock(relatedFcb);
  *OutRelatedFileName = relatedFileName;
  return STATUS_SUCCESS;
}

static VOID DokanWriteIntermediateUnicodeString(__in PVOID EventContextBase,
                                                __in ULONG SlotOffset,
                                                __in_bcount_opt(Length)
                                                    const WCHAR *Buffer,
                                                __in USHORT Length,
                                                __in USHORT MaxLen) {
  PDOKAN_UNICODE_STRING_INTERMEDIATE dst =
      (PDOKAN_UNICODE_STRING_INTERMEDIATE)((PCHAR)EventContextBase +
                                           SlotOffset);
  dst->Length = Length;
  dst->MaximumLength = MaxLen;
  if (Length > 0 && Buffer != NULL) {
    RtlCopyMemory(dst->Buffer, Buffer, Length);
    *(WCHAR *)((PCHAR)dst->Buffer + Length) = 0;
  } else {
    dst->Buffer[0] = 0;
  }
}

typedef struct _DOKAN_CREATE_ACCESS_INPUTS {
  PSECURITY_DESCRIPTOR AssignedSd;
  ULONG SdLen;
  ULONG ObjNameLen;
  ULONG ObjTypeLen;
  BOOLEAN SdAssignFailed;
  NTSTATUS SdAssignStatus;
} DOKAN_CREATE_ACCESS_INPUTS, *PDOKAN_CREATE_ACCESS_INPUTS;

static VOID DokanGetAccessStateNameLengths(
    __in_opt const ACCESS_STATE *AccessState, __out PULONG OutObjNameLen,
    __out PULONG OutObjTypeLen) {
  *OutObjNameLen = 0;
  *OutObjTypeLen = 0;
  if (AccessState == NULL) {
    return;
  }
  if (AccessState->ObjectName.Length > 0 &&
      AccessState->ObjectName.Buffer != NULL) {
    *OutObjNameLen = AccessState->ObjectName.Length;
  }
  if (AccessState->ObjectTypeName.Length > 0 &&
      AccessState->ObjectTypeName.Buffer != NULL) {
    *OutObjTypeLen = AccessState->ObjectTypeName.Length;
  }
}

// Pre-checks whether an outbound IRP_MJ_CREATE EVENT_CONTEXT frame can fit
// within EVENT_CONTEXT_MAX_SIZE (assuming sd_len == 0) before resolving or
// allocating an FCB or CCB. Uses the untrimmed FileNameLength from
// DokanBuildCreateFileName (after UNC-prefix and trailing-backslash
// stripping): DokanComputeCreateLookupKey sets useOriginalFileNameForEvent for
// both SL_OPEN_TARGET_DIRECTORY and trimmed :$DATA / ::$DATA paths, and
// otherwise Fcb->FileName.Length equals FileNameLength, so
// DokanBuildCreateEventContext always forwards FileNameLength bytes.
// Un-encodable creates therefore return STATUS_INVALID_PARAMETER before FCB
// lookup (ahead of delete-pending, FILE_CREATE collision, and SeAssignSecurity
// checks). DokanBuildCreateEventContext keeps the full DokanCorePlanCreateEvent
// check for security-descriptor-driven overflows after SeAssignSecurity.
static NTSTATUS DokanPrecheckCreateEventFrameSize(
    __in PREQUEST_CONTEXT RequestContext, __in ULONG FileNameLength) {
  const PIO_SECURITY_CONTEXT secCtx =
      RequestContext->IrpSp->Parameters.Create.SecurityContext;
  ULONG objNameLen = 0;
  ULONG objTypeLen = 0;
  DokanGetAccessStateNameLengths((secCtx != NULL) ? secCtx->AccessState : NULL,
                                 &objNameLen, &objTypeLen);
  DOKAN_CORE_CREATE_EVENT_LAYOUT layout;
  if (!DokanCorePlanCreateEvent(
          (uint32_t)sizeof(EVENT_CONTEXT),
          (uint32_t)FIELD_OFFSET(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer),
          (uint32_t)sizeof(DOKAN_UNICODE_STRING_INTERMEDIATE),
          /*slot_align=*/8u, /*sd_len=*/0u, objNameLen, objTypeLen,
          FileNameLength, EVENT_CONTEXT_MAX_SIZE, &layout)) {
    InterlockedIncrement64((LONG64 *)&RequestContext->Vcb->VolumeMetrics
                               .LargeIRPRegistrationCanceled);
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Create event frame exceeds EVENT_CONTEXT_MAX_SIZE "
                       "before FCB lookup (obj=%lu type=%lu name=%lu)",
                       objNameLen, objTypeLen, FileNameLength);
    return STATUS_INVALID_PARAMETER;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS DokanCaptureCreateAccessStateInputs(
    __in const IO_STACK_LOCATION *IrpSp, __in ULONG EffectiveDisposition,
    __out PDOKAN_CREATE_ACCESS_INPUTS OutInputs) {
  RtlZeroMemory(OutInputs, sizeof(*OutInputs));
  OutInputs->SdAssignStatus = STATUS_SUCCESS;

  const PACCESS_STATE accessState =
      IrpSp->Parameters.Create.SecurityContext->AccessState;
  if (accessState == NULL) {
    return STATUS_SUCCESS;
  }

  // Only dispositions that may create a new object consume an explicit create
  // security descriptor; FILE_OPEN and FILE_OVERWRITE (including
  // SL_OPEN_TARGET_DIRECTORY and read-only-downgraded FILE_OPEN_IF) skip
  // SeAssignSecurity.
  const BOOLEAN mayCreate =
      (BOOLEAN)(EffectiveDisposition == FILE_CREATE ||
                EffectiveDisposition == FILE_OPEN_IF ||
                EffectiveDisposition == FILE_OVERWRITE_IF ||
                EffectiveDisposition == FILE_SUPERSEDE);
  if (accessState->SecurityDescriptor != NULL && mayCreate) {
    BOOLEAN isDirObject = (BOOLEAN)((IrpSp->Parameters.Create.Options &
                                     FILE_DIRECTORY_FILE) != 0);
    NTSTATUS sdStatus = SeAssignSecurity(
        NULL,  // Parent inheritance is handled in user mode.
        accessState->SecurityDescriptor, &OutInputs->AssignedSd, isDirObject,
        &accessState->SubjectSecurityContext, IoGetFileObjectGenericMapping(),
        PagedPool);
    if (NT_SUCCESS(sdStatus)) {
      if (OutInputs->AssignedSd != NULL) {
        OutInputs->SdLen = RtlLengthSecurityDescriptor(OutInputs->AssignedSd);
      }
    } else {
      OutInputs->AssignedSd = NULL;
      if (EffectiveDisposition == FILE_CREATE) {
        return sdStatus;
      }
      OutInputs->SdAssignFailed = TRUE;
      OutInputs->SdAssignStatus = sdStatus;
    }
  }
  DokanGetAccessStateNameLengths(accessState, &OutInputs->ObjNameLen,
                                 &OutInputs->ObjTypeLen);
  return STATUS_SUCCESS;
}

static VOID DokanPopulateCreateAccessState(
    __in const ACCESS_STATE *AccessState,
    __in const DOKAN_CORE_CREATE_EVENT_LAYOUT *Layout, __in USHORT ObjNameLen,
    __in USHORT ObjTypeLen, __inout PEVENT_CONTEXT EventContext) {
  PDOKAN_ACCESS_STATE_INTERMEDIATE dstAccess =
      &EventContext->Operation.Create.SecurityContext.AccessState;
  dstAccess->SecurityEvaluated = AccessState->SecurityEvaluated;
  dstAccess->GenerateAudit = AccessState->GenerateAudit;
  dstAccess->GenerateOnClose = AccessState->GenerateOnClose;
  dstAccess->AuditPrivileges = AccessState->AuditPrivileges;
  dstAccess->Flags = AccessState->Flags;
  dstAccess->RemainingDesiredAccess = AccessState->RemainingDesiredAccess;
  dstAccess->PreviouslyGrantedAccess = AccessState->PreviouslyGrantedAccess;
  dstAccess->OriginalDesiredAccess = AccessState->OriginalDesiredAccess;

  // All trailing slice offsets are relative to EVENT_CONTEXT (0 iff absent).
  dstAccess->SecurityDescriptorOffset = Layout->sd_offset;
  dstAccess->UnicodeStringObjectNameOffset = Layout->obj_name_offset;
  dstAccess->UnicodeStringObjectTypeOffset = Layout->obj_type_offset;

  if (Layout->obj_name_offset != 0) {
    DokanWriteIntermediateUnicodeString(EventContext, Layout->obj_name_offset,
                                        AccessState->ObjectName.Buffer,
                                        ObjNameLen, Layout->obj_name_max_len);
  }
  if (Layout->obj_type_offset != 0) {
    DokanWriteIntermediateUnicodeString(EventContext, Layout->obj_type_offset,
                                        AccessState->ObjectTypeName.Buffer,
                                        ObjTypeLen, Layout->obj_type_max_len);
  }
}

// Plans, allocates, and populates the outbound IRP_MJ_CREATE EVENT_CONTEXT
// frame. Always releases any SeAssignSecurity descriptor before returning. Must
// be called with DokanFCBLockRW(Fcb) held exclusively.
static NTSTATUS DokanBuildCreateEventContext(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanFCB Fcb,
    __in PDokanCCB Ccb,
    __in_bcount_opt(EventFileNameLength) const WCHAR *EventFileName,
    __in ULONG EventFileNameLength, __in BOOLEAN IsReadOnly,
    __in BOOLEAN OpenTargetDirectory, __out PEVENT_CONTEXT *OutEventContext) {
  *OutEventContext = NULL;
  if (EventFileNameLength > 0 && EventFileName == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  // Clear unconditionally so an oplock-break retry reusing Ccb cannot retain a
  // stale SeAssignSecurity failure from an earlier attempt.
  Ccb->SdAssignFailed = FALSE;
  Ccb->SdAssignStatus = STATUS_SUCCESS;

  const PIO_SECURITY_CONTEXT secCtx =
      RequestContext->IrpSp->Parameters.Create.SecurityContext;
  const PACCESS_STATE accessState = secCtx->AccessState;
  const ULONG effectiveCreateOptions = DokanCoreEffectiveCreateOptions(
      IsReadOnly != FALSE, RequestContext->IrpSp->Parameters.Create.Options,
      OpenTargetDirectory != FALSE);
  const ULONG effectiveDisposition =
      OpenTargetDirectory ? FILE_OPEN
                          : ((effectiveCreateOptions >> 24) & 0xFFu);

  DOKAN_CREATE_ACCESS_INPUTS inputs;
  NTSTATUS captureStatus = DokanCaptureCreateAccessStateInputs(
      RequestContext->IrpSp, effectiveDisposition, &inputs);
  if (!NT_SUCCESS(captureStatus)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "SeAssignSecurity failed on FILE_CREATE: 0x%08x",
                       captureStatus);
    return captureStatus;
  }

  DOKAN_CORE_CREATE_EVENT_LAYOUT layout;
  if (!DokanCorePlanCreateEvent(
          (uint32_t)sizeof(EVENT_CONTEXT),
          (uint32_t)FIELD_OFFSET(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer),
          (uint32_t)sizeof(DOKAN_UNICODE_STRING_INTERMEDIATE),
          /*slot_align=*/8u, inputs.SdLen, inputs.ObjNameLen, inputs.ObjTypeLen,
          EventFileNameLength, EVENT_CONTEXT_MAX_SIZE, &layout)) {
    if (inputs.AssignedSd != NULL) {
      SeDeassignSecurity(&inputs.AssignedSd);
    }
    InterlockedIncrement64((LONG64 *)&RequestContext->Vcb->VolumeMetrics
                               .LargeIRPRegistrationCanceled);
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Create event frame failed bounds validation "
                       "(sd=%lu obj=%lu type=%lu name=%lu)",
                       inputs.SdLen, inputs.ObjNameLen, inputs.ObjTypeLen,
                       EventFileNameLength);
    return STATUS_INVALID_PARAMETER;
  }

  PEVENT_CONTEXT eventContext =
      AllocateEventContext(RequestContext, layout.raw_event_length, Ccb);
  if (eventContext == NULL) {
    if (inputs.AssignedSd != NULL) {
      SeDeassignSecurity(&inputs.AssignedSd);
    }
    DOKAN_LOG_FINE_IRP(RequestContext, "Was not able to allocate eventContext");
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  if (accessState != NULL) {
    DokanPopulateCreateAccessState(accessState, &layout,
                                   (USHORT)inputs.ObjNameLen,
                                   (USHORT)inputs.ObjTypeLen, eventContext);
  }

  ACCESS_MASK forwardedDesiredAccess = secCtx->DesiredAccess;
  if (accessState != NULL &&
      !FlagOn(accessState->RemainingDesiredAccess, MAXIMUM_ALLOWED)) {
    // Keep the forwarded DesiredAccess aligned with RemainingDesiredAccess if
    // an upper filter already resolved MAXIMUM_ALLOWED, so user mode does not
    // return DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS and get rejected.
    forwardedDesiredAccess &= ~(ACCESS_MASK)MAXIMUM_ALLOWED;
  }
  eventContext->Operation.Create.SecurityContext.DesiredAccess =
      forwardedDesiredAccess;
  eventContext->Operation.Create.FileAttributes =
      RequestContext->IrpSp->Parameters.Create.FileAttributes;
  eventContext->Operation.Create.CreateOptions = effectiveCreateOptions;
  eventContext->Operation.Create.ShareAccess =
      RequestContext->IrpSp->Parameters.Create.ShareAccess;
  eventContext->Operation.Create.FileNameLength = EventFileNameLength;
  eventContext->Operation.Create.FileNameOffset = layout.file_name_offset;
  eventContext->Operation.Create.FcbId = Fcb->FcbId;
  eventContext->Operation.Create.AllocationSize =
      RequestContext->Irp->Overlay.AllocationSize;
  eventContext->Operation.Create.SecurityDescriptorLength = inputs.SdLen;
  eventContext->Operation.Create.CreateFlags =
      inputs.SdAssignFailed ? DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED : 0u;
  eventContext->Operation.Create.SdAssignStatus = inputs.SdAssignStatus;
  eventContext->Operation.Create.Reserved0 = 0;

  Ccb->SdAssignFailed = inputs.SdAssignFailed;
  Ccb->SdAssignStatus = inputs.SdAssignStatus;

  if (inputs.AssignedSd != NULL) {
    if (inputs.SdLen > 0) {
      ASSERT(layout.sd_offset >= sizeof(EVENT_CONTEXT));
      RtlCopyMemory((PCHAR)eventContext + layout.sd_offset, inputs.AssignedSd,
                    inputs.SdLen);
    }
    SeDeassignSecurity(&inputs.AssignedSd);
  }

  eventContext->Context = 0;

  if (EventFileNameLength > 0) {
    ASSERT(layout.file_name_offset >= sizeof(EVENT_CONTEXT));
    PCHAR dstFileName = (PCHAR)eventContext + layout.file_name_offset;
    RtlCopyMemory(dstFileName, EventFileName, EventFileNameLength);
    *(PWCHAR)(dstFileName + EventFileNameLength) = 0;
  }

  *OutEventContext = eventContext;
  return STATUS_SUCCESS;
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
  PDokanFCB fcb = NULL;
  PDokanCCB ccb = NULL;
  PWCHAR fileName = NULL;
  BOOLEAN useOriginalFileNameForEvent = FALSE;
  PUNICODE_STRING relatedFileName = NULL;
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

    // Reject open-by-ID before logging FileName with %wZ, non-volume handling,
    // reparse-point fixup, pre-start create handling, or leading-backslash
    // stripping so binary 8/16-byte IDs are never treated as UTF-16 paths.
    if (FlagOn(RequestContext->IrpSp->Parameters.Create.Options,
               FILE_OPEN_BY_FILE_ID)) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Rejecting FILE_OPEN_BY_FILE_ID (FileObject=%p "
                         "Length=%u Options=%lx)",
                         fileObject, (unsigned)fileObject->FileName.Length,
                         RequestContext->IrpSp->Parameters.Create.Options);
      RequestContext->Irp->IoStatus.Information = 0;
      status = STATUS_NOT_IMPLEMENTED;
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
      status = DokanHandleNonVolumeCreate(RequestContext, fileObject);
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
      status = DokanHandlePreStartCreate(RequestContext, fileObject, &logger);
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

    if ((fileObject->FileName.Length >= 2 * sizeof(WCHAR)) &&
        (fileObject->FileName.Buffer != NULL) &&
        (fileObject->FileName.Buffer[1] == L'\\') &&
        (fileObject->FileName.Buffer[0] == L'\\')) {
      fileObject->FileName.Length -= sizeof(WCHAR);

      RtlMoveMemory(&fileObject->FileName.Buffer[0],
                    &fileObject->FileName.Buffer[1],
                    fileObject->FileName.Length);
    }

    status = DokanResolveRelatedCreateFileName(
        RequestContext, fileObject, relatedFileObject, &relatedFileName);
    if (!NT_SUCCESS(status)) {
      __leave;
    }

    BOOLEAN openTargetDirectory =
        BooleanFlagOn(RequestContext->IrpSp->Flags, SL_OPEN_TARGET_DIRECTORY);

    if (relatedFileName == NULL && fileObject->FileName.Length == 0) {
      DOKAN_LOG_FINE_IRP(RequestContext, "Request for FS device");
      status = (NTSTATUS)DokanCoreValidateVolumeOpen(
          disposition, RequestContext->IrpSp->Parameters.Create.Options,
          openTargetDirectory != FALSE);
      if (NT_SUCCESS(status)) {
        SetFileObjectForVCB(fileObject, RequestContext->Vcb);
        RequestContext->Irp->IoStatus.Information = FILE_OPENED;
      }
      __leave;
    }

    status =
        DokanBuildCreateFileName(RequestContext, fileObject, relatedFileName,
                                 &fileName, &fileNameLength);
    if (!NT_SUCCESS(status)) {
      __leave;
    }

    BOOLEAN isReadOnly =
        (BOOLEAN)(IS_DEVICE_READ_ONLY(RequestContext->DeviceObject) != 0);
    status = (NTSTATUS)DokanCoreValidateCreatePolicy(
        isReadOnly != FALSE, disposition,
        RequestContext->IrpSp->Parameters.Create.Options,
        RequestContext->IrpSp->Parameters.Create.FileAttributes,
        openTargetDirectory != FALSE);
    if (!NT_SUCCESS(status)) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Create policy rejected request: 0x%08x", status);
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

    status = DokanPrecheckCreateEventFrameSize(RequestContext, fileNameLength);
    if (!NT_SUCCESS(status)) {
      __leave;
    }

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

    const WCHAR *eventFileName =
        useOriginalFileNameForEvent ? fileName : fcb->FileName.Buffer;
    ULONG eventFileNameLength =
        useOriginalFileNameForEvent ? fileNameLength : fcb->FileName.Length;
    status = DokanBuildCreateEventContext(
        RequestContext, fcb, ccb, eventFileName, eventFileNameLength,
        isReadOnly, openTargetDirectory, &eventContext);
    if (!NT_SUCCESS(status)) {
      __leave;
    }

    OplockDebugRecordCreateRequest(
        fcb,
        RequestContext->IrpSp->Parameters.Create.SecurityContext->DesiredAccess,
        RequestContext->IrpSp->Parameters.Create.ShareAccess);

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

      status =
          DokanCheckShareAccess(RequestContext, fileObject, fcb,
                                RequestContext->IrpSp->Parameters.Create
                                    .SecurityContext->DesiredAccess,
                                eventContext->Operation.Create.ShareAccess);

      if (!NT_SUCCESS(status)) {
        status = DokanHandleCreateShareAccessFailure(RequestContext, fileObject,
                                                     fcb, eventContext, status);
        if (status != STATUS_SUCCESS) {
          __leave;
        }
      }
      checkedShareAccess = TRUE;
    }

    const BOOLEAN isDestructiveCreate =
        DokanIsDestructiveFileCreate(fcb, disposition, openTargetDirectory);
    status = DokanEvaluateCreateOplockAndImageSection(
        RequestContext, fcb, ccb, eventContext, openRequiringOplock,
        isDestructiveCreate);
    if (status == STATUS_PENDING || !NT_SUCCESS(status)) {
      __leave;
    }

    status = DokanPrepareAndAdmitCreate(RequestContext, fileObject, fcb, ccb,
                                        eventContext, isDestructiveCreate,
                                        checkedShareAccess);
    if (!NT_SUCCESS(status)) {
      __leave;
    }

    // Snapshot SizeEpoch before registering so a delayed non-destructive
    // DOKAN_CREATE_REPLY_HAS_SIZES reply (or one overtaken by a non-suppressed
    // batched query in DokanCompleteIrp) cannot roll back newer cached sizes.
    RequestContext->QuerySizeEpoch = DokanReadFcbSizeEpoch(fcb);

    // DokanRegisterPendingIrp takes ownership of eventContext, including on
    // error returns; mark it consumed before calling so an unwind cannot
    // double-free it.
    eventContextConsumed = TRUE;
    status = DokanRegisterPendingIrp(RequestContext, eventContext);
  } __finally {
    // __leave exits the __try block normally (AbnormalTermination() is FALSE).
    // With no return/goto exits inside __try, AbnormalTermination() is non-zero
    // only on an exception unwind, which can happen while status is still an
    // NT_SUCCESS value. Do not release Vcb->OpenFileCount here;
    // DokanDispatchRequest releases it after catching the exception.
    const BOOLEAN failed =
        (BOOLEAN)(AbnormalTermination() || !NT_SUCCESS(status));

    //
    //  If we're not getting out with success, and if the caller wanted
    //  atomic create-with-oplock semantics make sure we back out any
    //  oplock that may have been granted.
    //
    //  Also unwind any share access that was added to the fcb

    if (failed) {
      if (ccb != NULL) {
        ASSERT(!ccb->PendingOverwriteCounted || fcbLocked);
        DokanReleasePendingOverwriteIfCounted(ccb);
        ASSERT(!ccb->AttributeOnlyCounted || fcbLocked);
        DokanReleaseAttributeOnlyIfCounted(ccb);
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

    // DokanRegisterPendingIrp consumes eventContext. Free it on every exit path
    // where it was not handed off, including STATUS_PENDING from async oplock
    // breaks (where NT_SUCCESS(status) is TRUE).
    if (!eventContextConsumed && eventContext) {
      DokanFreeEventContext(eventContext);
    }

    if (failed) {
      if (RequestContext->IsRetryCreate && ccb == NULL && fileObject != NULL &&
          fileObject->FsContext2 != NULL &&
          GetIdentifierType(fileObject->FsContext2) == CCB) {
        EVENT_INFORMATION eventInfo;
        RtlZeroMemory(&eventInfo, sizeof(eventInfo));
        eventInfo.Status = NT_SUCCESS(status) ? STATUS_UNSUCCESSFUL : status;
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

// Checks SeSecurityPrivilege against the create IRP's captured subject context
// (never SeSinglePrivilegeCheck, because DokanCompleteCreate runs on the
// user-mode pull thread). Honors SL_FORCE_ACCESS_CHECK for kernel-mode IRPs.
// Must run at PASSIVE_LEVEL because ACCESS_STATE may reside in paged pool.
static BOOLEAN DokanHasCreateSecurityPrivilege(
    __in const REQUEST_CONTEXT *RequestContext,
    __inout PACCESS_STATE AccessState) {
  const KPROCESSOR_MODE accessMode =
      FlagOn(RequestContext->IrpSp->Flags, SL_FORCE_ACCESS_CHECK)
          ? UserMode
          : RequestContext->Irp->RequestorMode;
  if (accessMode == KernelMode) {
    return TRUE;
  }
  PSECURITY_SUBJECT_CONTEXT subjectContext =
      &AccessState->SubjectSecurityContext;
  if (subjectContext->PrimaryToken == NULL) {
    return FALSE;
  }
  PRIVILEGE_SET privilegeSet;
  RtlZeroMemory(&privilegeSet, sizeof(privilegeSet));
  privilegeSet.PrivilegeCount = 1;
  privilegeSet.Control = PRIVILEGE_SET_ALL_NECESSARY;
  privilegeSet.Privilege[0].Luid = RtlConvertLongToLuid(SE_SECURITY_PRIVILEGE);
  privilegeSet.Privilege[0].Attributes = 0;

  SeLockSubjectContext(subjectContext);
  // Reject anonymous and identification-level impersonation tokens before
  // checking privileges, matching sys/access.c and sys/notification.c.
  BOOLEAN held = FALSE;
  if (subjectContext->ClientToken == NULL ||
      subjectContext->ImpersonationLevel >= SecurityImpersonation) {
    held = SePrivilegeCheck(&privilegeSet, subjectContext, accessMode);
  }
  SeUnlockSubjectContext(subjectContext);
  return held;
}

// Reconciles Fcb->ShareAccess and section-conflict guards against the resolved
// effective access mask (PreviouslyGrantedAccess | GrantedAccess) for a
// MAXIMUM_ALLOWED create reply carrying DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS.
// Must run at PASSIVE_LEVEL outside PendingIrp.ListLock with
// DokanFCBLockRW(Fcb) held exclusively and neither Vcb->Resource,
// Fcb->PagingIoResource, nor Fcb->SizeLock held.
static NTSTATUS DokanReconcileCreateShareAccess(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB Fcb,
    __inout PDokanCCB Ccb, __in ACCESS_MASK EffectiveAccess) {
  PFILE_OBJECT fileObject = RequestContext->IrpSp->FileObject;
  const USHORT shareAccess =
      RequestContext->IrpSp->Parameters.Create.ShareAccess;

  // Remove any dispatch-time reservation (e.g. explicit bits on a mixed
  // MAXIMUM_ALLOWED | FILE_READ_DATA open) so it cannot self-conflict or
  // double-count, and clear all six FILE_OBJECT access/share booleans because
  // IoCheckShareAccess leaves prior bits untouched on a metadata-only mask.
  DokanRemoveShareAccessIfAdded(fileObject, Ccb);
  fileObject->ReadAccess = FALSE;
  fileObject->WriteAccess = FALSE;
  fileObject->DeleteAccess = FALSE;
  fileObject->SharedRead = FALSE;
  fileObject->SharedWrite = FALSE;
  fileObject->SharedDelete = FALSE;

  if (!FlagOn(shareAccess, FILE_SHARE_WRITE) &&
      FlagOn(EffectiveAccess, FILE_EXECUTE | FILE_READ_DATA | FILE_WRITE_DATA |
                                  FILE_APPEND_DATA | DELETE) &&
      MmDoesFileHaveUserWritableReferences(&Fcb->SectionObjectPointers)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejecting MAXIMUM_ALLOWED reply: active writable user section FCB=%p",
        Fcb);
    return STATUS_SHARING_VIOLATION;
  }

  // Reject newly granted write/append access against an active SEC_IMAGE
  // mapping (serialized with DokanFilterCallbackAcquireForCreateSection via
  // DokanFCBLockRW). Keep this unconditional (do not skip on
  // DOKAN_CREATE_REPLY_DIRECTORY or FILE_DIRECTORY_FILE) as defense-in-depth
  // behind DokanValidateCreateReplyDirectory: real directories always have
  // ImageSectionObject == NULL. Do not call FsRtlOplockBreakH on the pull
  // thread.
  if (FlagOn(EffectiveAccess, FILE_WRITE_DATA | FILE_APPEND_DATA) &&
      Fcb->SectionObjectPointers.ImageSectionObject != NULL &&
      !MmFlushImageSection(&Fcb->SectionObjectPointers, MmFlushForWrite)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejecting MAXIMUM_ALLOWED write reply: active image section FCB=%p",
        Fcb);
    return STATUS_SHARING_VIOLATION;
  }

  if (Fcb->ShareAccess.OpenCount == 0) {
    IoSetShareAccess(EffectiveAccess, shareAccess, fileObject,
                     &Fcb->ShareAccess);
    Ccb->ShareAccessAdded = TRUE;
    return STATUS_SUCCESS;
  }

  const NTSTATUS shareStatus =
      IoCheckShareAccess(EffectiveAccess, shareAccess, fileObject,
                         &Fcb->ShareAccess, /*Update=*/TRUE);
  if (NT_SUCCESS(shareStatus)) {
    Ccb->ShareAccessAdded = TRUE;
  } else {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejecting MAXIMUM_ALLOWED reply: share access conflict 0x%08x FCB=%p",
        shareStatus, Fcb);
  }
  return shareStatus;
}

// Validates Operation.Create.GrantedAccess on an NT_SUCCESS create reply,
// verifies SeSecurityPrivilege for newly granted ACCESS_SYSTEM_SECURITY,
// reconciles Fcb->ShareAccess, and updates AccessState only after every check
// succeeds. Must run at PASSIVE_LEVEL with DokanFCBLockRW(Fcb) held
// exclusively. Keep in sync with DokanCreateReplyCannotFailAccess
// (sys/event.c).
static NTSTATUS DokanValidateAndApplyCreateReplyAccess(
    __in PREQUEST_CONTEXT RequestContext,
    __in const EVENT_INFORMATION *EventInfo, __inout PDokanFCB Fcb,
    __inout PDokanCCB Ccb) {
  PIO_SECURITY_CONTEXT secCtx =
      RequestContext->IrpSp->Parameters.Create.SecurityContext;
  if (secCtx == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  PACCESS_STATE accessState = secCtx->AccessState;
  const BOOLEAN hasGrantedAccess = BooleanFlagOn(
      EventInfo->Operation.Create.Flags, DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS);
  const ACCESS_MASK granted = EventInfo->Operation.Create.GrantedAccess;
  ACCESS_MASK remaining = (accessState != NULL)
                              ? accessState->RemainingDesiredAccess
                              : secCtx->DesiredAccess;
  const ACCESS_MASK prev =
      (accessState != NULL) ? accessState->PreviouslyGrantedAccess : 0u;

  if ((remaining & DOKAN_CORE_GENERIC_ACCESS_MASK) != 0u) {
    RtlMapGenericMask(&remaining, IoGetFileObjectGenericMapping());
  }

  // Require DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS whenever remaining includes
  // MAXIMUM_ALLOWED (#1424); omitting it fails with STATUS_INVALID_PARAMETER
  // and triggers DOKAN_IRP_ORPHAN_CREATE retirement.
  const NTSTATUS validateStatus =
      (NTSTATUS)DokanCoreValidateCreateGrantedAccess(
          hasGrantedAccess != FALSE, (uint32_t)granted, (uint32_t)remaining,
          (uint32_t)prev, /*require_on_max_allowed=*/true);
  if (!NT_SUCCESS(validateStatus)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejected create GrantedAccess=0x%08lx (has=%u remaining=0x%08lx "
        "prev=0x%08lx): 0x%08x",
        granted, hasGrantedAccess, remaining, prev, validateStatus);
    return validateStatus;
  }
  if (!hasGrantedAccess) {
    return STATUS_SUCCESS;
  }
  if (accessState == NULL) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejected DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS with NULL AccessState");
    return STATUS_INVALID_PARAMETER;
  }
  if (FlagOn(granted, ACCESS_SYSTEM_SECURITY) &&
      !FlagOn(prev, ACCESS_SYSTEM_SECURITY) &&
      !DokanHasCreateSecurityPrivilege(RequestContext, accessState)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Rejected newly granted ACCESS_SYSTEM_SECURITY without "
                       "SeSecurityPrivilege");
    return STATUS_PRIVILEGE_NOT_HELD;
  }

  const NTSTATUS shareStatus =
      DokanReconcileCreateShareAccess(RequestContext, Fcb, Ccb, prev | granted);
  if (!NT_SUCCESS(shareStatus)) {
    return shareStatus;
  }

  // Leave AccessState untouched on any earlier failure; update it only once
  // reply, privilege, and share-access checks have all succeeded.
  accessState->PreviouslyGrantedAccess |= granted;
  accessState->RemainingDesiredAccess = 0;
  return STATUS_SUCCESS;
}

// Publishes validated DOKAN_CREATE_REPLY_HAS_SIZES values for a
// non-destructive, non-directory IRP_MJ_CREATE completion when Fcb->SizeEpoch
// has not advanced since dispatch. Leaves ValidDataLength at MAXLONGLONG and
// clamps AllocationSize >= EndOfFile in the FCB header only. Marked
// DECLSPEC_NOINLINE so its SizeLock acquisition can never be inlined into
// pageable DokanDispatchCreate.
static DECLSPEC_NOINLINE VOID DokanPublishCreateReplySizes(
    __in PREQUEST_CONTEXT RequestContext, __inout PDokanFCB Fcb,
    __in LONG64 EndOfFile, __in LONG64 AllocationSize) {
  NT_ASSERT(EndOfFile >= 0 && AllocationSize >= 0);
  const LONG64 clampedAlloc =
      (AllocationSize < EndOfFile) ? EndOfFile : AllocationSize;
  const LONG64 dispatchEpoch = RequestContext->QuerySizeEpoch;
  FSRTL_ADVANCED_FCB_HEADER *header = &Fcb->AdvancedFCBHeader;
  BOOLEAN published = FALSE;
  LONG64 currentEpoch = 0;
  KIRQL oldIrql;
  KeAcquireSpinLock(&Fcb->SizeLock, &oldIrql);
  currentEpoch = Fcb->SizeEpoch;
  if (currentEpoch == dispatchEpoch) {
    const BOOLEAN changed =
        (BOOLEAN)(header->FileSize.QuadPart != EndOfFile ||
                  header->AllocationSize.QuadPart != clampedAlloc);
    if (changed) {
      InterlockedExchange64(&header->FileSize.QuadPart, EndOfFile);
      InterlockedExchange64(&header->AllocationSize.QuadPart, clampedAlloc);
      // Keep in sync with DokanCreateReplyHasSizeChange /
      // DokanClassifyCreateSizeEffect (sys/event.c).
      DokanBumpFcbSizeEpochLocked(Fcb);
    }
    published = TRUE;
  }
  KeReleaseSpinLock(&Fcb->SizeLock, oldIrql);

  if (published) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Create reply sizes EndOfFile=%lld AllocationSize=%lld "
                       "(clamped=%lld)",
                       EndOfFile, AllocationSize, clampedAlloc);
  } else {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Skipping stale create reply sizes (dispatchEpoch=%lld "
                       "currentEpoch=%lld)",
                       dispatchEpoch, currentEpoch);
  }
}

// Reconciles cached FCB sizes and emits directory change notifications for a
// successful IRP_MJ_CREATE completion while holding DokanFCBLockRW(Fcb)
// exclusively on the user-mode pull thread. Marked DECLSPEC_NOINLINE so its
// SizeLock acquisition can never be inlined into pageable DokanDispatchCreate
// via the error-path DokanCompleteCreate call in this translation unit.
static DECLSPEC_NOINLINE VOID DokanHandleCreateCompletionMetadataAndNotify(
    __in PREQUEST_CONTEXT RequestContext,
    __in const EVENT_INFORMATION *EventInfo, __in PDokanFCB Fcb,
    __in PDokanCCB Ccb, __in ULONG OrigDisposition,
    __in BOOLEAN OpenTargetDirectory) {
  if (OpenTargetDirectory) {
    return;
  }

  const ULONG_PTR createInfo = RequestContext->Irp->IoStatus.Information;
  if (DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY)) {
    if (createInfo == FILE_CREATED) {
      DokanNotifyReportChange(RequestContext, Fcb, FILE_NOTIFY_CHANGE_DIR_NAME,
                              FILE_ACTION_ADDED);
    }
    return;
  }

  const BOOLEAN hasSizes = BooleanFlagOn(EventInfo->Operation.Create.Flags,
                                         DOKAN_CREATE_REPLY_HAS_SIZES);
  const LONG64 reportedEof = EventInfo->Operation.Create.EndOfFile.QuadPart;
  const LONG64 reportedAlloc =
      EventInfo->Operation.Create.AllocationSize.QuadPart;
  NT_ASSERT(!hasSizes || (reportedEof >= 0 && reportedAlloc >= 0));

  const BOOLEAN isOverwritten =
      (BOOLEAN)((OrigDisposition == FILE_OVERWRITE ||
                 OrigDisposition == FILE_OVERWRITE_IF) &&
                createInfo == FILE_OVERWRITTEN);
  const BOOLEAN isSuperseded = (BOOLEAN)(OrigDisposition == FILE_SUPERSEDE &&
                                         createInfo == FILE_SUPERSEDED);
  if (!isOverwritten && !isSuperseded) {
    if (hasSizes) {
      DokanPublishCreateReplySizes(RequestContext, Fcb, reportedEof,
                                   reportedAlloc);
    }
    if (createInfo == FILE_CREATED) {
      DokanNotifyReportChange(RequestContext, Fcb, FILE_NOTIFY_CHANGE_FILE_NAME,
                              FILE_ACTION_ADDED);
    }
    return;
  }

  // Reconcile cached FileSize after user-mode truncation, starting from the
  // reported EndOfFile when DOKAN_CREATE_REPLY_HAS_SIZES is set (else 0) and
  // preserving any higher EOF recorded by a concurrent non-paging write that
  // completed while this destructive create was in flight. Cap any other
  // still-pending destructive CCBs and non-paging resize IRPs on Fcb to
  // reconciledFileSize so an older late completion cannot resurrect an earlier
  // write superseded by this truncation. Keeping the per-create concurrent
  // write max avoids clobbering a post-truncate write (conservative if user
  // mode ran an overlapping write before truncating) without blocking
  // overlapped WriteFile IRPs on an uncancellable wait. Keep ValidDataLength
  // at MAXLONGLONG (writes never advance VDL); when HAS_SIZES is set, update
  // AllocationSize clamped >= reconciledFileSize in the FCB header only, and
  // otherwise leave AllocationSize untouched so byte-range lock oplock checks
  // stay active before a size query. Never acquire PagingIoResource or call
  // CcFlushCache here on the pull thread;
  // DokanPrepareOverwriteOrSupersedeCreate already ran checked flush/purge on
  // the create dispatch or oplock-retry thread.
  LONG64 reconciledFileSize = hasSizes ? reportedEof : 0;
  if (Ccb->PendingOverwriteCounted) {
    const LONG64 concurrentWriteEnd =
        InterlockedCompareExchange64(&Ccb->OverwriteConcurrentWriteEnd, 0, 0);
    if (concurrentWriteEnd > reconciledFileSize) {
      reconciledFileSize = concurrentWriteEnd;
    }
  }
  LONG otherPendingThreshold = Ccb->PendingOverwriteCounted ? 1 : 0;
  if (ReadAcquire(&Fcb->PendingOverwriteCount) > otherPendingThreshold) {
    DokanCapPendingOverwriteWriteEnds(Fcb, Ccb, /*CompletingTruncate=*/NULL,
                                      reconciledFileSize);
  }
  // Bump SizeEpoch unconditionally on overwrite/supersede completion (even if
  // reconciledFileSize matches a stale cached FileSize) so a delayed
  // pre-overwrite query reply cannot resurrect the old size. Keep in sync with
  // DokanClassifyCreateSizeEffect / DokanClassifySizeEpochEffect (sys/event.c).
  KIRQL oldIrql;
  KeAcquireSpinLock(&Fcb->SizeLock, &oldIrql);
  InterlockedExchange64(&Fcb->AdvancedFCBHeader.FileSize.QuadPart,
                        reconciledFileSize);
  if (hasSizes) {
    const LONG64 clampedAlloc = (reportedAlloc < reconciledFileSize)
                                    ? reconciledFileSize
                                    : reportedAlloc;
    InterlockedExchange64(&Fcb->AdvancedFCBHeader.AllocationSize.QuadPart,
                          clampedAlloc);
  }
  DokanBumpFcbSizeEpochLocked(Fcb);
  KeReleaseSpinLock(&Fcb->SizeLock, oldIrql);
  DokanNotifyReportChange(RequestContext, Fcb,
                          FILE_NOTIFY_CHANGE_SIZE |
                              FILE_NOTIFY_CHANGE_LAST_WRITE |
                              FILE_NOTIFY_CHANGE_ATTRIBUTES,
                          FILE_ACTION_MODIFIED);
}

// Finalizes FCB/CCB state for a successful IRP_MJ_CREATE completion while
// holding DokanFCBLockRW(Fcb) exclusively.
static VOID DokanFinalizeSuccessfulCreate(
    __in PREQUEST_CONTEXT RequestContext, __in PEVENT_INFORMATION EventInfo,
    __in PDokanFCB Fcb, __in PDokanCCB Ccb, __in ULONG Options,
    __in ULONG OrigDisposition, __in BOOLEAN OpenTargetDirectory) {
  if ((Options & FILE_DIRECTORY_FILE) ||
      (EventInfo->Operation.Create.Flags & DOKAN_CREATE_REPLY_DIRECTORY)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "%s %p",
                       (Options & FILE_DIRECTORY_FILE)
                           ? "FILE_DIRECTORY_FILE"
                           : "DOKAN_CREATE_REPLY_DIRECTORY",
                       Fcb);
    DokanFCBFlagsSetBit(Fcb, DOKAN_FILE_DIRECTORY);
  }

  DokanCCBFlagsSetBit(Ccb, DOKAN_FILE_OPENED);
  Fcb->EverOpened = TRUE;

  // On Windows 8 and above, you can mark the file for delete-on-close at
  // create time, which is acted on during cleanup. Suppress delete-on-close
  // for SL_OPEN_TARGET_DIRECTORY (parent open) and for volume-root opens
  // (matching NTFS, where opening `\` or its `$INDEX_ALLOCATION` aliases with
  // FILE_DELETE_ON_CLOSE succeeds without poisoning the root FCB with
  // DOKAN_FCB_STATE_DELETE_PENDING).
  BOOLEAN isVolumeRoot = (BOOLEAN)DokanCoreIsVolumeRootPath(
      (const uint16_t *)Fcb->FileName.Buffer, Fcb->FileName.Length);
  if (DokanCoreShouldMarkDeleteOnClose(Options, OpenTargetDirectory != FALSE,
                                       isVolumeRoot != FALSE)) {
    DokanCCBFlagsSetBit(Ccb, DOKAN_DELETE_ON_CLOSE);
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "FILE_DELETE_ON_CLOSE is set so remember for delete in cleanup");
  }

  InterlockedIncrement(&Fcb->UncleanCount);
  ASSERT(Ccb->PendingCreateCounted);
  DokanReleasePendingCreateIfCounted(Ccb);
  DokanHandleCreateCompletionMetadataAndNotify(RequestContext, EventInfo, Fcb,
                                               Ccb, OrigDisposition,
                                               OpenTargetDirectory);
  DokanReleasePendingOverwriteIfCounted(Ccb);
  Ccb->AtomicOplockRequestPending = FALSE;
  if (Ccb->OplockBreakInProgress) {
    Ccb->OplockBreakInProgress = FALSE;
    RequestContext->Irp->IoStatus.Status = STATUS_OPLOCK_BREAK_IN_PROGRESS;
  }
}

// Validates DOKAN_CREATE_REPLY_DIRECTORY on a STATUS_SUCCESS IRP_MJ_CREATE
// reply against the live FCB state and request options. Must run at
// PASSIVE_LEVEL with DokanFCBLockRW(Fcb) held exclusively, before
// DokanValidateAndApplyCreateReplyAccess (so AccessState and any standby
// ImageSectionObject stay untouched on rejection) and before
// DokanFinalizeSuccessfulCreate increments Fcb->UncleanCount.
//
// Matches destKnownFile in sys/fileinfo.c and intentionally ignores sticky
// Fcb->EverOpened and Fcb->OpenCount > 1: GC-window resurrection clears
// DOKAN_FILE_DIRECTORY via DokanResetFcbOpenLifetimeFlags while keeping
// EverOpened, and concurrent in-flight first creates of a directory increment
// OpenCount in DokanGetFCB before UncleanCount is incremented on completion.
// Keep in sync with DokanClassifyCreateSizeEffect (sys/event.c).
static BOOLEAN DokanValidateCreateReplyDirectory(
    __in PREQUEST_CONTEXT RequestContext,
    __in const EVENT_INFORMATION *EventInfo, __in const DokanFCB *Fcb,
    __in ULONG Options, __in ULONG EffectiveDisposition,
    __in BOOLEAN OpenTargetDirectory) {
  const BOOLEAN fcbIsDir =
      (BOOLEAN)(DokanFCBFlagsIsSet(Fcb, DOKAN_FILE_DIRECTORY) != 0);
  const BOOLEAN knownFile =
      (BOOLEAN)(!fcbIsDir &&
                (Fcb->UncleanCount > 0 ||
                 Fcb->SectionObjectPointers.DataSectionObject != NULL ||
                 Fcb->SectionObjectPointers.ImageSectionObject != NULL));
  const BOOLEAN replyIsDir = BooleanFlagOn(EventInfo->Operation.Create.Flags,
                                           DOKAN_CREATE_REPLY_DIRECTORY);
  if (DokanCoreValidateCreateReplyDirectory(
          (uint32_t)Options, (uint32_t)EffectiveDisposition,
          OpenTargetDirectory != FALSE, fcbIsDir != FALSE, knownFile != FALSE,
          replyIsDir != FALSE)) {
    return TRUE;
  }
  DOKAN_LOG_FINE_IRP(
      RequestContext,
      "Rejecting create reply directory mismatch FCB=%p fcbIsDir=%u "
      "knownFile=%u replyIsDir=%u openTargetDir=%u effDisp=%lu Options=0x%08lx",
      Fcb, fcbIsDir, knownFile, replyIsDir, OpenTargetDirectory,
      EffectiveDisposition, Options);
  return FALSE;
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
  ULONG origDisposition = (options >> 24) & 0x000000ff;
  BOOLEAN isReadOnly =
      (BOOLEAN)(IS_DEVICE_READ_ONLY(RequestContext->IrpSp->DeviceObject) != 0);
  BOOLEAN openTargetDirectory =
      BooleanFlagOn(RequestContext->IrpSp->Flags, SL_OPEN_TARGET_DIRECTORY);

  // Normalize user-mode create replies: translate STATUS_OBJECT_NAME_NOT_FOUND
  // to STATUS_MEDIA_WRITE_PROTECTED only when FILE_OPEN_IF was downgraded to
  // FILE_OPEN on a read-only mount (preserving non-missing errors such as
  // STATUS_NOT_A_DIRECTORY or STATUS_OBJECT_PATH_NOT_FOUND), reject any
  // non-zero NT_SUCCESS reply code so STATUS_PENDING/STATUS_REPARSE cannot
  // bypass failure cleanup or leak Vcb->OpenFileCount, validate
  // Operation.Create.Information against the effective disposition and
  // SL_OPEN_TARGET_DIRECTORY on STATUS_SUCCESS, and clamp !NT_SUCCESS
  // Information to FILE_EXISTS (collision only), FILE_DOES_NOT_EXIST, or 0.
  uint32_t normalizedStatus = (uint32_t)EventInfo->Status;
  uint64_t normalizedInfo = (uint64_t)EventInfo->Operation.Create.Information;
  DokanCoreNormalizeCreateReply(
      (uint32_t)EventInfo->Status,
      (uint64_t)EventInfo->Operation.Create.Information, isReadOnly != FALSE,
      origDisposition, openTargetDirectory != FALSE, &normalizedStatus,
      &normalizedInfo);
  if (EventInfo->Status == STATUS_SUCCESS &&
      normalizedStatus != DOKAN_CORE_STATUS_SUCCESS) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Rejecting invalid create reply Information=0x%08lx "
                       "(disposition=%lu openTargetDir=%u readOnly=%u)",
                       EventInfo->Operation.Create.Information, origDisposition,
                       openTargetDirectory, isReadOnly);
  }
  RequestContext->Irp->IoStatus.Status = (NTSTATUS)normalizedStatus;
  RequestContext->Irp->IoStatus.Information = (ULONG_PTR)normalizedInfo;

  if (!DokanCoreValidateCreateReplyFlags(
          (uint32_t)EventInfo->Operation.Create.Flags,
          (uint32_t)EventInfo->Operation.Create.Reserved0,
          NT_SUCCESS(RequestContext->Irp->IoStatus.Status) != FALSE,
          (int64_t)EventInfo->Operation.Create.EndOfFile.QuadPart,
          (int64_t)EventInfo->Operation.Create.AllocationSize.QuadPart)) {
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejecting invalid create reply Flags=0x%08lx Reserved0=0x%08lx "
        "EndOfFile=%lld AllocationSize=%lld",
        EventInfo->Operation.Create.Flags,
        EventInfo->Operation.Create.Reserved0,
        EventInfo->Operation.Create.EndOfFile.QuadPart,
        EventInfo->Operation.Create.AllocationSize.QuadPart);
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    RequestContext->Irp->IoStatus.Information = 0;
  }

  if (NT_SUCCESS(RequestContext->Irp->IoStatus.Status) && ccb->SdAssignFailed &&
      RequestContext->Irp->IoStatus.Information == FILE_CREATED) {
    ASSERT(!NT_SUCCESS(ccb->SdAssignStatus));
    DOKAN_LOG_FINE_IRP(
        RequestContext,
        "Rejecting FILE_CREATED reply after SeAssignSecurity failure: 0x%08x",
        ccb->SdAssignStatus);
    RequestContext->Irp->IoStatus.Status = ccb->SdAssignStatus;
    RequestContext->Irp->IoStatus.Information = 0;
  }

  const ULONG effectiveDisposition =
      (DokanCoreEffectiveCreateOptions(isReadOnly != FALSE, (uint32_t)options,
                                       openTargetDirectory != FALSE) >>
       24u) &
      0xFFu;
  if (RequestContext->Irp->IoStatus.Status == STATUS_SUCCESS &&
      !DokanValidateCreateReplyDirectory(RequestContext, EventInfo, fcb,
                                         options, effectiveDisposition,
                                         openTargetDirectory)) {
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    RequestContext->Irp->IoStatus.Information = 0;
  }

  if (NT_SUCCESS(RequestContext->Irp->IoStatus.Status)) {
    const NTSTATUS accessStatus = DokanValidateAndApplyCreateReplyAccess(
        RequestContext, EventInfo, fcb, ccb);
    if (!NT_SUCCESS(accessStatus)) {
      RequestContext->Irp->IoStatus.Status = accessStatus;
      RequestContext->Irp->IoStatus.Information = 0;
    }
  }

  if (NT_SUCCESS(RequestContext->Irp->IoStatus.Status)) {
    DokanFinalizeSuccessfulCreate(RequestContext, EventInfo, fcb, ccb, options,
                                  origDisposition, openTargetDirectory);
  } else {
    ccb->OplockBreakInProgress = FALSE;
    DokanReleasePendingOverwriteIfCounted(ccb);
    DokanReleaseAttributeOnlyIfCounted(ccb);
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
