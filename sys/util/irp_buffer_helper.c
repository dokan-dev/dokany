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

#include "../core/irp_math.h"
#include "../dokan.h"
#include "irp_buffer_helper.h"

ULONG GetProvidedInputSize(_In_ PIRP Irp) {
  PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
  switch (irpSp->MajorFunction) {
    case IRP_MJ_DEVICE_CONTROL:
      return irpSp->Parameters.DeviceIoControl.InputBufferLength;
    case IRP_MJ_FILE_SYSTEM_CONTROL:
      return irpSp->Parameters.FileSystemControl.InputBufferLength;
    default:
      return 0;
  }
}

ULONG GetProvidedOutputSize(_In_ PIRP Irp) {
  PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);
  switch (irpSp->MajorFunction) {
    case IRP_MJ_DEVICE_CONTROL:
      return irpSp->Parameters.DeviceIoControl.OutputBufferLength;
    case IRP_MJ_DIRECTORY_CONTROL:
      return irpSp->Parameters.QueryDirectory.Length;
    case IRP_MJ_FILE_SYSTEM_CONTROL:
      return irpSp->Parameters.FileSystemControl.OutputBufferLength;
    case IRP_MJ_QUERY_INFORMATION:
      return irpSp->Parameters.QueryFile.Length;
    case IRP_MJ_QUERY_SECURITY:
      return irpSp->Parameters.QuerySecurity.Length;
    case IRP_MJ_QUERY_VOLUME_INFORMATION:
      return irpSp->Parameters.QueryVolume.Length;
    default:
      return 0;
  }
}

