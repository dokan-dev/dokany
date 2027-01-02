/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2020 - 2025 Google, Inc.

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

#ifndef STRUCT_HELPER_H_
#define STRUCT_HELPER_H_

#include <ntifs.h>

#include "../core/irp_math.h"
#include "../core/wire_validate.h"
#include "../public.h"

ULONG GetProvidedInputSize(_In_ PIRP Irp);
ULONG GetProvidedOutputSize(_In_ PIRP Irp);
PVOID GetInputBuffer(_In_ PIRP Irp);
PVOID GetOutputBuffer(_In_ PIRP Irp);

// Returns TRUE when Mdl is a single (unchained) MDL spanning at least
// RequiredLength bytes (with RequiredLength > 0).
static inline BOOLEAN DokanHasSingleMdlSpan(_In_ const MDL *Mdl,
                                            _In_ ULONG RequiredLength) {
  return (BOOLEAN)(RequiredLength > 0 && Mdl->Next == NULL &&
                   MmGetMdlByteCount(Mdl) >= RequiredLength);
}

// Validates that Mdl is a single (unchained) MDL spanning at least
// RequiredLength bytes (RequiredLength > 0) and maps it into non-executable
// system address space. Returns STATUS_INSUFFICIENT_RESOURCES when Mdl is NULL
// or mapping fails, and STATUS_INVALID_PARAMETER when RequiredLength is 0 or
// Mdl is chained or shorter than RequiredLength.
_IRQL_requires_max_(DISPATCH_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanMapSingleMdl(_In_opt_ PMDL Mdl, _In_ ULONG RequiredLength,
                      _Outptr_result_nullonfailure_ PVOID *OutAddress);

_Static_assert((((ULONGLONG)(ULONG)(LONG)-1 << 32) |
                (ULONGLONG)(ULONG)FILE_WRITE_TO_END_OF_FILE) ==
                   (ULONGLONG)DOKAN_CORE_FILE_WRITE_TO_END_OF_FILE,
               "FILE_WRITE_TO_END_OF_FILE with HighPart -1 must equal -1");
_Static_assert((((ULONGLONG)(ULONG)(LONG)-1 << 32) |
                (ULONGLONG)(ULONG)FILE_USE_FILE_POINTER_POSITION) ==
                   (ULONGLONG)DOKAN_CORE_FILE_USE_FILE_POINTER_POSITION,
               "FILE_USE_FILE_POINTER_POSITION with HighPart -1 must equal -2");
_Static_assert(sizeof(LONGLONG) == sizeof(int64_t),
               "LARGE_INTEGER.QuadPart must match int64_t width");
_Static_assert(DOKAN_CORE_WRITE_REPLY_HAS_END_OFFSET ==
                   DOKAN_WRITE_REPLY_HAS_END_OFFSET,
               "DOKAN_CORE_WRITE_REPLY_HAS_END_OFFSET drift");
_Static_assert(DOKAN_CORE_WRITE_REPLY_HAS_SIZES == DOKAN_WRITE_REPLY_HAS_SIZES,
               "DOKAN_CORE_WRITE_REPLY_HAS_SIZES drift");
_Static_assert(DOKAN_CORE_WRITE_REPLY_GROWTH_KNOWN ==
                   DOKAN_WRITE_REPLY_GROWTH_KNOWN,
               "DOKAN_CORE_WRITE_REPLY_GROWTH_KNOWN drift");
_Static_assert(DOKAN_CORE_WRITE_REPLY_EOF_EXTENDED ==
                   DOKAN_WRITE_REPLY_EOF_EXTENDED,
               "DOKAN_CORE_WRITE_REPLY_EOF_EXTENDED drift");
_Static_assert(DOKAN_CORE_WRITE_REPLY_VALID_FLAGS ==
                   DOKAN_WRITE_REPLY_VALID_FLAGS,
               "DOKAN_CORE_WRITE_REPLY_VALID_FLAGS drift");

// Resolves and validates an IRP_MJ_READ or IRP_MJ_WRITE byte range via
// DokanCoreResolveIoRange without mutating the caller's IO_STACK_LOCATION.
// Derives FO_SYNCHRONOUS_IO from FileObject->Flags and reads
// FileObject->CurrentByteOffset only for synchronous non-paging
// FILE_USE_FILE_POINTER_POSITION requests, which are serialized by the I/O
// Manager file-object lock.
static inline _Must_inspect_result_ DOKAN_CORE_IO_RANGE_STATUS
DokanResolveIrpIoRange(_In_ const FILE_OBJECT *FileObject,
                       _In_ LARGE_INTEGER RawOffset, _In_ ULONG Length,
                       _In_ BOOLEAN IsWrite, _In_ BOOLEAN IsPagingIo,
                       _Out_ PLARGE_INTEGER OutOffset) {
  const BOOLEAN isSynchronousIo =
      BooleanFlagOn(FileObject->Flags, FO_SYNCHRONOUS_IO);
  int64_t currentByteOffset = 0;
  int64_t resolvedOffset = 0;

  if (RawOffset.QuadPart == DOKAN_CORE_FILE_USE_FILE_POINTER_POSITION &&
      isSynchronousIo && !IsPagingIo) {
    currentByteOffset = (int64_t)FileObject->CurrentByteOffset.QuadPart;
  }

  const DOKAN_CORE_IO_RANGE_STATUS rangeStatus = DokanCoreResolveIoRange(
      (int64_t)RawOffset.QuadPart, currentByteOffset, (uint32_t)Length,
      IsWrite != FALSE, isSynchronousIo != FALSE, IsPagingIo != FALSE,
      &resolvedOffset);
  OutOffset->QuadPart = (LONGLONG)resolvedOffset;
  return rangeStatus;
}

// Validates the byte offset of a zero-length IRP_MJ_READ or IRP_MJ_WRITE
// without dispatching to user mode. Returns STATUS_SUCCESS when FileObject is
// NULL or the offset is valid (including write-to-EOF for writes), and
// STATUS_INVALID_PARAMETER otherwise.
static inline _Must_inspect_result_ NTSTATUS DokanValidateZeroLengthIoOffset(
    _In_opt_ const FILE_OBJECT *FileObject, _In_ LARGE_INTEGER RawOffset,
    _In_ BOOLEAN IsWrite, _In_ BOOLEAN IsPagingIo) {
  if (FileObject == NULL) {
    return STATUS_SUCCESS;
  }
  LARGE_INTEGER ignored = {0};
  const DOKAN_CORE_IO_RANGE_STATUS rangeStatus = DokanResolveIrpIoRange(
      FileObject, RawOffset, 0, IsWrite, IsPagingIo, &ignored);
  if (rangeStatus == DokanCoreIoRangeOk ||
      rangeStatus == DokanCoreIoRangeWriteToEof ||
      rangeStatus == DokanCoreIoRangePagingWriteToEof) {
    return STATUS_SUCCESS;
  }
  return STATUS_INVALID_PARAMETER;
}

// Re-resolves the IRP byte range (only for successful non-zero in-bounds
// replies) and validates an IRP_MJ_READ or IRP_MJ_WRITE completion reply via
// DokanCoreValidateIoReply. For writes, requires BufferLength == 0 and valid
// Operation.Write.{Flags, EndOfFile, AllocationSize} (reading BytesWritten and
// EndOffset instead of BufferLength); for reads, reads BufferLength.
// Re-resolution works without extra REQUEST_CONTEXT state because dispatch
// leaves IrpSp->Parameters.{Read,Write}.ByteOffset unmodified and restricts
// FILE_USE_FILE_POINTER_POSITION (-2) to synchronous non-paging I/O (serialized
// by the I/O Manager file-object lock).
static inline _Must_inspect_result_ DOKAN_CORE_IO_REPLY_ACTION
DokanValidateIrpIoReply(_In_ const FILE_OBJECT *FileObject,
                        _In_ LARGE_INTEGER RawOffset,
                        _In_ ULONG RequestedLength,
                        _In_ const EVENT_INFORMATION *EventInfo,
                        _In_ BOOLEAN IsWrite, _In_ BOOLEAN IsPagingIo,
                        _Out_ DOKAN_CORE_IO_REPLY_PLAN *OutPlan) {
  const BOOLEAN isSuccess = (BOOLEAN)NT_SUCCESS(EventInfo->Status);
  const ULONG replyLength = IsWrite ? EventInfo->Operation.Write.BytesWritten
                                    : EventInfo->BufferLength;
  const BOOLEAN isSynchronousIo =
      BooleanFlagOn(FileObject->Flags, FO_SYNCHRONOUS_IO);
  LARGE_INTEGER reportedEndOffset = {0};
  LARGE_INTEGER resolvedStart = {0};
  BOOLEAN isAppend = FALSE;
  BOOLEAN hasEndOffset = FALSE;

  // Initialize OutPlan directly because sys/core/irp_math.h is SAL-free C11.
  RtlZeroMemory(OutPlan, sizeof(*OutPlan));

  if (IsWrite) {
    if (EventInfo->BufferLength != 0 ||
        !DokanCoreValidateWriteReplyFlags(
            (uint32_t)EventInfo->Operation.Write.Flags, isSuccess != FALSE,
            (int64_t)EventInfo->Operation.Write.EndOfFile.QuadPart,
            (int64_t)EventInfo->Operation.Write.AllocationSize.QuadPart)) {
      return DokanCoreIoReplyInvalid;
    }
    hasEndOffset = (BOOLEAN)((EventInfo->Operation.Write.Flags &
                              DOKAN_WRITE_REPLY_HAS_END_OFFSET) != 0u);
    reportedEndOffset = EventInfo->Operation.Write.EndOffset;
  }

  if (isSuccess && replyLength > 0 && replyLength <= RequestedLength) {
    const DOKAN_CORE_IO_RANGE_STATUS rangeStatus =
        DokanResolveIrpIoRange(FileObject, RawOffset, RequestedLength, IsWrite,
                               IsPagingIo, &resolvedStart);
    if (IsWrite && rangeStatus == DokanCoreIoRangeWriteToEof) {
      isAppend = TRUE;
    } else if (rangeStatus != DokanCoreIoRangeOk) {
      return DokanCoreIoReplyInvalid;
    }
  }

  const DOKAN_CORE_IO_REPLY_INPUT input = {
      .resolved_start_offset = (int64_t)resolvedStart.QuadPart,
      .reported_end_offset = (int64_t)reportedEndOffset.QuadPart,
      .requested_length = (uint32_t)RequestedLength,
      .reply_length = (uint32_t)replyLength,
      .is_success = isSuccess != FALSE,
      .is_write = IsWrite != FALSE,
      .is_append = isAppend != FALSE,
      .has_end_offset = hasEndOffset != FALSE,
      .is_synchronous_io = isSynchronousIo != FALSE,
      .is_paging_io = IsPagingIo != FALSE,
  };
  return DokanCoreValidateIoReply(&input, OutPlan);
}

// Validates EVENT_INFORMATION.Operation.SetFile for an IRP_MJ_SET_INFORMATION
// reply. DOKAN_SETFILE_REPLY_HAS_SIZES is permitted only on
// FileAllocationInformation and FileEndOfFileInformation; Outcome,
// NotifyFilter, and Reserved0 must be 0 in 3.0.0. On NT_SUCCESS, EndOfFile and
// AllocationSize must be non-negative when HAS_SIZES is set and 0 otherwise.
static inline _Must_inspect_result_ BOOLEAN
DokanValidateSetFileReply(_In_ FILE_INFORMATION_CLASS InfoClass,
                          _In_ const EVENT_INFORMATION *EventInfo) {
  const ULONG allowedFlags = (InfoClass == FileAllocationInformation ||
                              InfoClass == FileEndOfFileInformation)
                                 ? DOKAN_SETFILE_REPLY_HAS_SIZES
                                 : 0u;
  const ULONG flags = EventInfo->Operation.SetFile.Flags;
  if ((flags & ~allowedFlags) != 0u ||
      EventInfo->Operation.SetFile.Outcome != 0u ||
      EventInfo->Operation.SetFile.NotifyFilter != 0u ||
      EventInfo->Operation.SetFile.Reserved0 != 0u) {
    return FALSE;
  }
  if (!NT_SUCCESS(EventInfo->Status)) {
    return TRUE;
  }
  if ((flags & DOKAN_SETFILE_REPLY_HAS_SIZES) != 0u) {
    return (BOOLEAN)(EventInfo->Operation.SetFile.EndOfFile.QuadPart >= 0 &&
                     EventInfo->Operation.SetFile.AllocationSize.QuadPart >= 0);
  }
  return (BOOLEAN)(EventInfo->Operation.SetFile.EndOfFile.QuadPart == 0 &&
                   EventInfo->Operation.SetFile.AllocationSize.QuadPart == 0);
}

// Validates EVENT_INFORMATION.Flags against ValidFlags and requires Reserved0,
// MetadataOffset, MetadataBytes, and Reserved[0..5] to be zero.
static inline BOOLEAN DokanValidateEventInfoReserved(
    _In_ const EVENT_INFORMATION *EventInfo, _In_ ULONG ValidFlags) {
  return (BOOLEAN)DokanCoreValidateEventInfoReserved(
      (uint32_t)EventInfo->Flags, (uint32_t)ValidFlags,
      (uint32_t)EventInfo->Reserved0, (uint32_t)EventInfo->MetadataOffset,
      (uint32_t)EventInfo->MetadataBytes, EventInfo->Reserved);
}

// Returns the input EVENT_INFORMATION header for single-frame control FSCTLs
// (FSCTL_EVENT_WRITE, FSCTL_RESET_TIMEOUT, FSCTL_GET_ACCESS_TOKEN) when the IRP
// provides at least DOKAN_EVENT_INFO_HEADER_SIZE bytes, Length lies within
// [DOKAN_EVENT_INFO_HEADER_SIZE, inputSize], Flags, BufferLength, and
// PullEventTimeoutMs are 0, and all reserved/metadata fields are 0; otherwise
// returns NULL.
static inline PEVENT_INFORMATION GetValidatedEventInfoInput(_In_ PIRP Irp) {
  const ULONG minHeaderSize = DOKAN_EVENT_INFO_HEADER_SIZE;
  ULONG inputSize = GetProvidedInputSize(Irp);
  PEVENT_INFORMATION eventInfo = (PEVENT_INFORMATION)GetInputBuffer(Irp);
  if (eventInfo == NULL || inputSize < minHeaderSize ||
      eventInfo->Length < minHeaderSize || eventInfo->Length > inputSize) {
    return NULL;
  }
  if (eventInfo->BufferLength != 0 || eventInfo->PullEventTimeoutMs != 0 ||
      !DokanValidateEventInfoReserved(eventInfo, /*ValidFlags=*/0u)) {
    return NULL;
  }
  return eventInfo;
}

// The goal of these defines are to simplify IRP DeviceIOControl Buffer usage
// and safety size check

// Main Get DeviceIOControl Buffer from IRP.
// Those should not be used directly, but instead see GET_IRP_BUFFER.

#define GET_IRP_GENERIC_BUFFER_EX(Irp, Buffer, SizeCompare, Exit, Status, \
                                  InformationSize)                        \
  {                                                                       \
    ULONG irpBufferLen = GetProvidedInputSize(Irp);                       \
    (Buffer) = GetInputBuffer(Irp);                                       \
    if (!(Buffer)) {                                                      \
      Exit((Irp), (Status), (InformationSize));                           \
    } else if (SizeCompare((Buffer), irpBufferLen)) {                     \
      DOKAN_LOG("Invalid Input Buffer length");                           \
      (Buffer) = NULL;                                                    \
      Exit((Irp), (Status), (InformationSize));                           \
    }                                                                     \
  }

