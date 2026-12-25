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
#include "util/irp_buffer_helper.h"

#if DOKAN_ENABLE_OPTIONAL_FSCTLS

// Group attribute flags are declared in user-mode winnt.h rather than
// kernel-mode ntifs.h/wdm.h.
#ifndef SE_GROUP_MANDATORY
#define SE_GROUP_MANDATORY 0x00000001UL
#endif
#ifndef SE_GROUP_ENABLED
#define SE_GROUP_ENABLED 0x00000004UL
#endif
#ifndef SE_GROUP_OWNER
#define SE_GROUP_OWNER 0x00000008UL
#endif
#ifndef SE_GROUP_USE_FOR_DENY_ONLY
#define SE_GROUP_USE_FOR_DENY_ONLY 0x00000010UL
#endif
#ifndef SE_GROUP_INTEGRITY
#define SE_GROUP_INTEGRITY 0x00000020UL
#endif

// Access masks exported on duplicated requestor token handles. Both tiers
// exclude TOKEN_ADJUST_*, TOKEN_ASSIGN_PRIMARY, WRITE_DAC, WRITE_OWNER, DELETE,
// ACCESS_SYSTEM_SECURITY, and SYNCHRONIZE.
#define DOKAN_REQUESTOR_TOKEN_RESTRICTED_ACCESS \
  (TOKEN_QUERY | TOKEN_QUERY_SOURCE)
#define DOKAN_REQUESTOR_TOKEN_ALLOWED_ACCESS                                \
  (TOKEN_QUERY | TOKEN_QUERY_SOURCE | TOKEN_IMPERSONATE | TOKEN_DUPLICATE | \
   READ_CONTROL)

// Room for an ACL header plus at most two ACCESS_ALLOWED_ACE entries (caller
// primary TokenOwner and requestor TokenUser).
#define DOKAN_TOKEN_DACL_MAX_SIZE \
  (sizeof(ACL) +                  \
   2U * (FIELD_OFFSET(ACCESS_ALLOWED_ACE, SidStart) + SECURITY_MAX_SID_SIZE))

typedef union _DOKAN_TOKEN_USER_STORAGE {
  TOKEN_USER User;
  UCHAR Buffer[TOKEN_USER_MAX_SIZE];
} DOKAN_TOKEN_USER_STORAGE;

typedef union _DOKAN_TOKEN_OWNER_STORAGE {
  TOKEN_OWNER Owner;
  UCHAR Buffer[TOKEN_OWNER_MAX_SIZE];
} DOKAN_TOKEN_OWNER_STORAGE;

typedef union _DOKAN_TOKEN_DACL_STORAGE {
  ACL Acl;
  ULONG Align[(DOKAN_TOKEN_DACL_MAX_SIZE + sizeof(ULONG) - 1U) / sizeof(ULONG)];
} DOKAN_TOKEN_DACL_STORAGE;

typedef enum _DOKAN_CALLER_TOKEN_DECISION {
  DokanCallerDenyImpersonate = 0,
  DokanCallerAllowImpersonate,
  DokanCallerCheckSameUser,
} DOKAN_CALLER_TOKEN_DECISION;

typedef struct _DOKAN_CALLER_TOKENS {
  SECURITY_SUBJECT_CONTEXT Subject;
  BOOLEAN HasSubject;
  HANDLE PrimaryHandle;
  HANDLE ClientHandle;
} DOKAN_CALLER_TOKENS, *PDOKAN_CALLER_TOKENS;

// Re-inserts IrpEntry in ascending SerialNumber order (matching
// RegisterPendingIrpMain) so DokanCompleteIrp's single-pass sorted-batch scan
// never skips newer IRPs. Signed difference handles 32-bit wraparound while
// fewer than 2^31 IRPs are pending concurrently. Caller holds
// Dcb->PendingIrp.ListLock.
static VOID InsertPendingIrpSorted(__in PDokanDCB Dcb,
                                   __in PIRP_ENTRY IrpEntry) {
  PLIST_ENTRY listHead = &Dcb->PendingIrp.ListHead;
  PLIST_ENTRY insertAfter = listHead->Blink;
  while (insertAfter != listHead) {
    PIRP_ENTRY existing = CONTAINING_RECORD(insertAfter, IRP_ENTRY, ListEntry);
    if ((LONG)(existing->SerialNumber - IrpEntry->SerialNumber) <= 0) {
      break;
    }
    insertAfter = insertAfter->Blink;
  }
  InsertHeadList(insertAfter, &IrpEntry->ListEntry);
  if (Dcb->PendingIrp.EventEnabled) {
    KeSetEvent(&Dcb->PendingIrp.NotEmpty, 0, FALSE);
  }
}

// Finds the matching pending IRP_MJ_CREATE and detaches it briefly with its
// cancel routine cleared so the caller can inspect paged-pool ACCESS_STATE and
// token objects at PASSIVE_LEVEL. Caller holds Dcb->PendingIrp.ListLock.
static PIRP_ENTRY ClaimPendingCreateIrpLocked(
    __in PDokanDCB Dcb, __in ULONG SerialNumber, __out PIRP *PendingIrp,
    __out PIO_STACK_LOCATION *PendingIrpSp) {
  *PendingIrp = NULL;
  *PendingIrpSp = NULL;
  PLIST_ENTRY listHead = &Dcb->PendingIrp.ListHead;
  for (PLIST_ENTRY thisEntry = listHead->Flink; thisEntry != listHead;
       thisEntry = thisEntry->Flink) {
    PIRP_ENTRY irpEntry = CONTAINING_RECORD(thisEntry, IRP_ENTRY, ListEntry);
    if (irpEntry->SerialNumber != SerialNumber) {
      continue;
    }
    PIRP candidateIrp = irpEntry->RequestContext.Irp;
    if (candidateIrp == NULL) {
      break;
    }
    PIO_STACK_LOCATION candidateIrpSp =
        IoGetCurrentIrpStackLocation(candidateIrp);
    if (candidateIrpSp->MajorFunction == IRP_MJ_CREATE &&
        IoSetCancelRoutine(candidateIrp, NULL) != NULL) {
      RemoveEntryList(&irpEntry->ListEntry);
      InitializeListHead(&irpEntry->ListEntry);
      if (IsListEmpty(listHead)) {
        KeClearEvent(&Dcb->PendingIrp.NotEmpty);
      }
      *PendingIrp = candidateIrp;
      *PendingIrpSp = candidateIrpSp;
      return irpEntry;
    }
    break;
  }
  return NULL;
}

