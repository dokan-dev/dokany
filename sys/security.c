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

_Static_assert(sizeof(SECURITY_DESCRIPTOR_RELATIVE) == 20u,
               "SECURITY_DESCRIPTOR_RELATIVE size changed");
_Static_assert(FIELD_OFFSET(SID, SubAuthority) +
                       SID_MAX_SUB_AUTHORITIES * sizeof(ULONG) ==
                   68u,
               "Maximum SID size changed");
_Static_assert(sizeof(((ACL *)0)->AclSize) == 2u && (0xFFFFu & ~3u) == 65532u,
               "Maximum 4-byte-aligned ACL size changed");
_Static_assert(DOKAN_MAX_SELF_RELATIVE_SD_BYTES == 131220u,
               "DOKAN_MAX_SELF_RELATIVE_SD_BYTES value drift");
_Static_assert(DOKAN_MAX_SELF_RELATIVE_SD_BYTES ==
                   sizeof(SECURITY_DESCRIPTOR_RELATIVE) +
                       2u * (FIELD_OFFSET(SID, SubAuthority) +
                             SID_MAX_SUB_AUTHORITIES * sizeof(ULONG)) +
                       2u * (0xFFFFu & ~3u),
               "DOKAN_MAX_SELF_RELATIVE_SD_BYTES formula drift");

static NTSTATUS DokanPrepareQuerySecurityMdl(
    __inout PREQUEST_CONTEXT RequestContext, __in ULONG BufferLength) {
  if (BufferLength == 0) {
    return STATUS_SUCCESS;
  }
  if (RequestContext->Irp->MdlAddress != NULL) {
    // DokanHasSingleMdlSpan assumes a non-NULL MDL; caller-supplied MDLs stay
    // owned by the caller, so do not set DOKAN_MDL_ALLOCATED.
    if (!DokanHasSingleMdlSpan(RequestContext->Irp->MdlAddress, BufferLength)) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "QuerySecurity output MDL invalid for length %lu.",
                         BufferLength);
      return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
  }
  if (RequestContext->Irp->UserBuffer == NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "QuerySecurity UserBuffer is NULL for length %lu.",
                       BufferLength);
    return STATUS_INVALID_PARAMETER;
  }
  // Build an MDL for UserBuffer so completion can map it from the replying
  // thread context.
  NTSTATUS status = DokanAllocateMdl(RequestContext, BufferLength);
  if (!NT_SUCCESS(status)) {
    return status;
  }
  RequestContext->Flags |= DOKAN_MDL_ALLOCATED;
  return STATUS_SUCCESS;
}