#define GET_IRP_GENERIC_BUFFER(Irp, Buffer, CompareSize) \
  GET_IRP_GENERIC_BUFFER_EX(Irp, Buffer, CompareSize, DOKAN_EXIT_NONE, 0, 0)

// GET_IRP_XXX helpers

// Generic type calcul size
#define GENERIC_SIZE_COMPARE(Buffer, BufferLen) \
  (sizeof(*(Buffer)) > (BufferLen))

// Specific type calcul size
#define MOUNTDEV_NAME_SIZE_COMPARE(MountDevName, BufferLen)                   \
  (GENERIC_SIZE_COMPARE(MountDevName, BufferLen) ||                           \
   !DokanCoreValidateMountDevName(                                            \
       (uint32_t)(BufferLen), (uint32_t)FIELD_OFFSET(MOUNTDEV_NAME, Name[0]), \
       (MountDevName)->NameLength))

#define DOKAN_UNICODE_STRING_INTERMEDIATE_SIZE_COMPARE(DokanUnicodeString, \
                                                       BufferLen)          \
  (GENERIC_SIZE_COMPARE(DokanUnicodeString, BufferLen) ||                  \
   (ULONG)(FIELD_OFFSET(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer[0]) +    \
           (DokanUnicodeString)->Length) > (BufferLen) ||                  \
   (ULONG)(FIELD_OFFSET(DOKAN_UNICODE_STRING_INTERMEDIATE, Buffer[0]) +    \
           (DokanUnicodeString)->MaximumLength) > (BufferLen) ||           \
   (DokanUnicodeString)->Length > (DokanUnicodeString)->MaximumLength)