// Returns a temporarily detached pending IRP_MJ_CREATE entry back to
// PendingIrp with DokanCreateIrpCancelRoutine re-armed, or hands it off to
// DokanQueueAsyncCancelPendingIrp if unmount or cancellation raced while it was
// detached. Caller holds no spinlock and runs at PASSIVE_LEVEL.
static VOID ReleaseClaimedCreateIrpEntry(__in PDokanDCB Dcb, __in PDokanVCB Vcb,
                                         __in PIRP_ENTRY IrpEntry,
                                         __in PIRP PendingIrp) {
  KIRQL oldIrql = 0;
  BOOLEAN needsCancel = FALSE;
  KeAcquireSpinLock(&Dcb->PendingIrp.ListLock, &oldIrql);
  if (IsUnmountPendingVcb(Vcb)) {
    PendingIrp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;
    needsCancel = TRUE;
  } else {
    IoSetCancelRoutine(PendingIrp, DokanCreateIrpCancelRoutine);
    if (PendingIrp->Cancel && IoSetCancelRoutine(PendingIrp, NULL) != NULL) {
      PendingIrp->Tail.Overlay.DriverContext[DRIVER_CONTEXT_IRP_ENTRY] = NULL;
      needsCancel = TRUE;
    } else {
      // Either the IRP is still live, or DokanCreateIrpCancelRoutine already
      // fired and is waiting on ListLock with DRIVER_CONTEXT_IRP_ENTRY intact.
      InsertPendingIrpSorted(Dcb, IrpEntry);
    }
  }
  KeReleaseSpinLock(&Dcb->PendingIrp.ListLock, oldIrql);
  if (needsCancel) {
    DokanQueueAsyncCancelPendingIrp(IrpEntry, STATUS_CANCELLED);
  }
}

static NTSTATUS OpenTokenKernelHandle(_In_ PACCESS_TOKEN Token,
                                      _In_ ACCESS_MASK DesiredAccess,
                                      _Out_ PHANDLE HandleOut) {
  *HandleOut = NULL;
  HANDLE handle = NULL;
  NTSTATUS status =
      ObOpenObjectByPointer(Token, OBJ_KERNEL_HANDLE, NULL, DesiredAccess,
                            *SeTokenObjectType, KernelMode, &handle);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  if (handle == NULL) {
    return STATUS_UNSUCCESSFUL;
  }
  *HandleOut = handle;
  return STATUS_SUCCESS;
}

static BOOLEAN IsMandatoryLabelSid(_In_opt_ PSID Sid) {
  static const SID_IDENTIFIER_AUTHORITY kMandatoryLabelAuthority =
      SECURITY_MANDATORY_LABEL_AUTHORITY;
  if (Sid == NULL || !RtlValidSid(Sid)) {
    return FALSE;
  }
  // RtlIdentifierAuthoritySid is declared in ntifs.h but not exported by
  // ntoskrnl.lib; read IdentifierAuthority from the validated SID_REVISION (1)
  // header directly.
  const SID *rawSid = (const SID *)Sid;
  return RtlCompareMemory(&rawSid->IdentifierAuthority,
                          &kMandatoryLabelAuthority,
                          sizeof(kMandatoryLabelAuthority)) ==
         sizeof(kMandatoryLabelAuthority);
}

static BOOLEAN QueryTokenFixed(_In_ HANDLE TokenHandle,
                               _In_ TOKEN_INFORMATION_CLASS InfoClass,
                               _Out_writes_bytes_(BufferSize) PVOID Buffer,
                               _In_ ULONG BufferSize) {
  ULONG returnLength = 0;
  RtlZeroMemory(Buffer, BufferSize);
  NTSTATUS status = ZwQueryInformationToken(TokenHandle, InfoClass, Buffer,
                                            BufferSize, &returnLength);
  return NT_SUCCESS(status) && returnLength >= BufferSize;
}

static BOOLEAN QueryTokenIntegrityRid(_In_ HANDLE TokenHandle,
                                      _Out_ PULONG RidOut) {
  *RidOut = 0;
  union {
    TOKEN_MANDATORY_LABEL Label;
    UCHAR Buffer[TOKEN_INTEGRITY_LEVEL_MAX_SIZE];
  } labelStorage;
  ULONG returnLength = 0;
  RtlZeroMemory(&labelStorage, sizeof(labelStorage));
  NTSTATUS status =
      ZwQueryInformationToken(TokenHandle, TokenIntegrityLevel, &labelStorage,
                              sizeof(labelStorage), &returnLength);
  if (!NT_SUCCESS(status) || returnLength < sizeof(TOKEN_MANDATORY_LABEL)) {
    return FALSE;
  }
  PSID sid = labelStorage.Label.Label.Sid;
  if (!IsMandatoryLabelSid(sid)) {
    return FALSE;
  }
  PUCHAR subAuthorityCount = RtlSubAuthorityCountSid(sid);
  if (*subAuthorityCount == 0) {
    return FALSE;
  }
  *RidOut = *RtlSubAuthoritySid(sid, (ULONG)(*subAuthorityCount - 1));
  return TRUE;
}