NTSTATUS
DokanDispatchQuerySecurity(__in PREQUEST_CONTEXT RequestContext) {
  NTSTATUS status = STATUS_INVALID_PARAMETER;
  PFILE_OBJECT fileObject;
  ULONG bufferLength;
  PSECURITY_INFORMATION securityInfo;
  PDokanFCB fcb = NULL;
  PDokanCCB ccb;
  ULONG eventLength;
  PEVENT_CONTEXT eventContext;

  fileObject = RequestContext->IrpSp->FileObject;
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

  if (fileObject == NULL || !RequestContext->Vcb ||
      !DokanCheckCCB(RequestContext, fileObject->FsContext2)) {
    return STATUS_INVALID_PARAMETER;
  }

  ccb = fileObject->FsContext2;
  ASSERT(ccb != NULL);

  fcb = ccb->Fcb;
  if (fcb == NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext, "FCB == NULL");
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  bufferLength = RequestContext->IrpSp->Parameters.QuerySecurity.Length;
  securityInfo =
      &RequestContext->IrpSp->Parameters.QuerySecurity.SecurityInformation;

  if (*securityInfo & OWNER_SECURITY_INFORMATION) {
    DOKAN_LOG_FINE_IRP(RequestContext, "OWNER_SECURITY_INFORMATION");
  }
  if (*securityInfo & GROUP_SECURITY_INFORMATION) {
    DOKAN_LOG_FINE_IRP(RequestContext, "GROUP_SECURITY_INFORMATION");
  }
  if (*securityInfo & DACL_SECURITY_INFORMATION) {
    DOKAN_LOG_FINE_IRP(RequestContext, "DACL_SECURITY_INFORMATION");
  }
  if (*securityInfo & SACL_SECURITY_INFORMATION) {
    DOKAN_LOG_FINE_IRP(RequestContext, "SACL_SECURITY_INFORMATION");
  }
  if (*securityInfo & LABEL_SECURITY_INFORMATION) {
    DOKAN_LOG_FINE_IRP(RequestContext, "LABEL_SECURITY_INFORMATION");
  }

  // Validate or allocate the output MDL before AllocateEventContext so invalid
  // buffers fail without allocating and SetCommonEventContext records
  // DOKAN_MDL_ALLOCATED in RequestFlags.
  status = DokanPrepareQuerySecurityMdl(RequestContext, bufferLength);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  eventLength = sizeof(EVENT_CONTEXT);
  eventContext = AllocateEventContext(RequestContext, eventLength, ccb);

  if (eventContext == NULL) {
    DokanFreeAllocatedMdl(RequestContext);
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  eventContext->Context = ccb->UserContext;
  eventContext->Operation.Security.SecurityInformation = *securityInfo;
  eventContext->Operation.Security.BufferLength = bufferLength;

  return DokanRegisterPendingIrp(RequestContext, eventContext);
}

static NTSTATUS DokanCopyQuerySecurityReply(
    __in PREQUEST_CONTEXT RequestContext, __in PEVENT_INFORMATION EventInfo,
    __in SECURITY_INFORMATION SecurityInfo) {
  // Offset from EventInfo rather than indexing the fixed 8-byte Buffer member;
  // ValidateReplyBatch already verified BufferLength fits inside
  // EventInfo->Length. Keep the pointer non-const because
  // RtlValidRelativeSecurityDescriptor takes PSECURITY_DESCRIPTOR (PVOID).
  UCHAR *replyPayload =
      (UCHAR *)EventInfo + FIELD_OFFSET(EVENT_INFORMATION, Buffer);
  if (EventInfo->BufferLength == 0 ||
      !RtlValidRelativeSecurityDescriptor(replyPayload, EventInfo->BufferLength,
                                          SecurityInfo)) {
    // No valid security descriptor to return.
    DOKAN_LOG_FINE_IRP(RequestContext, "Security Descriptor is not valid.");
    return STATUS_INVALID_PARAMETER;
  }

  // Defensive invariant guard: DokanPrepareQuerySecurityMdl already requires a
  // non-NULL single-span MDL when QuerySecurity.Length > 0, and
  // DokanMapSingleMdl would return STATUS_INSUFFICIENT_RESOURCES for NULL.
  if (RequestContext->Irp->MdlAddress == NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext, "QuerySecurity output MDL is NULL.");
    return STATUS_INVALID_PARAMETER;
  }

  PVOID buffer = NULL;
  const NTSTATUS mapStatus = DokanMapSingleMdl(
      RequestContext->Irp->MdlAddress, EventInfo->BufferLength, &buffer);
  if (!NT_SUCCESS(mapStatus)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "DokanMapSingleMdl failed for QuerySecurity: 0x%08lX.",
                       (ULONG)mapStatus);
    return mapStatus;
  }

  RtlCopyMemory(buffer, replyPayload, EventInfo->BufferLength);
  RequestContext->Irp->IoStatus.Information = EventInfo->BufferLength;
  return STATUS_SUCCESS;
}

VOID DokanCompleteQuerySecurity(__in PREQUEST_CONTEXT RequestContext,
                                __in PEVENT_INFORMATION EventInfo) {
  ULONG bufferLength;
  SECURITY_INFORMATION securityInfo;

  ASSERT(RequestContext->IrpSp->FileObject != NULL);
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p",
                     RequestContext->IrpSp->FileObject);

  bufferLength = RequestContext->IrpSp->Parameters.QuerySecurity.Length;
  securityInfo =
      RequestContext->IrpSp->Parameters.QuerySecurity.SecurityInformation;
  RequestContext->Irp->IoStatus.Information = 0;

  if (EventInfo->Operation.Security.Reserved0 != 0) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Non-zero QuerySecurity Reserved0 0x%08lX.",
                       EventInfo->Operation.Security.Reserved0);
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
  } else if (EventInfo->Status == STATUS_BUFFER_OVERFLOW) {
    const ULONG lengthNeeded = EventInfo->Operation.Security.LengthNeeded;
    if (EventInfo->BufferLength != 0 || lengthNeeded <= bufferLength ||
        lengthNeeded < sizeof(SECURITY_DESCRIPTOR_RELATIVE) ||
        lengthNeeded > DOKAN_MAX_SELF_RELATIVE_SD_BYTES) {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "Invalid QuerySecurity overflow reply BufLen=%lu CallerLen=%lu "
          "LengthNeeded=%lu.",
          EventInfo->BufferLength, bufferLength, lengthNeeded);
      RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    } else {
      RequestContext->Irp->IoStatus.Information = lengthNeeded;
      RequestContext->Irp->IoStatus.Status = STATUS_BUFFER_OVERFLOW;
    }
  } else if (EventInfo->Status == STATUS_SUCCESS) {
    if (EventInfo->Operation.Security.LengthNeeded != 0 ||
        bufferLength < EventInfo->BufferLength) {
      DOKAN_LOG_FINE_IRP(
          RequestContext,
          "Invalid QuerySecurity success reply BufLen=%lu CallerLen=%lu "
          "LengthNeeded=%lu.",
          EventInfo->BufferLength, bufferLength,
          EventInfo->Operation.Security.LengthNeeded);
      RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
    } else {
      RequestContext->Irp->IoStatus.Status =
          DokanCopyQuerySecurityReply(RequestContext, EventInfo, securityInfo);
    }
  } else if (NT_SUCCESS(EventInfo->Status)) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Unexpected non-zero NT_SUCCESS status 0x%08X.",
                       EventInfo->Status);
    RequestContext->Irp->IoStatus.Status = STATUS_INVALID_PARAMETER;
  } else {
    RequestContext->Irp->IoStatus.Status = EventInfo->Status;
  }

  DokanFreeAllocatedMdl(RequestContext);
}

