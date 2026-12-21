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

static PVOID MapSingleOutputMdl(_In_ PIRP Irp) {
  PMDL outputMdl = Irp->MdlAddress;
  ULONG providedSize = GetProvidedOutputSize(Irp);
  if (outputMdl == NULL || outputMdl->Next != NULL || providedSize == 0 ||
      MmGetMdlByteCount(outputMdl) < providedSize) {
    return NULL;
  }
  return MmGetSystemAddressForMdlNormalSafe(outputMdl);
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
  if ((PCHAR)Dest < buffer || (PCHAR)Dest > buffer + allocatedSize) {
    // This is misuse of the function.
    return FALSE;
  }
  if (Str->Length == 0) {
    return TRUE;
  }
  ULONG_PTR destOffset = (PCHAR)Dest - buffer;
  ULONG_PTR remainingSize = allocatedSize - destOffset;
  ULONG_PTR copySize = Str->Length;
  if (remainingSize < copySize) {
    ULONG additionalSize = (ULONG)(copySize - remainingSize);
    if (!ExtendOutputBufferBySize(Irp, additionalSize,
                                  UpdateInformationOnFailure)) {
      if (FillSpaceWithPartialString) {
        ULONG providedSize = GetProvidedOutputSize(Irp);
        size_t partialBytes = 0;
        // ExtendOutputBufferBySize already failed, so full fit is unreachable;
        // compute the largest whole UTF-16 prefix that fits, like NTFS.
        BOOLEAN fits = (BOOLEAN)DokanCoreCalcPartialUtf16Copy(
            providedSize, destOffset, Str->Length, &partialBytes);
        ASSERT(!fits);
        DBG_UNREFERENCED_LOCAL_VARIABLE(fits);
        copySize = partialBytes;
        Irp->IoStatus.Information = copySize + destOffset;
      } else {
        return FALSE;
      }
    }
  }
  RtlCopyMemory(Dest, Str->Buffer, copySize);
  return copySize == Str->Length;
}