// Exit types in size check failure
#define DOKAN_EXIT_NONE(Irp, Status, InformationSize)

#define DOKAN_EXIT_LEAVE(Irp, Status, InformationSize) \
  (Irp)->IoStatus.Information = InformationSize;       \
  status = Status;                                     \
  __leave;

#define DOKAN_EXIT_BREAK(Irp, Status, InformationSize) \
  (Irp)->IoStatus.Information = InformationSize;       \
  status = Status;                                     \
  break;

#define DOKAN_EXIT_RETURN(Irp, Status, InformationSize) return Status;

// Generic Get DeviceIOControl Buffer from IRP
#define GET_IRP_BUFFER(Irp, Buffer) \
  GET_IRP_GENERIC_BUFFER(Irp, Buffer, GENERIC_SIZE_COMPARE)

#define GET_IRP_BUFFER_OR_LEAVE(Irp, Buffer)                   \
  GET_IRP_GENERIC_BUFFER_EX(Irp, Buffer, GENERIC_SIZE_COMPARE, \
                            DOKAN_EXIT_LEAVE, STATUS_BUFFER_TOO_SMALL, 0)

#define GET_IRP_BUFFER_OR_BREAK(Irp, Buffer)                   \
  GET_IRP_GENERIC_BUFFER_EX(Irp, Buffer, GENERIC_SIZE_COMPARE, \
                            DOKAN_EXIT_BREAK, STATUS_BUFFER_TOO_SMALL, 0)