static NTSTATUS QueryTokenUserSid(_In_ HANDLE TokenHandle,
                                  _Out_ DOKAN_TOKEN_USER_STORAGE *Storage,
                                  _Out_ PSID *SidOut,
                                  _Out_opt_ PULONG AttributesOut) {
  *SidOut = NULL;
  if (AttributesOut != NULL) {
    *AttributesOut = 0;
  }
  ULONG returnLength = 0;
  RtlZeroMemory(Storage, sizeof(*Storage));
  NTSTATUS status = ZwQueryInformationToken(TokenHandle, TokenUser, Storage,
                                            sizeof(*Storage), &returnLength);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  PSID sid = Storage->User.User.Sid;
  if (returnLength < sizeof(TOKEN_USER) || sid == NULL || !RtlValidSid(sid) ||
      RtlLengthSid(sid) > SECURITY_MAX_SID_SIZE) {
    return STATUS_INVALID_SID;
  }
  *SidOut = sid;
  if (AttributesOut != NULL) {
    *AttributesOut = Storage->User.User.Attributes;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS QueryTokenOwnerSid(_In_ HANDLE TokenHandle,
                                   _Out_ DOKAN_TOKEN_OWNER_STORAGE *Storage,
                                   _Out_ PSID *SidOut) {
  *SidOut = NULL;
  ULONG returnLength = 0;
  RtlZeroMemory(Storage, sizeof(*Storage));
  NTSTATUS status = ZwQueryInformationToken(TokenHandle, TokenOwner, Storage,
                                            sizeof(*Storage), &returnLength);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  PSID sid = Storage->Owner.Owner;
  if (returnLength < sizeof(TOKEN_OWNER) || sid == NULL || !RtlValidSid(sid) ||
      RtlLengthSid(sid) > SECURITY_MAX_SID_SIZE) {
    return STATUS_INVALID_SID;
  }
  *SidOut = sid;
  return STATUS_SUCCESS;
}

// Returns TRUE only when TokenProcessTrustLevel confirms no protected-process
// trust SID is attached (TOKEN_SID_INFORMATION matches the PSID-leading layout
// of TokenProcessTrustLevel). Any query error fails closed.
static BOOLEAN HasNoProcessTrustLevel(_In_ HANDLE TokenHandle) {
  union {
    TOKEN_SID_INFORMATION Info;
    UCHAR Buffer[sizeof(TOKEN_SID_INFORMATION) + SECURITY_MAX_SID_SIZE];
  } trustStorage;
  ULONG returnLength = 0;
  RtlZeroMemory(&trustStorage, sizeof(trustStorage));
  NTSTATUS status = ZwQueryInformationToken(TokenHandle, TokenProcessTrustLevel,
                                            &trustStorage, sizeof(trustStorage),
                                            &returnLength);
  return NT_SUCCESS(status) && returnLength >= sizeof(TOKEN_SID_INFORMATION) &&
         trustStorage.Info.Sid == NULL;
}

// Allocates at least MinStructSize bytes from PagedPool so zero-element
// ANYSIZE_ARRAY results (which report sizeof(ULONG)) stay safely typed.
static NTSTATUS QueryTokenInfoAlloc(_In_ HANDLE TokenHandle,
                                    _In_ TOKEN_INFORMATION_CLASS InfoClass,
                                    _In_ ULONG MinStructSize,
                                    _Outptr_ PVOID *BufferOut,
                                    _Out_ PULONG LengthOut) {
  *BufferOut = NULL;
  *LengthOut = 0;
  ULONG needed = 0;
  NTSTATUS status =
      ZwQueryInformationToken(TokenHandle, InfoClass, NULL, 0, &needed);
  if (status != STATUS_BUFFER_TOO_SMALL || needed < sizeof(ULONG)) {
    return NT_SUCCESS(status) ? STATUS_INFO_LENGTH_MISMATCH : status;
  }

  for (ULONG attempt = 0; attempt < 2; ++attempt) {
    ULONG allocSize = (needed > MinStructSize) ? needed : MinStructSize;
    PVOID buffer = ExAllocatePoolZero(PagedPool, allocSize, TAG);
    if (buffer == NULL) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }
    ULONG returned = 0;
    status = ZwQueryInformationToken(TokenHandle, InfoClass, buffer, allocSize,
                                     &returned);
    if (NT_SUCCESS(status) && returned >= sizeof(ULONG)) {
      *BufferOut = buffer;
      *LengthOut = returned;
      return STATUS_SUCCESS;
    }
    DokanFree(buffer);
    if (status != STATUS_BUFFER_TOO_SMALL || returned <= allocSize) {
      return NT_SUCCESS(status) ? STATUS_INFO_LENGTH_MISMATCH : status;
    }
    needed = returned;
  }
  return STATUS_BUFFER_TOO_SMALL;
}

static BOOLEAN IsSandboxedToken(_In_ PACCESS_TOKEN Token,
                                _In_ HANDLE TokenHandle) {
  if (SeTokenIsRestricted(Token) || SeTokenIsWriteRestricted(Token)) {
    return TRUE;
  }
  ULONG isAppContainer = 0;
  if (!QueryTokenFixed(TokenHandle, TokenIsAppContainer, &isAppContainer,
                       sizeof(isAppContainer)) ||
      isAppContainer != 0) {
    return TRUE;
  }
  ULONG integrityRid = 0;
  if (!QueryTokenIntegrityRid(TokenHandle, &integrityRid)) {
    return TRUE;
  }
  return integrityRid < SECURITY_MANDATORY_MEDIUM_RID;
}

static VOID ReleaseCallerTokens(_Inout_ PDOKAN_CALLER_TOKENS Caller) {
  if (Caller->ClientHandle != NULL) {
    ZwClose(Caller->ClientHandle);
    Caller->ClientHandle = NULL;
  }
  if (Caller->PrimaryHandle != NULL) {
    ZwClose(Caller->PrimaryHandle);
    Caller->PrimaryHandle = NULL;
  }
  if (Caller->HasSubject) {
    SeReleaseSubjectContext(&Caller->Subject);
    Caller->HasSubject = FALSE;
  }
}

// Captures and validates both the calling process primary token and any active
// thread impersonation token. The exported handle enters the process handle
// table, so a sandboxed primary token must be rejected even if the thread is
// impersonating an unsandboxed identity.
static NTSTATUS CaptureAndValidateCallerTokens(
    _Out_ PDOKAN_CALLER_TOKENS Caller) {
  RtlZeroMemory(Caller, sizeof(*Caller));
  SeCaptureSubjectContext(&Caller->Subject);
  Caller->HasSubject = TRUE;

  if (Caller->Subject.PrimaryToken == NULL) {
    ReleaseCallerTokens(Caller);
    return STATUS_ACCESS_DENIED;
  }
  if (Caller->Subject.ClientToken != NULL &&
      Caller->Subject.ImpersonationLevel < SecurityImpersonation) {
    ReleaseCallerTokens(Caller);
    return STATUS_ACCESS_DENIED;
  }

  NTSTATUS status = OpenTokenKernelHandle(Caller->Subject.PrimaryToken,
                                          TOKEN_QUERY, &Caller->PrimaryHandle);
  if (!NT_SUCCESS(status) ||
      IsSandboxedToken(Caller->Subject.PrimaryToken, Caller->PrimaryHandle)) {
    ReleaseCallerTokens(Caller);
    return STATUS_ACCESS_DENIED;
  }

  if (Caller->Subject.ClientToken != NULL) {
    status = OpenTokenKernelHandle(Caller->Subject.ClientToken, TOKEN_QUERY,
                                   &Caller->ClientHandle);
    if (!NT_SUCCESS(status) ||
        IsSandboxedToken(Caller->Subject.ClientToken, Caller->ClientHandle)) {
      ReleaseCallerTokens(Caller);
      return STATUS_ACCESS_DENIED;
    }
  }
  return STATUS_SUCCESS;
}

static BOOLEAN HasImpersonatePrivilege(
    _Inout_ PSECURITY_SUBJECT_CONTEXT SubjectContext) {
  PRIVILEGE_SET privilegeSet;
  RtlZeroMemory(&privilegeSet, sizeof(privilegeSet));
  privilegeSet.PrivilegeCount = 1;
  privilegeSet.Control = PRIVILEGE_SET_ALL_NECESSARY;
  privilegeSet.Privilege[0].Luid =
      RtlConvertLongToLuid(SE_IMPERSONATE_PRIVILEGE);
  privilegeSet.Privilege[0].Attributes = 0;

  SeLockSubjectContext(SubjectContext);
  BOOLEAN held = SePrivilegeCheck(&privilegeSet, SubjectContext, UserMode);
  SeUnlockSubjectContext(SubjectContext);
  return held;
}

static BOOLEAN HasPrimaryImpersonatePrivilege(
    _In_ PEPROCESS Process, _In_ PACCESS_TOKEN ExpectedPrimaryToken) {
  SECURITY_SUBJECT_CONTEXT primarySubject;
  SeCaptureSubjectContextEx(NULL, Process, &primarySubject);
  BOOLEAN held = FALSE;
  if (primarySubject.PrimaryToken == ExpectedPrimaryToken &&
      primarySubject.ClientToken == NULL) {
    held = HasImpersonatePrivilege(&primarySubject);
  }
  SeReleaseSubjectContext(&primarySubject);
  return held;
}

static BOOLEAN HasSameLogonSession(_In_ PACCESS_TOKEN CallerToken,
                                   _In_ PACCESS_TOKEN ReqToken) {
  LUID callerAuthId = {0, 0};
  LUID reqAuthId = {0, 0};
  return NT_SUCCESS(SeQueryAuthenticationIdToken(CallerToken, &callerAuthId)) &&
         NT_SUCCESS(SeQueryAuthenticationIdToken(ReqToken, &reqAuthId)) &&
         RtlEqualLuid(&callerAuthId, &reqAuthId);
}

static BOOLEAN HasSameUserAndLogonSession(_In_ PACCESS_TOKEN CallerToken,
                                          _In_ HANDLE CallerHandle,
                                          _In_ PACCESS_TOKEN ReqToken,
                                          _In_ HANDLE ReqHandle) {
  if (!HasSameLogonSession(CallerToken, ReqToken)) {
    return FALSE;
  }

  DOKAN_TOKEN_USER_STORAGE callerUserStorage;
  DOKAN_TOKEN_USER_STORAGE reqUserStorage;
  PSID callerSid = NULL;
  PSID reqSid = NULL;
  ULONG callerAttrs = 0;
  ULONG reqAttrs = 0;
  if (!NT_SUCCESS(QueryTokenUserSid(CallerHandle, &callerUserStorage,
                                    &callerSid, &callerAttrs)) ||
      !NT_SUCCESS(
          QueryTokenUserSid(ReqHandle, &reqUserStorage, &reqSid, &reqAttrs))) {
    return FALSE;
  }
  if (!RtlEqualSid(callerSid, reqSid)) {
    return FALSE;
  }
  if ((callerAttrs & SE_GROUP_USE_FOR_DENY_ONLY) != 0 &&
      (reqAttrs & SE_GROUP_USE_FOR_DENY_ONLY) == 0) {
    return FALSE;
  }
  return TRUE;
}

static BOOLEAN IsTokenFlagNotGained(_In_ HANDLE CallerHandle,
                                    _In_ HANDLE ReqHandle,
                                    _In_ TOKEN_INFORMATION_CLASS InfoClass) {
  ULONG callerValue = 0;
  ULONG reqValue = 0;
  if (!QueryTokenFixed(CallerHandle, InfoClass, &callerValue,
                       sizeof(callerValue)) ||
      !QueryTokenFixed(ReqHandle, InfoClass, &reqValue, sizeof(reqValue))) {
    return FALSE;
  }
  return reqValue == 0 || callerValue != 0;
}

static BOOLEAN HasNoHigherScalarAttributes(_In_ PACCESS_TOKEN CallerToken,
                                           _In_ HANDLE CallerHandle,
                                           _In_ PACCESS_TOKEN ReqToken,
                                           _In_ HANDLE ReqHandle) {
  if (SeTokenIsAdmin(ReqToken) && !SeTokenIsAdmin(CallerToken)) {
    return FALSE;
  }

  ULONG callerSession = 0;
  ULONG reqSession = 0;
  if (!QueryTokenFixed(CallerHandle, TokenSessionId, &callerSession,
                       sizeof(callerSession)) ||
      !QueryTokenFixed(ReqHandle, TokenSessionId, &reqSession,
                       sizeof(reqSession)) ||
      callerSession != reqSession) {
    return FALSE;
  }

  ULONG callerIl = 0;
  ULONG reqIl = 0;
  if (!QueryTokenIntegrityRid(CallerHandle, &callerIl) ||
      !QueryTokenIntegrityRid(ReqHandle, &reqIl) || callerIl < reqIl) {
    return FALSE;
  }

  TOKEN_MANDATORY_POLICY callerPolicy = {0};
  TOKEN_MANDATORY_POLICY reqPolicy = {0};
  if (!QueryTokenFixed(CallerHandle, TokenMandatoryPolicy, &callerPolicy,
                       sizeof(callerPolicy)) ||
      !QueryTokenFixed(ReqHandle, TokenMandatoryPolicy, &reqPolicy,
                       sizeof(reqPolicy)) ||
      (callerPolicy.Policy & ~reqPolicy.Policy) != 0) {
    return FALSE;
  }

  TOKEN_ELEVATION callerElev = {0};
  TOKEN_ELEVATION reqElev = {0};
  if (!QueryTokenFixed(CallerHandle, TokenElevation, &callerElev,
                       sizeof(callerElev)) ||
      !QueryTokenFixed(ReqHandle, TokenElevation, &reqElev, sizeof(reqElev)) ||
      (reqElev.TokenIsElevated != 0 && callerElev.TokenIsElevated == 0)) {
    return FALSE;
  }

  if (!IsTokenFlagNotGained(CallerHandle, ReqHandle, TokenUIAccess) ||
      !IsTokenFlagNotGained(CallerHandle, ReqHandle, TokenSandBoxInert)) {
    return FALSE;
  }

  ULONG reqAppContainer = 0;
  if (!QueryTokenFixed(ReqHandle, TokenIsAppContainer, &reqAppContainer,
                       sizeof(reqAppContainer)) ||
      reqAppContainer != 0) {
    return FALSE;
  }

  return HasNoProcessTrustLevel(ReqHandle);
}

static BOOLEAN IsValidPrivilegeBuffer(_In_ const TOKEN_PRIVILEGES *Privs,
                                      _In_ ULONG Length) {
  const ULONG headerSize = (ULONG)FIELD_OFFSET(TOKEN_PRIVILEGES, Privileges);
  if (Privs->PrivilegeCount == 0) {
    return TRUE;
  }
  if (Length < headerSize) {
    return FALSE;
  }
  return Privs->PrivilegeCount <=
         (Length - headerSize) / (ULONG)sizeof(LUID_AND_ATTRIBUTES);
}

static BOOLEAN HasEnabledPrivilegeLuid(_In_ const TOKEN_PRIVILEGES *Privs,
                                       _In_ const LUID *Luid) {
  for (ULONG i = 0; i < Privs->PrivilegeCount; ++i) {
    const LUID_AND_ATTRIBUTES *entry = &Privs->Privileges[i];
    if (RtlEqualLuid(&entry->Luid, Luid) &&
        (entry->Attributes & SE_PRIVILEGE_ENABLED) != 0) {
      return TRUE;
    }
  }
  return FALSE;
}

// Requires every privilege present in the effective-only requestor snapshot to
// already be enabled in the caller token.
static BOOLEAN ArePrivilegesSubset(_In_ HANDLE CallerHandle,
                                   _In_ HANDLE ReqHandle) {
  PTOKEN_PRIVILEGES callerPrivs = NULL;
  PTOKEN_PRIVILEGES reqPrivs = NULL;
  ULONG callerLen = 0;
  ULONG reqLen = 0;
  BOOLEAN ok = FALSE;

  if (!NT_SUCCESS(QueryTokenInfoAlloc(CallerHandle, TokenPrivileges,
                                      (ULONG)sizeof(TOKEN_PRIVILEGES),
                                      (PVOID *)&callerPrivs, &callerLen)) ||
      !NT_SUCCESS(QueryTokenInfoAlloc(ReqHandle, TokenPrivileges,
                                      (ULONG)sizeof(TOKEN_PRIVILEGES),
                                      (PVOID *)&reqPrivs, &reqLen))) {
    goto cleanup;
  }
  if (!IsValidPrivilegeBuffer(callerPrivs, callerLen) ||
      !IsValidPrivilegeBuffer(reqPrivs, reqLen)) {
    goto cleanup;
  }

  ok = TRUE;
  for (ULONG i = 0; i < reqPrivs->PrivilegeCount; ++i) {
    if (!HasEnabledPrivilegeLuid(callerPrivs, &reqPrivs->Privileges[i].Luid)) {
      ok = FALSE;
      break;
    }
  }

cleanup:
  if (reqPrivs != NULL) {
    DokanFree(reqPrivs);
  }
  if (callerPrivs != NULL) {
    DokanFree(callerPrivs);
  }
  return ok;
}

static BOOLEAN IsValidGroupBuffer(_In_ const TOKEN_GROUPS *Groups,
                                  _In_ ULONG Length) {
  const ULONG headerSize = (ULONG)FIELD_OFFSET(TOKEN_GROUPS, Groups);
  if (Groups->GroupCount == 0) {
    return TRUE;
  }
  if (Length < headerSize) {
    return FALSE;
  }
  return Groups->GroupCount <=
         (Length - headerSize) / (ULONG)sizeof(SID_AND_ATTRIBUTES);
}

static BOOLEAN IsIntegrityOnlyGroup(_In_ const SID_AND_ATTRIBUTES *Entry) {
  const ULONG kNonIntegrityBits =
      SE_GROUP_ENABLED | SE_GROUP_OWNER | SE_GROUP_USE_FOR_DENY_ONLY;
  return (Entry->Attributes & SE_GROUP_INTEGRITY) != 0 &&
         (Entry->Attributes & kNonIntegrityBits) == 0 &&
         IsMandatoryLabelSid(Entry->Sid);
}

static BOOLEAN HasGroupMatching(_In_ const TOKEN_GROUPS *Groups, _In_ PSID Sid,
                                _In_ ULONG RequiredAll, _In_ ULONG Forbidden) {
  for (ULONG i = 0; i < Groups->GroupCount; ++i) {
    const SID_AND_ATTRIBUTES *entry = &Groups->Groups[i];
    if (entry->Sid == NULL || !RtlValidSid(entry->Sid) ||
        !RtlEqualSid(entry->Sid, Sid)) {
      continue;
    }
    if ((entry->Attributes & RequiredAll) == RequiredAll &&
        (entry->Attributes & Forbidden) == 0) {
      return TRUE;
    }
  }
  return FALSE;
}

static BOOLEAN AreRequestorGroupsAllowed(_In_ const TOKEN_GROUPS *CallerGroups,
                                         _In_ const TOKEN_GROUPS *ReqGroups) {
  for (ULONG i = 0; i < ReqGroups->GroupCount; ++i) {
    const SID_AND_ATTRIBUTES *entry = &ReqGroups->Groups[i];
    if (entry->Sid == NULL || !RtlValidSid(entry->Sid)) {
      return FALSE;
    }
    if (IsIntegrityOnlyGroup(entry)) {
      continue;
    }
    // Extra deny-only groups only restrict the requestor further. Any other
    // group (including a disabled non-deny-only entry) must already be enabled
    // in the caller with matching SE_GROUP_OWNER capability.
    if ((entry->Attributes & SE_GROUP_USE_FOR_DENY_ONLY) != 0 &&
        (entry->Attributes & SE_GROUP_ENABLED) == 0) {
      continue;
    }
    ULONG required = SE_GROUP_ENABLED | (entry->Attributes & SE_GROUP_OWNER);
    if (!HasGroupMatching(CallerGroups, entry->Sid, required,
                          SE_GROUP_USE_FOR_DENY_ONLY)) {
      return FALSE;
    }
  }
  return TRUE;
}

static BOOLEAN AreCallerGroupsPreserved(_In_ const TOKEN_GROUPS *CallerGroups,
                                        _In_ const TOKEN_GROUPS *ReqGroups) {
  for (ULONG i = 0; i < CallerGroups->GroupCount; ++i) {
    const SID_AND_ATTRIBUTES *entry = &CallerGroups->Groups[i];
    if (entry->Sid == NULL || !RtlValidSid(entry->Sid)) {
      return FALSE;
    }
    if (IsIntegrityOnlyGroup(entry)) {
      continue;
    }
    if ((entry->Attributes & SE_GROUP_USE_FOR_DENY_ONLY) != 0) {
      if (!HasGroupMatching(ReqGroups, entry->Sid, SE_GROUP_USE_FOR_DENY_ONLY,
                            SE_GROUP_ENABLED)) {
        return FALSE;
      }
    } else if ((entry->Attributes & SE_GROUP_MANDATORY) != 0) {
      // Preserve mandatory groups (mandatory and enabled, or deny-only) so the
      // caller cannot drop or later disable a SID targeted by a DENY ACE.
      if (!HasGroupMatching(ReqGroups, entry->Sid,
                            SE_GROUP_MANDATORY | SE_GROUP_ENABLED,
                            SE_GROUP_USE_FOR_DENY_ONLY) &&
          !HasGroupMatching(ReqGroups, entry->Sid, SE_GROUP_USE_FOR_DENY_ONLY,
                            SE_GROUP_ENABLED)) {
        return FALSE;
      }
    }
  }
  return TRUE;
}

static BOOLEAN AreGroupsCompatible(_In_ HANDLE CallerHandle,
                                   _In_ HANDLE ReqHandle) {
  PTOKEN_GROUPS callerGroups = NULL;
  PTOKEN_GROUPS reqGroups = NULL;
  ULONG callerLen = 0;
  ULONG reqLen = 0;
  BOOLEAN ok = FALSE;

  if (!NT_SUCCESS(QueryTokenInfoAlloc(CallerHandle, TokenGroups,
                                      (ULONG)sizeof(TOKEN_GROUPS),
                                      (PVOID *)&callerGroups, &callerLen)) ||
      !NT_SUCCESS(QueryTokenInfoAlloc(ReqHandle, TokenGroups,
                                      (ULONG)sizeof(TOKEN_GROUPS),
                                      (PVOID *)&reqGroups, &reqLen))) {
    goto cleanup;
  }
  if (!IsValidGroupBuffer(callerGroups, callerLen) ||
      !IsValidGroupBuffer(reqGroups, reqLen)) {
    goto cleanup;
  }

  ok = AreRequestorGroupsAllowed(callerGroups, reqGroups) &&
       AreCallerGroupsPreserved(callerGroups, reqGroups);

cleanup:
  if (reqGroups != NULL) {
    DokanFree(reqGroups);
  }
  if (callerGroups != NULL) {
    DokanFree(callerGroups);
  }
  return ok;
}

static BOOLEAN IsSameUserNoMorePrivileged(_In_ PACCESS_TOKEN CallerToken,
                                          _In_ HANDLE CallerHandle,
                                          _In_ PACCESS_TOKEN ReqToken,
                                          _In_ HANDLE ReqHandle) {
  return HasSameUserAndLogonSession(CallerToken, CallerHandle, ReqToken,
                                    ReqHandle) &&
         HasNoHigherScalarAttributes(CallerToken, CallerHandle, ReqToken,
                                     ReqHandle) &&
         ArePrivilegesSubset(CallerHandle, ReqHandle) &&
         AreGroupsCompatible(CallerHandle, ReqHandle);
}

// Briefly detaches the pending IRP_MJ_CREATE to reference the requestor token
// at PASSIVE_LEVEL, then restores or cancels the entry before any Zw* call or
// pool allocation runs.
static NTSTATUS CapturePendingCreateToken(_In_ PDokanDCB Dcb,
                                          _In_ PDokanVCB Vcb,
                                          _In_ ULONG SerialNumber,
                                          _Outptr_ PACCESS_TOKEN *TokenOut) {
  *TokenOut = NULL;

  KIRQL oldIrql = 0;
  PIRP pendingIrp = NULL;
  PIO_STACK_LOCATION pendingIrpSp = NULL;
  PIRP_ENTRY claimedEntry = NULL;

  KeAcquireSpinLock(&Dcb->PendingIrp.ListLock, &oldIrql);
  if (!IsUnmountPendingVcb(Vcb)) {
    // Concurrent lookups, timeout resets, or out-of-order replies for the same
    // SerialNumber will not match this entry while detached.
    claimedEntry = ClaimPendingCreateIrpLocked(Dcb, SerialNumber, &pendingIrp,
                                               &pendingIrpSp);
  }
  KeReleaseSpinLock(&Dcb->PendingIrp.ListLock, oldIrql);

  if (claimedEntry == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PACCESS_TOKEN token = NULL;

  if (pendingIrp->Cancel) {
    status = STATUS_CANCELLED;
    goto release;
  }

  PIO_SECURITY_CONTEXT secCtx = pendingIrpSp->Parameters.Create.SecurityContext;
  if (secCtx == NULL || secCtx->AccessState == NULL) {
    goto release;
  }

  // Do not restrict on secCtx->SecurityQos: in Win32 CreateFileW,
  // FILE_FLAG_OPEN_NO_RECALL and FILE_ATTRIBUTE_UNPINNED share bit 0x00100000
  // with SECURITY_SQOS_PRESENT while SECURITY_ANONYMOUS is 0, so honoring
  // SecurityQos would reject or downgrade normal no-recall file opens. Like
  // NTFS, gate on the opener's actual thread impersonation level and the
  // caller-token policy instead.
  PSECURITY_SUBJECT_CONTEXT reqSubject =
      &secCtx->AccessState->SubjectSecurityContext;
  SeLockSubjectContext(reqSubject);
  // Reject requestors already impersonating below SecurityImpersonation so a
  // returned SecurityIdentification token always represents a valid opener
  // (relied on by DokanCaptureManageVolumePrivilege in dokan/create.c).
  if (reqSubject->ClientToken != NULL &&
      reqSubject->ImpersonationLevel < SecurityImpersonation) {
    status = STATUS_BAD_IMPERSONATION_LEVEL;
  } else {
    token = SeQuerySubjectContextToken(reqSubject);
    if (token != NULL) {
      ObReferenceObject(token);
      status = STATUS_SUCCESS;
    } else {
      status = STATUS_INVALID_PARAMETER;
    }
  }
  SeUnlockSubjectContext(reqSubject);

release:
  ReleaseClaimedCreateIrpEntry(Dcb, Vcb, claimedEntry, pendingIrp);
  if (NT_SUCCESS(status)) {
    *TokenOut = token;
  }
  return status;
}

// Builds a SYSTEM-owned security descriptor with an explicit non-NULL DACL so
// neither implicit owner WRITE_DAC nor the caller's default DACL can widen the
// duplicate token's rights via DuplicateHandle or OpenThreadToken. Passing
// CallerOwnerSid == NULL builds an empty 0-ACE DACL for the restricted tier.
static NTSTATUS BuildDuplicateTokenSd(
    _Out_ PISECURITY_DESCRIPTOR Sd, _Out_ DOKAN_TOKEN_DACL_STORAGE *DaclStorage,
    _In_opt_ PSID CallerOwnerSid, _In_opt_ PSID RequestorUserSid) {
  RtlZeroMemory(Sd, sizeof(*Sd));
  RtlZeroMemory(DaclStorage, sizeof(*DaclStorage));
  if (SeExports == NULL || SeExports->SeLocalSystemSid == NULL) {
    return STATUS_UNSUCCESSFUL;
  }

  NTSTATUS status =
      RtlCreateSecurityDescriptor(Sd, SECURITY_DESCRIPTOR_REVISION);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  status = RtlSetOwnerSecurityDescriptor(Sd, SeExports->SeLocalSystemSid,
                                         /*OwnerDefaulted=*/FALSE);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  status = RtlSetGroupSecurityDescriptor(Sd, SeExports->SeLocalSystemSid,
                                         /*GroupDefaulted=*/FALSE);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  const ULONG aceHeader = (ULONG)FIELD_OFFSET(ACCESS_ALLOWED_ACE, SidStart);
  ULONG aclSize = (ULONG)sizeof(ACL);
  BOOLEAN addRequestorAce = FALSE;
  if (CallerOwnerSid != NULL) {
    ULONG ownerLen = RtlLengthSid(CallerOwnerSid);
    if (ownerLen > SECURITY_MAX_SID_SIZE) {
      return STATUS_INVALID_SID;
    }
    aclSize += aceHeader + ownerLen;
    if (RequestorUserSid != NULL &&
        !RtlEqualSid(RequestorUserSid, CallerOwnerSid)) {
      ULONG reqLen = RtlLengthSid(RequestorUserSid);
      if (reqLen > SECURITY_MAX_SID_SIZE) {
        return STATUS_INVALID_SID;
      }
      aclSize += aceHeader + reqLen;
      addRequestorAce = TRUE;
    }
  }
  if (aclSize > sizeof(*DaclStorage)) {
    return STATUS_BUFFER_TOO_SMALL;
  }

  PACL dacl = &DaclStorage->Acl;
  status = RtlCreateAcl(dacl, aclSize, ACL_REVISION);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  if (CallerOwnerSid != NULL) {
    status = RtlAddAccessAllowedAce(dacl, ACL_REVISION,
                                    DOKAN_REQUESTOR_TOKEN_ALLOWED_ACCESS,
                                    CallerOwnerSid);
    if (!NT_SUCCESS(status)) {
      return status;
    }
  }
  if (addRequestorAce) {
    status = RtlAddAccessAllowedAce(dacl, ACL_REVISION,
                                    DOKAN_REQUESTOR_TOKEN_RESTRICTED_ACCESS,
                                    RequestorUserSid);
    if (!NT_SUCCESS(status)) {
      return status;
    }
  }

  return RtlSetDaclSecurityDescriptor(Sd, /*DaclPresent=*/TRUE, dacl,
                                      /*DaclDefaulted=*/FALSE);
}

static NTSTATUS DuplicateTokenSnapshot(
    _In_ HANDLE SourceHandle, _In_ SECURITY_IMPERSONATION_LEVEL TargetLevel,
    _In_opt_ PSID CallerOwnerSid, _In_opt_ PSID RequestorUserSid,
    _Out_ PHANDLE DupHandleOut, _Outptr_ PACCESS_TOKEN *DupTokenOut) {
  *DupHandleOut = NULL;
  *DupTokenOut = NULL;

  SECURITY_DESCRIPTOR sd;
  DOKAN_TOKEN_DACL_STORAGE daclStorage;
  NTSTATUS status = BuildDuplicateTokenSd(&sd, &daclStorage, CallerOwnerSid,
                                          RequestorUserSid);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  SECURITY_QUALITY_OF_SERVICE dupQos;
  RtlZeroMemory(&dupQos, sizeof(dupQos));
  dupQos.Length = sizeof(dupQos);
  dupQos.ImpersonationLevel = TargetLevel;
  dupQos.ContextTrackingMode = SECURITY_STATIC_TRACKING;
  dupQos.EffectiveOnly = TRUE;

  OBJECT_ATTRIBUTES objAttr;
  InitializeObjectAttributes(&objAttr, NULL, OBJ_KERNEL_HANDLE, NULL, &sd);
  objAttr.SecurityQualityOfService = &dupQos;

  HANDLE dupHandle = NULL;
  status =
      ZwDuplicateToken(SourceHandle, TOKEN_QUERY, &objAttr,
                       /*EffectiveOnly=*/TRUE, TokenImpersonation, &dupHandle);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  PACCESS_TOKEN dupToken = NULL;
  status = ObReferenceObjectByHandle(dupHandle, TOKEN_QUERY, *SeTokenObjectType,
                                     KernelMode, (PVOID *)&dupToken, NULL);
  if (!NT_SUCCESS(status)) {
    ZwClose(dupHandle);
    return status;
  }

  *DupHandleOut = dupHandle;
  *DupTokenOut = dupToken;
  return STATUS_SUCCESS;
}

static DOKAN_CALLER_TOKEN_DECISION ClassifyCallerToken(
    _In_ PACCESS_TOKEN CallerToken, _In_ BOOLEAN HasImpersonatePriv,
    _In_ PACCESS_TOKEN ReqToken) {
  if (CallerToken == ReqToken || HasImpersonatePriv) {
    return DokanCallerAllowImpersonate;
  }
  // Pre-filter on logon session only; IsSameUserNoMorePrivileged performs the
  // full TokenUser and attribute comparison against the private snapshot.
  if (HasSameLogonSession(CallerToken, ReqToken)) {
    return DokanCallerCheckSameUser;
  }
  return DokanCallerDenyImpersonate;
}

static NTSTATUS TryDuplicateAllowedToken(
    _In_ const DOKAN_CALLER_TOKENS *Caller, _In_ HANDLE SourceHandle,
    _In_ DOKAN_CALLER_TOKEN_DECISION PrimaryDecision,
    _In_ DOKAN_CALLER_TOKEN_DECISION ClientDecision,
    _Outptr_result_maybenull_ PACCESS_TOKEN *DupTokenOut) {
  *DupTokenOut = NULL;

  DOKAN_TOKEN_OWNER_STORAGE ownerStorage;
  DOKAN_TOKEN_USER_STORAGE reqUserStorage;
  PSID callerOwnerSid = NULL;
  PSID reqUserSid = NULL;
  NTSTATUS status =
      QueryTokenOwnerSid(Caller->PrimaryHandle, &ownerStorage, &callerOwnerSid);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  status = QueryTokenUserSid(SourceHandle, &reqUserStorage, &reqUserSid, NULL);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  // Duplicate into a private kernel handle before running the same-user
  // comparison so concurrent AdjustTokenPrivileges/AdjustTokenGroups on the
  // live requestor token cannot race between check and export.
  HANDLE candHandle = NULL;
  PACCESS_TOKEN candToken = NULL;
  status = DuplicateTokenSnapshot(SourceHandle, SecurityImpersonation,
                                  callerOwnerSid, reqUserSid, &candHandle,
                                  &candToken);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  BOOLEAN allowed = TRUE;
  if (PrimaryDecision == DokanCallerCheckSameUser &&
      !IsSameUserNoMorePrivileged(Caller->Subject.PrimaryToken,
                                  Caller->PrimaryHandle, candToken,
                                  candHandle)) {
    allowed = FALSE;
  }
  if (allowed && ClientDecision == DokanCallerCheckSameUser &&
      !IsSameUserNoMorePrivileged(Caller->Subject.ClientToken,
                                  Caller->ClientHandle, candToken,
                                  candHandle)) {
    allowed = FALSE;
  }
  ZwClose(candHandle);

  if (!allowed) {
    ObDereferenceObject(candToken);
    return STATUS_SUCCESS;
  }
  *DupTokenOut = candToken;
  return STATUS_SUCCESS;
}

static NTSTATUS EvaluateAndDuplicateToken(_In_ PEPROCESS CurrentProcess,
                                          _Inout_ PDOKAN_CALLER_TOKENS Caller,
                                          _In_ PACCESS_TOKEN ReqToken,
                                          _Outptr_ PACCESS_TOKEN *DupTokenOut,
                                          _Out_ PACCESS_MASK DesiredAccessOut) {
  *DupTokenOut = NULL;
  *DesiredAccessOut = 0;

  HANDLE srcHandle = NULL;
  NTSTATUS status = OpenTokenKernelHandle(
      ReqToken, TOKEN_DUPLICATE | TOKEN_QUERY, &srcHandle);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  BOOLEAN hasClient = Caller->Subject.ClientToken != NULL;
  BOOLEAN primaryPriv = FALSE;
  if (hasClient) {
    primaryPriv = HasPrimaryImpersonatePrivilege(CurrentProcess,
                                                 Caller->Subject.PrimaryToken);
  } else {
    primaryPriv = HasImpersonatePrivilege(&Caller->Subject);
  }
  DOKAN_CALLER_TOKEN_DECISION primaryDecision =
      ClassifyCallerToken(Caller->Subject.PrimaryToken, primaryPriv, ReqToken);
  DOKAN_CALLER_TOKEN_DECISION clientDecision = DokanCallerAllowImpersonate;
  if (hasClient && primaryDecision != DokanCallerDenyImpersonate) {
    BOOLEAN clientPriv = HasImpersonatePrivilege(&Caller->Subject);
    clientDecision =
        ClassifyCallerToken(Caller->Subject.ClientToken, clientPriv, ReqToken);
  }

  if (primaryDecision != DokanCallerDenyImpersonate &&
      clientDecision != DokanCallerDenyImpersonate) {
    PACCESS_TOKEN allowedToken = NULL;
    status = TryDuplicateAllowedToken(Caller, srcHandle, primaryDecision,
                                      clientDecision, &allowedToken);
    if (!NT_SUCCESS(status)) {
      ZwClose(srcHandle);
      return status;
    }
    if (allowedToken != NULL) {
      ZwClose(srcHandle);
      *DupTokenOut = allowedToken;
      *DesiredAccessOut = DOKAN_REQUESTOR_TOKEN_ALLOWED_ACCESS;
      return STATUS_SUCCESS;
    }
  }

  HANDLE idHandle = NULL;
  PACCESS_TOKEN idToken = NULL;
  status = DuplicateTokenSnapshot(srcHandle, SecurityIdentification, NULL, NULL,
                                  &idHandle, &idToken);
  ZwClose(srcHandle);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  ZwClose(idHandle);
  *DupTokenOut = idToken;
  *DesiredAccessOut = DOKAN_REQUESTOR_TOKEN_RESTRICTED_ACCESS;
  return STATUS_SUCCESS;
}

static NTSTATUS ValidateAccessTokenRequest(
    _In_ PREQUEST_CONTEXT RequestContext, _Out_ PEPROCESS *CurrentProcessOut,
    _Outptr_ PEVENT_INFORMATION *EventInfoOut) {
  *CurrentProcessOut = NULL;
  *EventInfoOut = NULL;

  if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
    return STATUS_INVALID_DEVICE_REQUEST;
  }
  if (RequestContext->Irp->RequestorMode != UserMode) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Needs to be called from user-mode");
    return STATUS_INVALID_PARAMETER;
  }

  // The returned handle is inserted into PsGetCurrentProcess()'s handle table,
  // so reject IRPs re-dispatched in System or another process context.
  PEPROCESS currentProcess = PsGetCurrentProcess();
  if (currentProcess == PsInitialSystemProcess ||
      currentProcess != IoGetRequestorProcess(RequestContext->Irp)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Caller process does not match IRP requestor process");
    return STATUS_ACCESS_DENIED;
  }

  PDokanVCB vcb = RequestContext->Vcb;
  if (RequestContext->Dcb == NULL || vcb == NULL || IsUnmountPendingVcb(vcb)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Volume is not mounted");
    return STATUS_NO_SUCH_DEVICE;
  }

  PEVENT_INFORMATION eventInfo =
      GetValidatedEventInfoInput(RequestContext->Irp);
  if (eventInfo == NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Invalid EVENT_INFORMATION input header");
    return STATUS_INVALID_PARAMETER;
  }
  if (GetProvidedOutputSize(RequestContext->Irp) != sizeof(EVENT_INFORMATION)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "Wrong output buffer length");
    return STATUS_INVALID_PARAMETER;
  }
  if (RequestContext->Irp->Cancel) {
    return STATUS_CANCELLED;
  }

  *CurrentProcessOut = currentProcess;
  *EventInfoOut = eventInfo;
  return STATUS_SUCCESS;
}

