/*
  Dokan : user-mode file system library for Windows

  Copyright (C) 2018 - 2025 Google, Inc.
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

NTSTATUS
DokanExceptionFilter(__in PIRP Irp, __in PEXCEPTION_POINTERS ExceptionPointer) {
  UNREFERENCED_PARAMETER(Irp);

  NTSTATUS status = EXCEPTION_CONTINUE_SEARCH;
  NTSTATUS exceptionCode;
  PEXCEPTION_RECORD exceptRecord;

  exceptRecord = ExceptionPointer->ExceptionRecord;
  exceptionCode = exceptRecord->ExceptionCode;

  DbgPrint("-------------------------------------------------------------\n");
  DbgPrint("Exception happends in Dokan (code %xh):\n", exceptionCode);
  DbgPrint(".exr %p;.cxr %p;\n", ExceptionPointer->ExceptionRecord,
           ExceptionPointer->ContextRecord);
  DbgPrint("-------------------------------------------------------------\n");

  if (FsRtlIsNtstatusExpected(exceptionCode)) {
    //
    // If the exception is expected execute our handler
    //

    DbgPrint("DokanExceptionFilter: Catching exception %xh\n", exceptionCode);

    status = EXCEPTION_EXECUTE_HANDLER;

  } else {
    //
    // Continue search for an higher level exception handler
    //

    DbgPrint("DokanExceptionFilter: Passing on exception %#x\n", exceptionCode);

    status = EXCEPTION_CONTINUE_SEARCH;
  }

  return status;
}

NTSTATUS
DokanExceptionHandler(__in PDEVICE_OBJECT DeviceObject, __in PIRP Irp,
                      __in NTSTATUS ExceptionCode) {
  NTSTATUS status = ExceptionCode;

  if (Irp == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  if (DeviceObject == NULL) {
    status = STATUS_INVALID_PARAMETER;
  } else if (DeviceObject->DeviceExtension != NULL) {
    FSD_IDENTIFIER_TYPE deviceType =
        GetIdentifierType(DeviceObject->DeviceExtension);
    if (deviceType == VCB) {
      PDokanVCB vcb = (PDokanVCB)DeviceObject->DeviceExtension;
      if (IsUnmountPendingVcb(vcb)) {
        status = STATUS_NO_SUCH_DEVICE;
      }
    } else if (deviceType != DGL && deviceType != DCB) {
      status = STATUS_INVALID_PARAMETER;
    }
  } else {
    // FsDiskDeviceObject and FsCdDeviceObject have no DeviceExtension;
    // preserve ExceptionCode for those control devices.
    PDEVICE_OBJECT globalDev = (PDEVICE_OBJECT)ReadPointerAcquire(
        (PVOID const volatile *)&g_DokanGlobalDeviceObject);
    PDOKAN_GLOBAL dokanGlobal =
        (globalDev != NULL) ? (PDOKAN_GLOBAL)globalDev->DeviceExtension : NULL;
    if (dokanGlobal == NULL ||
        (DeviceObject != dokanGlobal->FsDiskDeviceObject &&
         DeviceObject != dokanGlobal->FsCdDeviceObject)) {
      status = STATUS_INVALID_PARAMETER;
    }
  }

  if (status == STATUS_PENDING) {
    return status;
  }

  Irp->IoStatus.Information = 0;
  DokanCompleteIrpRequest(Irp, status);
  return status;
}