#define GET_IRP_BUFFER_OR_RETURN(Irp, Buffer)                  \
  GET_IRP_GENERIC_BUFFER_EX(Irp, Buffer, GENERIC_SIZE_COMPARE, \
                            DOKAN_EXIT_RETURN, STATUS_BUFFER_TOO_SMALL, 0)

// Variations of Get DeviceIOControl for input buffer with a size check.
// DOKAN_UNICODE_STRING_INTERMEDIATE
#define GET_IRP_UNICODE_STRING_INTERMEDIATE_OR_RETURN(Irp, Buffer)          \
  GET_IRP_GENERIC_BUFFER_EX(Irp, Buffer,                                    \
                            DOKAN_UNICODE_STRING_INTERMEDIATE_SIZE_COMPARE, \
                            DOKAN_EXIT_RETURN, STATUS_BUFFER_TOO_SMALL, 0)

// MOUNTDEV_NAME
#define GET_IRP_MOUNTDEV_NAME_OR_BREAK(Irp, Buffer)                  \
  GET_IRP_GENERIC_BUFFER_EX(Irp, Buffer, MOUNTDEV_NAME_SIZE_COMPARE, \
                            DOKAN_EXIT_BREAK, STATUS_BUFFER_TOO_SMALL, 0)

// Checks the expectation that the output buffer provided with the given IRP is
// at least the given size in bytes.
//
// If the buffer is large enough, this function sets the IRP's Information
// value to the passed-in Size value, sets that many bytes in the buffer to 0,
// and returns the buffer.
//
// If the buffer is NULL, this function sets the IRP's Information value to 0
// and returns NULL. If the buffer is too small, this function sets the IRP's
// Information value to Size if SetInformationOnFailure is TRUE (or 0 otherwise)
// and returns NULL (some use cases call for the Information to be the actual
// reserved size, and some call for it to be the requested size, which are only
// different values when it fails).
PVOID PrepareOutputWithSize(_Inout_ PIRP Irp, _In_ ULONG Size,
                            _In_ BOOLEAN SetInformationOnFailure);

