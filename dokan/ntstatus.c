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

#include "dokani.h"

#ifndef FACILITY_NTWIN32
#define FACILITY_NTWIN32 0x7
#endif

NTSTATUS DOKANAPI DokanNtStatusFromWin32(DWORD Error) {
  switch (Error) {
#include "ntstatus.i"
  default:
    DbgPrintW(L"DokanNtStatusFromWin32 - Unknown Win32 error code %lu\n",
              Error);
    // NO_ERROR (ERROR_SUCCESS, 0) is already mapped to STATUS_SUCCESS in
    // ntstatus.i, so Error <= 0xFFFFu covers unmapped codes in 1..0xFFFF.
    if (Error <= 0xFFFFu) {
#if defined(NTSTATUS_FROM_WIN32) || defined(INLINE_NTSTATUS_FROM_WIN32)
      return NTSTATUS_FROM_WIN32(Error);
#else
      return (NTSTATUS)(Error | ((ULONG)FACILITY_NTWIN32 << 16) | 0xC0000000u);
#endif
    }
    return STATUS_UNSUCCESSFUL;
  }
}