static NTSTATUS DokanAllocateSetSecurityEventContext(
    __in PREQUEST_CONTEXT RequestContext, __in PDokanCCB Ccb,
    __in_opt PSECURITY_DESCRIPTOR SecurityDescriptor,
    __out PEVENT_CONTEXT *EventContextOut, __out PULONG DescriptorLengthOut) {
  SECURITY_DESCRIPTOR_CONTROL control;
  ULONG descLength = 0;
  BOOLEAN isSelfRelative;
  NTSTATUS status;
  PEVENT_CONTEXT eventContext;
  const ULONG maxDescLength = EVENT_CONTEXT_MAX_SIZE - sizeof(EVENT_CONTEXT);

  *EventContextOut = NULL;
  *DescriptorLengthOut = 0;

  if (SecurityDescriptor == NULL ||
      !RtlValidSecurityDescriptor(SecurityDescriptor)) {
    DOKAN_LOG_FINE_IRP(RequestContext, "SecurityDescriptor is invalid.");
    return STATUS_INVALID_SECURITY_DESCR;
  }

  control = ((const SECURITY_DESCRIPTOR_RELATIVE *)SecurityDescriptor)->Control;
  isSelfRelative = BooleanFlagOn(control, SE_SELF_RELATIVE);
  if (isSelfRelative) {
    descLength = RtlLengthSecurityDescriptor(SecurityDescriptor);
    if (descLength == 0 ||
        !RtlValidRelativeSecurityDescriptor(SecurityDescriptor, descLength,
                                            /*RequiredInformation=*/0)) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "Self-relative SecurityDescriptor is invalid.");
      return STATUS_INVALID_SECURITY_DESCR;
    }
  } else {
    status = RtlAbsoluteToSelfRelativeSD(SecurityDescriptor, NULL, &descLength);
    if (status != STATUS_BUFFER_TOO_SMALL || descLength == 0) {
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "RtlAbsoluteToSelfRelativeSD size query failed: "
                         "0x%08X (len=%lu)",
                         status, descLength);
      return STATUS_INVALID_SECURITY_DESCR;
    }
  }

  // sizeof(EVENT_CONTEXT) is 8-byte aligned (pinned in abi_static_asserts.c),
  // satisfying the 4-byte alignment required for PSECURITY_DESCRIPTOR.
  if (descLength > maxDescLength) {
    // TODO: Handle this case like DispatchWrite.
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "SecurityDescriptor is too big: %lu (limit %lu)",
                       descLength, maxDescLength);
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  eventContext = AllocateEventContext(RequestContext,
                                      sizeof(EVENT_CONTEXT) + descLength, Ccb);
  if (eventContext == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  if (isSelfRelative) {
    RtlCopyMemory((PCHAR)eventContext + sizeof(EVENT_CONTEXT),
                  SecurityDescriptor, descLength);
  } else {
    ULONG writtenLength = descLength;
    status = RtlAbsoluteToSelfRelativeSD(
        SecurityDescriptor, (PCHAR)eventContext + sizeof(EVENT_CONTEXT),
        &writtenLength);
    if (!NT_SUCCESS(status) || writtenLength == 0 ||
        writtenLength > descLength) {
      DokanFreeEventContext(eventContext);
      DOKAN_LOG_FINE_IRP(RequestContext,
                         "RtlAbsoluteToSelfRelativeSD conversion failed: "
                         "0x%08X (written=%lu, expected<=%lu)",
                         status, writtenLength, descLength);
      return !NT_SUCCESS(status) ? status : STATUS_INVALID_SECURITY_DESCR;
    }
    descLength = writtenLength;
  }

  *EventContextOut = eventContext;
  *DescriptorLengthOut = descLength;
  return STATUS_SUCCESS;
}