// Helper that supports the PREPARE_OUTPUT macro without causing an
// assignment-in-conditional at call sites.
inline BOOLEAN PrepareOutputHelper(_Inout_ PIRP Irp,
                                   _Out_ VOID** Buffer,
                                   _In_ ULONG Size,
                                   _In_ BOOLEAN SetInformationOnFailure) {
  *Buffer = PrepareOutputWithSize(Irp, Size, SetInformationOnFailure);
  return *Buffer != NULL;
}

// Helper to make PrepareOutputWithSize calls simpler by using the local scope's
// knowledge of the actual Buffer type.
#define PREPARE_OUTPUT(Irp, Buffer, SetInformationOnFailure)                   \
   PrepareOutputHelper((Irp), &(Buffer), sizeof(*Buffer),                      \
                       (SetInformationOnFailure))

// Checks if the output buffer for the given IRP is large enough to fit the
// given additional number of bytes, beyond the initial reservation already done
// by PrepareOutputWithSize or similar.
//
// If the buffer is large enough, this function adds AdditionalSize to the IRP's
// Information value, sets the additional bytes in the buffer to 0, and returns
// TRUE.
//
// If the buffer is too small, this function's only effect is to optionally
// increase the IRP's Information value, if UpdateInformationOnFailure is TRUE.
BOOLEAN ExtendOutputBufferBySize(_Inout_ PIRP Irp, _In_ ULONG AdditionalSize,
                                 _In_ BOOLEAN UpdateInformationOnFailure);