_IRQL_requires_max_(DISPATCH_LEVEL) _Must_inspect_result_ NTSTATUS
    DokanMapSingleMdl(_In_opt_ PMDL Mdl, _In_ ULONG RequiredLength,
                      _Outptr_result_nullonfailure_ PVOID *OutAddress) {
  *OutAddress = NULL;
  if (Mdl == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  if (!DokanHasSingleMdlSpan(Mdl, RequiredLength)) {
    return STATUS_INVALID_PARAMETER;
  }
  PVOID mapped = MmGetSystemAddressForMdlNormalSafe(Mdl);
  if (mapped == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  *OutAddress = mapped;
  return STATUS_SUCCESS;
}

static PVOID MapSingleOutputMdl(_In_ PIRP Irp) {
  PVOID mapped = NULL;
  if (!NT_SUCCESS(DokanMapSingleMdl(Irp->MdlAddress, GetProvidedOutputSize(Irp),
                                    &mapped))) {
    return NULL;
  }
  return mapped;
}

static PVOID GetIoControlInputBuffer(_In_ PIRP Irp, _In_ ULONG ControlCode,
                                     _In_opt_ PVOID Type3InputBuffer) {
  if (METHOD_FROM_CTL_CODE(ControlCode) == METHOD_NEITHER) {
    // Raw METHOD_NEITHER pointers are unpinned and cannot be safely
    // dereferenced outside caller-scoped SEH; only KernelMode callers (such as
    // MUP IOCTL_REDIR_QUERY_PATH*) are permitted here.
    if (Irp->RequestorMode != KernelMode) {
      return NULL;
    }
    return Type3InputBuffer;
  }
  return Irp->AssociatedIrp.SystemBuffer;
}

static PVOID GetIoControlOutputBuffer(_In_ PIRP Irp, _In_ ULONG ControlCode) {
  switch (METHOD_FROM_CTL_CODE(ControlCode)) {
    case METHOD_BUFFERED:
      return Irp->AssociatedIrp.SystemBuffer;
    case METHOD_OUT_DIRECT:
      return MapSingleOutputMdl(Irp);
    case METHOD_NEITHER:
      // Raw METHOD_NEITHER pointers are unpinned and cannot be safely
      // dereferenced outside caller-scoped SEH; only KernelMode callers (such
      // as MUP IOCTL_REDIR_QUERY_PATH*) are permitted here.
      if (Irp->RequestorMode != KernelMode) {
        return NULL;
      }
      return Irp->UserBuffer;
    default:
      // METHOD_IN_DIRECT uses MdlAddress as an additional input buffer.
      return NULL;
  }
}

PVOID GetInputBuffer(_In_ PIRP Irp) {
  PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);

  switch (irpSp->MajorFunction) {
    case IRP_MJ_DEVICE_CONTROL:
      return GetIoControlInputBuffer(
          Irp, irpSp->Parameters.DeviceIoControl.IoControlCode,
          irpSp->Parameters.DeviceIoControl.Type3InputBuffer);
    case IRP_MJ_FILE_SYSTEM_CONTROL:
      return GetIoControlInputBuffer(
          Irp, irpSp->Parameters.FileSystemControl.FsControlCode,
          irpSp->Parameters.FileSystemControl.Type3InputBuffer);
    default:
      return Irp->AssociatedIrp.SystemBuffer;
  }
}

PVOID GetOutputBuffer(_In_ PIRP Irp) {
  PIO_STACK_LOCATION irpSp = IoGetCurrentIrpStackLocation(Irp);

  switch (irpSp->MajorFunction) {
    case IRP_MJ_DEVICE_CONTROL:
      return GetIoControlOutputBuffer(
          Irp, irpSp->Parameters.DeviceIoControl.IoControlCode);
    case IRP_MJ_FILE_SYSTEM_CONTROL:
      return GetIoControlOutputBuffer(
          Irp, irpSp->Parameters.FileSystemControl.FsControlCode);
    case IRP_MJ_QUERY_SECURITY:
      if (Irp->RequestorMode != KernelMode) {
        return NULL;
      }
      return Irp->UserBuffer;
    case IRP_MJ_DIRECTORY_CONTROL:
      if (Irp->MdlAddress != NULL) {
        return MapSingleOutputMdl(Irp);
      }
      if (Irp->RequestorMode != KernelMode) {
        return NULL;
      }
      return Irp->UserBuffer;
    default:
      return Irp->AssociatedIrp.SystemBuffer;
  }
}

PVOID PrepareOutputWithSize(_Inout_ PIRP Irp, _In_ ULONG Size,
                            _In_ BOOLEAN SetInformationOnFailure) {
  PCHAR buffer = GetOutputBuffer(Irp);
  ULONG providedSize = GetProvidedOutputSize(Irp);
  if (buffer == NULL) {
    Irp->IoStatus.Information = 0;
    return NULL;
  }
  if (providedSize < Size) {
    Irp->IoStatus.Information = SetInformationOnFailure ? Size : 0;
    return NULL;
  }
  RtlZeroMemory(buffer, Size);
  Irp->IoStatus.Information = Size;
  return buffer;
}

BOOLEAN ExtendOutputBufferBySize(_Inout_ PIRP Irp, _In_ ULONG AdditionalSize,
                                 _In_ BOOLEAN UpdateInformationOnFailure) {
  PCHAR buffer = GetOutputBuffer(Irp);
  ULONG providedSize = GetProvidedOutputSize(Irp);
  ULONG_PTR usedSize = Irp->IoStatus.Information;
  if (buffer == NULL) {
    // This is really misuse of the function.
    return FALSE;
  }
  size_t newUsedSize = usedSize;
  if (!DokanCoreCalcExtendOutput(providedSize, usedSize, AdditionalSize,
                                 &newUsedSize)) {
    if (UpdateInformationOnFailure) {
      Irp->IoStatus.Information = newUsedSize;
    }
    return FALSE;
  }
  RtlZeroMemory(buffer + usedSize, AdditionalSize);
  Irp->IoStatus.Information = newUsedSize;
  return TRUE;
}

BOOLEAN AppendVarSizeOutputString(_Inout_ PIRP Irp, _Inout_ PVOID Dest,
                                  _In_ const UNICODE_STRING* Str,
                                  _In_ BOOLEAN UpdateInformationOnFailure,
                                  _In_ BOOLEAN FillSpaceWithPartialString) {
  PCHAR buffer = GetOutputBuffer(Irp);
  ULONG_PTR allocatedSize = Irp->IoStatus.Information;
  if (buffer == NULL || (PCHAR)Dest < buffer ||
      (PCHAR)Dest > buffer + allocatedSize) {
    // This is misuse of the function.
    return FALSE;
  }
  ULONG providedSize = GetProvidedOutputSize(Irp);
  size_t destOffset = (size_t)((PCHAR)Dest - buffer);
  size_t copySize = 0;
  size_t newInformation = allocatedSize;
  BOOLEAN fits = (BOOLEAN)DokanCorePlanUtf16Append(
      providedSize, allocatedSize, destOffset, Str->Length,
      UpdateInformationOnFailure != FALSE, FillSpaceWithPartialString != FALSE,
      &copySize, &newInformation);
  Irp->IoStatus.Information = newInformation;
  if (copySize > 0) {
    RtlCopyMemory(Dest, Str->Buffer, copySize);
  }
  return fits;
}