NTSTATUS
DokanDispatchSetSecurity(__in PREQUEST_CONTEXT RequestContext) {
  PDokanCCB ccb;
  PDokanFCB fcb = NULL;
  PFILE_OBJECT fileObject;
  PSECURITY_INFORMATION securityInfo;
  PSECURITY_DESCRIPTOR securityDescriptor;
  ULONG securityDescLength = 0;
  PEVENT_CONTEXT eventContext = NULL;
  NTSTATUS status;

  fileObject = RequestContext->IrpSp->FileObject;
  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

  if (fileObject == NULL || !RequestContext->Vcb ||
      !DokanCheckCCB(RequestContext, fileObject->FsContext2)) {
    return STATUS_INVALID_PARAMETER;
  }

  ccb = fileObject->FsContext2;
  ASSERT(ccb != NULL);

  fcb = ccb->Fcb;
  if (fcb == NULL) {
    DOKAN_LOG_FINE_IRP(RequestContext, "FCB == NULL");
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  securityInfo =
      &RequestContext->IrpSp->Parameters.SetSecurity.SecurityInformation;

  if (*securityInfo & OWNER_SECURITY_INFORMATION) {
    DOKAN_LOG_FINE_IRP(RequestContext, "OWNER_SECURITY_INFORMATION");
  }
  if (*securityInfo & GROUP_SECURITY_INFORMATION) {
    DOKAN_LOG_FINE_IRP(RequestContext, "GROUP_SECURITY_INFORMATION");
  }
  if (*securityInfo & DACL_SECURITY_INFORMATION) {
    DOKAN_LOG_FINE_IRP(RequestContext, "DACL_SECURITY_INFORMATION");
  }
  if (*securityInfo & SACL_SECURITY_INFORMATION) {
    DOKAN_LOG_FINE_IRP(RequestContext, "SACL_SECURITY_INFORMATION");
  }
  if (*securityInfo & LABEL_SECURITY_INFORMATION) {
    DOKAN_LOG_FINE_IRP(RequestContext, "LABEL_SECURITY_INFORMATION");
  }

  securityDescriptor =
      RequestContext->IrpSp->Parameters.SetSecurity.SecurityDescriptor;
  status = DokanAllocateSetSecurityEventContext(
      RequestContext, ccb, securityDescriptor, &eventContext,
      &securityDescLength);
  if (!NT_SUCCESS(status)) {
    return status;
  }

  eventContext->Context = ccb->UserContext;
  eventContext->Operation.SetSecurity.SecurityInformation = *securityInfo;
  eventContext->Operation.SetSecurity.BufferLength = securityDescLength;
  eventContext->Operation.SetSecurity.BufferOffset = sizeof(EVENT_CONTEXT);

  return DokanRegisterPendingIrp(RequestContext, eventContext);
}

VOID DokanCompleteSetSecurity(__in PREQUEST_CONTEXT RequestContext,
                              __in PEVENT_INFORMATION EventInfo) {
  PFILE_OBJECT fileObject;
  PDokanCCB ccb = NULL;
  PDokanFCB fcb = NULL;
  NTSTATUS status = EventInfo->Status;

  fileObject = RequestContext->IrpSp->FileObject;
  ASSERT(fileObject != NULL);

  DOKAN_LOG_FINE_IRP(RequestContext, "FileObject=%p", fileObject);

  RequestContext->Irp->IoStatus.Information = 0;

  if (NT_SUCCESS(status) && status != STATUS_SUCCESS) {
    DOKAN_LOG_FINE_IRP(RequestContext,
                       "Unexpected non-zero NT_SUCCESS status 0x%08lX.",
                       (ULONG)status);
    status = STATUS_INVALID_PARAMETER;
  }

  if (fileObject != NULL) {
    ccb = fileObject->FsContext2;
  }
  if (ccb != NULL) {
    fcb = ccb->Fcb;
    ASSERT(fcb != NULL);
  } else {
    DOKAN_LOG_FINE_IRP(RequestContext, "Ccb == NULL");
  }

  if (fcb != NULL && status == STATUS_SUCCESS) {
    DokanFCBLockRO(fcb);
    DokanNotifyReportChange(RequestContext, fcb, FILE_NOTIFY_CHANGE_SECURITY,
                            FILE_ACTION_MODIFIED);
    DokanFCBUnlock(fcb);
  }

  RequestContext->Irp->IoStatus.Status = status;
}