// Given an IRP that is returning a struct ending with a variable-sized string,
// i.e.
//
// struct {
//   ... fixed-size stuff ...
//   WCHAR Dest[1];
// } StructType;
//
// This function populates Dest using the content from Str, leaving the rest of
// the struct intact. It does not automatically null-terminate Dest if Str is
// not null-terminated. This function must only be used once for a given Dest
// address.
//
// As a prerequisite, the IRP's output buffer must have been prepared for the
// fixed size portion of the struct, via a call like
// PrepareOutputWithSize(Irp, sizeof(StructType), ...);
//
// This function extends the output buffer if necessary, as if by
// ExtendOutputBufferBySize, returning FALSE if it fails. If extending the
// buffer succeeds, this function populates Dest from Str->Buffer.
//
// The FillSpaceWithPartialString flag enables the less frequently desired
// behavior of copying the max possible amount of the string when the output
// buffer can't fit the whole thing. A partial copy still counts as "failure"
// for the return value and the updating of the Information value.
BOOLEAN AppendVarSizeOutputString(_Inout_ PIRP Irp, _Inout_ PVOID Dest,
                                  _In_ const UNICODE_STRING* Str,
                                  _In_ BOOLEAN UpdateInformationOnFailure,
                                  _In_ BOOLEAN FillSpaceWithPartialString);

#endif