NTSTATUS
DokanGetAccessToken(__in PREQUEST_CONTEXT RequestContext) {
  RequestContext->Irp->IoStatus.Information = 0;

  PEPROCESS currentProcess = NULL;
  PEVENT_INFORMATION eventInfo = NULL;
  NTSTATUS status =
      ValidateAccessTokenRequest(RequestContext, &currentProcess, &eventInfo);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  DOKAN_CALLER_TOKENS caller;
  status = CaptureAndValidateCallerTokens(&caller);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Caller token rejected for FSCTL_GET_ACCESS_TOKEN");
    return status;
  }

  PDokanVCB vcb = RequestContext->Vcb;
  ULONG serialNumber = eventInfo->SerialNumber;
  PACCESS_TOKEN reqToken = NULL;
  PACCESS_TOKEN dupToken = NULL;
  ACCESS_MASK desiredAccess = 0;
  HANDLE userHandle = NULL;

  status = CapturePendingCreateToken(RequestContext->Dcb, vcb, serialNumber,
                                     &reqToken);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Failed to capture pending create token for %lu: 0x%x",
                       serialNumber, status);
    goto cleanup;
  }

  status = EvaluateAndDuplicateToken(currentProcess, &caller, reqToken,
                                     &dupToken, &desiredAccess);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Failed to duplicate requestor token: 0x%x %s", status,
                       DokanGetNTSTATUSStr(status));
    goto cleanup;
  }

  if (RequestContext->Irp->Cancel) {
    status = STATUS_CANCELLED;
    goto cleanup;
  }
  if (IsUnmountPendingVcb(vcb)) {
    status = STATUS_NO_SUCH_DEVICE;
    goto cleanup;
  }

  // Open in KernelMode with HandleAttributes == 0 to insert a non-inheritable
  // handle with the exact tiered mask into the verified requesting process; the
  // restricted-tier duplicate intentionally carries an empty DACL.
  status = ObOpenObjectByPointer(dupToken, 0, NULL, desiredAccess,
                                 *SeTokenObjectType, KernelMode, &userHandle);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "ObOpenObjectByPointer failed: 0x%x %s",
                       status, DokanGetNTSTATUSStr(status));
    goto cleanup;
  }

  RtlZeroMemory(eventInfo, sizeof(*eventInfo));
  eventInfo->StructSize = sizeof(EVENT_INFORMATION);
  eventInfo->SerialNumber = serialNumber;
  eventInfo->Operation.AccessToken.Handle = (ULONG64)(ULONG_PTR)userHandle;
  RequestContext->Irp->IoStatus.Information = sizeof(EVENT_INFORMATION);
  status = STATUS_SUCCESS;

cleanup:
  if (dupToken != NULL) {
    ObDereferenceObject(dupToken);
  }
  if (reqToken != NULL) {
    ObDereferenceObject(reqToken);
  }
  ReleaseCallerTokens(&caller);
  return status;
}
#else   // !DOKAN_ENABLE_OPTIONAL_FSCTLS
// Non-empty stub prevents MSVC C4206 (empty translation unit) under /WX.
NTSTATUS
DokanGetAccessToken(__in PREQUEST_CONTEXT RequestContext) {
  UNREFERENCED_PARAMETER(RequestContext);
  return STATUS_INVALID_DEVICE_REQUEST;
}
#endif  // DOKAN_ENABLE_OPTIONAL_FSCTLS
