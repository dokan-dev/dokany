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

#include "../core/path_rules.h"
#include "../dokan.h"
#include "str.h"

const UNICODE_STRING g_DosDevicesPrefix =
    RTL_CONSTANT_STRING(L"\\DosDevices\\");
const UNICODE_STRING g_VolumeGuidPrefix =
    RTL_CONSTANT_STRING(L"\\??\\Volume{");
const UNICODE_STRING g_ObjectManagerPrefix =
    RTL_CONSTANT_STRING(L"\\??\\");
const UNICODE_STRING g_EmptyUnicodeString = RTL_CONSTANT_STRING(L"");

// Pin the NUL-terminated UNICODE_STRING bounds so (cch + 1) * sizeof(WCHAR)
// never overflows USHORT MaximumLength.
_Static_assert(NTSTRSAFE_UNICODE_STRING_MAX_CCH == 32767u,
               "Unexpected NTSTRSAFE_UNICODE_STRING_MAX_CCH");
_Static_assert(DOKAN_CORE_MAX_NUL_TERM_UTF16_CHARS ==
                   NTSTRSAFE_UNICODE_STRING_MAX_CCH - 1u,
               "DOKAN_CORE_MAX_NUL_TERM_UTF16_CHARS must fit NUL in USHORT");
_Static_assert(DOKAN_CORE_MAX_NUL_TERM_UTF16_BYTES ==
                   DOKAN_CORE_MAX_NUL_TERM_UTF16_CHARS * sizeof(WCHAR),
               "DOKAN_CORE_MAX_NUL_TERM_UTF16_BYTES drift");
_Static_assert(DOKAN_CORE_MAX_NUL_TERM_UTF16_BYTES + sizeof(WCHAR) == 65534u &&
                   DOKAN_CORE_MAX_NUL_TERM_UTF16_BYTES + sizeof(WCHAR) <=
                       MAXUSHORT,
               "NUL-terminated UNICODE_STRING MaximumLength overflows USHORT");
_Static_assert(DOKAN_CORE_DOS_DEVICES_PREFIX_CHARS * sizeof(WCHAR) ==
                   sizeof(L"\\DosDevices\\") - sizeof(WCHAR),
               "DOKAN_CORE_DOS_DEVICES_PREFIX_CHARS drift");

_Ret_maybenull_ PUNICODE_STRING
DokanAllocateUnicodeString(_In_opt_z_ PCWSTR String) {
  if (String == NULL) {
    return NULL;
  }

  // Pass NTSTRSAFE_UNICODE_STRING_MAX_CCH (32767, including NUL) rather than
  // +1 so cch <= 32766 and (cch + 1) * sizeof(WCHAR) <= 65534 fits in USHORT
  // MaximumLength with its terminating NUL.
  SIZE_T cch = 0;
  NTSTATUS status =
      RtlStringCchLengthW(String, NTSTRSAFE_UNICODE_STRING_MAX_CCH, &cch);
  if (!NT_SUCCESS(status)) {
    DOKAN_LOG("Invalid string size received.");
    return NULL;
  }

  const SIZE_T copyBytes = cch * sizeof(WCHAR);
  const SIZE_T allocBytes = (cch + 1u) * sizeof(WCHAR);
  PUNICODE_STRING unicode = DokanAllocZero(sizeof(UNICODE_STRING));
  if (unicode == NULL) {
    return NULL;
  }

  PWSTR buffer = DokanAllocZero(allocBytes);
  if (buffer == NULL) {
    DokanFree(unicode);
    return NULL;
  }
  if (copyBytes > 0) {
    RtlCopyMemory(buffer, String, copyBytes);
  }
  unicode->Length = (USHORT)copyBytes;
  unicode->MaximumLength = (USHORT)allocBytes;
  unicode->Buffer = buffer;
  return unicode;
}

VOID DokanFreeUnicodeString(__in_opt PUNICODE_STRING UnicodeString) {
  if (UnicodeString != NULL) {
    if (UnicodeString->Buffer != NULL) {
      DokanFree(UnicodeString->Buffer);
    }
    DokanFree(UnicodeString);
  }
}

VOID DokanResetUnicodeString(_Inout_opt_ PUNICODE_STRING UnicodeString) {
  if (UnicodeString == NULL) {
    return;
  }
  PWSTR oldBuffer = UnicodeString->Buffer;
  UnicodeString->Buffer = NULL;
  UnicodeString->Length = 0;
  UnicodeString->MaximumLength = 0;
  if (oldBuffer != NULL) {
    DokanFree(oldBuffer);
  }
}

static BOOLEAN CopyCountedWideToUnicodeString(
    _Inout_ PUNICODE_STRING Dest, _In_reads_bytes_(CopyBytes) PCWSTR Source,
    _In_ _In_range_(2, DOKAN_CORE_MAX_NUL_TERM_UTF16_BYTES) USHORT CopyBytes) {
  const USHORT allocBytes = (USHORT)(CopyBytes + sizeof(WCHAR));
  PWSTR newBuffer = DokanAllocZero(allocBytes);
  if (newBuffer == NULL) {
    return FALSE;
  }
  RtlCopyMemory(newBuffer, Source, CopyBytes);
  PWSTR oldBuffer = Dest->Buffer;
  Dest->Buffer = newBuffer;
  Dest->Length = CopyBytes;
  Dest->MaximumLength = allocBytes;
  if (oldBuffer != NULL) {
    DokanFree(oldBuffer);
  }
  return TRUE;
}

_Ret_maybenull_ PUNICODE_STRING
DokanAllocDuplicateString(_In_opt_ const UNICODE_STRING *Src) {
  if (Src == NULL) {
    return NULL;
  }
  PUNICODE_STRING result = DokanAllocZero(sizeof(UNICODE_STRING));
  if (!result) {
    return NULL;
  }
  if (!DokanDuplicateUnicodeString(result, Src)) {
    DokanFree(result);
    return NULL;
  }
  return result;
}

BOOLEAN DokanDuplicateUnicodeString(_Inout_opt_ PUNICODE_STRING Dest,
                                    _In_opt_ const UNICODE_STRING *Src) {
  if (Dest == NULL || Src == NULL || (Src->Length % sizeof(WCHAR)) != 0 ||
      Src->Length > Src->MaximumLength ||
      Src->Length > DOKAN_CORE_MAX_NUL_TERM_UTF16_BYTES ||
      (Src->MaximumLength > 0 && Src->Buffer == NULL)) {
    return FALSE;
  }

  if (Src->Length == 0) {
    DokanResetUnicodeString(Dest);
    return TRUE;
  }

  return CopyCountedWideToUnicodeString(Dest, Src->Buffer, Src->Length);
}

_Must_inspect_result_ NTSTATUS DokanCopyWideStringToUnicodeString(
    _Inout_opt_ PUNICODE_STRING Dest, _In_opt_z_ PCWSTR Source) {
  if (Dest == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  if (Source == NULL || Source[0] == L'\0') {
    DokanResetUnicodeString(Dest);
    return STATUS_SUCCESS;
  }

  SIZE_T cch = 0;
  NTSTATUS status =
      RtlStringCchLengthW(Source, NTSTRSAFE_UNICODE_STRING_MAX_CCH, &cch);
  if (!NT_SUCCESS(status)) {
    return STATUS_NAME_TOO_LONG;
  }
  if (!CopyCountedWideToUnicodeString(Dest, Source,
                                      (USHORT)(cch * sizeof(WCHAR)))) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }
  return STATUS_SUCCESS;
}

BOOLEAN StartsWith(__in const UNICODE_STRING* Str,
                   __in const UNICODE_STRING* Prefix) {
  if (Prefix == NULL || Prefix->Length == 0) {
    return TRUE;
  }

  if (Str == NULL) {
    return FALSE;
  }

  return (BOOLEAN)DokanCoreStartsWithUtf16(
      (const uint16_t *)Str->Buffer, Str->Length,
      (const uint16_t *)Prefix->Buffer, Prefix->Length);
}

BOOLEAN StartsWithDosDevicesPrefix(__in const UNICODE_STRING* Str) {
  return StartsWith(Str, &g_DosDevicesPrefix);
}

BOOLEAN StartsWithVolumeGuidPrefix(__in const UNICODE_STRING* Str) {
  return StartsWith(Str, &g_VolumeGuidPrefix);
}

static BOOLEAN IsWellFormedUnicodeString(__in const UNICODE_STRING *Str) {
  return (BOOLEAN)((Str->Length % sizeof(WCHAR)) == 0 &&
                   (Str->Length == 0 || Str->Buffer != NULL));
}

PUNICODE_STRING ChangePrefix(const UNICODE_STRING* Str,
                             const UNICODE_STRING* Prefix, BOOLEAN HasPrefix,
                             const UNICODE_STRING* NewPrefix) {
  if (Str == NULL || NewPrefix == NULL) {
    return NULL;
  }

  const uint16_t *prefixBuf = NULL;
  size_t prefixLen = 0;
  if (Prefix != NULL) {
    prefixBuf = (const uint16_t *)Prefix->Buffer;
    prefixLen = Prefix->Length;
  }

  size_t stripBytes = 0;
  size_t resultBytes = 0;
  if (!DokanCorePlanChangePrefix(
          (const uint16_t *)Str->Buffer, Str->Length, prefixBuf, prefixLen,
          HasPrefix != FALSE, (const uint16_t *)NewPrefix->Buffer,
          NewPrefix->Length, &stripBytes, &resultBytes)) {
    if (HasPrefix && Prefix != NULL && IsWellFormedUnicodeString(Str) &&
        IsWellFormedUnicodeString(Prefix) && !StartsWith(Str, Prefix)) {
      DOKAN_LOG_("\"%wZ\" do not start with Prefix \"%wZ\"", Str, Prefix);
    }
    return NULL;
  }

  PUNICODE_STRING newStr = DokanAllocZero(sizeof(UNICODE_STRING));
  if (!newStr) {
    DOKAN_LOG("Failed to allocate unicode_string");
    return NULL;
  }

  const SIZE_T allocBytes = resultBytes + sizeof(WCHAR);
  USHORT maxLength = (USHORT)resultBytes;
  if (allocBytes <= MAXUSHORT) {
    maxLength = (USHORT)allocBytes;
  }
  newStr->Length = 0;
  newStr->MaximumLength = maxLength;
  newStr->Buffer = DokanAllocZero(allocBytes);
  if (!newStr->Buffer) {
    DOKAN_LOG("Failed to allocate unicode_string buffer");
    DokanFree(newStr);
    return NULL;
  }

  NTSTATUS status = STATUS_SUCCESS;
  if (NewPrefix->Length > 0) {
    status = RtlUnicodeStringCopy(newStr, NewPrefix);
  }
  if (NT_SUCCESS(status) && Str->Length > stripBytes) {
    UNICODE_STRING strAfterPrefix =
        DokanWrapUnicodeString((PWCHAR)((PCHAR)Str->Buffer + stripBytes),
                               (USHORT)(Str->Length - stripBytes));
    status = RtlUnicodeStringCat(newStr, &strAfterPrefix);
  }
  if (!NT_SUCCESS(status)) {
    DokanFreeUnicodeString(newStr);
    return NULL;
  }
  return newStr;
}

BOOLEAN IsMountPointDriveLetter(__in const UNICODE_STRING* MountPoint) {
  if (MountPoint == NULL) {
    return FALSE;
  }
  return (BOOLEAN)DokanCoreIsMountPointDriveLetter(
      (const uint16_t *)MountPoint->Buffer, MountPoint->Length);
}

_Must_inspect_result_ NTSTATUS DokanAllocNormalizedMountPointCounted(
    _In_reads_bytes_opt_(RawBytes) const WCHAR *RawMountPoint,
    _In_ SIZE_T RawBytes, _In_ BOOLEAN AllowEmpty,
    _Outptr_result_nullonfailure_ PWCHAR *OutNormalized,
    _Out_opt_ PSIZE_T OutChars) {
  *OutNormalized = NULL;
  if (OutChars != NULL) {
    *OutChars = 0;
  }
  if ((RawBytes % sizeof(WCHAR)) != 0 ||
      (RawBytes > 0 && RawMountPoint == NULL)) {
    return STATUS_INVALID_PARAMETER;
  }
  if (RawBytes > DOKAN_CORE_MAX_RAW_MOUNT_POINT_BYTES) {
    return STATUS_NAME_TOO_LONG;
  }

  size_t normUnits = 0;
  if (!DokanCorePlanNormalizeMountPoint(
          (const uint16_t *)RawMountPoint, RawBytes, AllowEmpty != FALSE,
          /*strict_dir_syntax=*/true, &normUnits, NULL)) {
    return STATUS_INVALID_PARAMETER;
  }

  const SIZE_T capUnits = normUnits + 1u;
  PWCHAR buf = DokanAllocZero(capUnits * sizeof(WCHAR));
  if (buf == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  size_t writtenUnits = 0;
  if (!DokanCoreNormalizeMountPoint((const uint16_t *)RawMountPoint, RawBytes,
                                    AllowEmpty != FALSE,
                                    /*strict_dir_syntax=*/true, (uint16_t *)buf,
                                    capUnits, &writtenUnits, NULL)) {
    DokanFree(buf);
    return STATUS_INVALID_PARAMETER;
  }

  *OutNormalized = buf;
  if (OutChars != NULL) {
    *OutChars = writtenUnits;
  }
  return STATUS_SUCCESS;
}

_Must_inspect_result_ NTSTATUS DokanAllocNormalizedMountPoint(
    _In_opt_z_ PCWSTR RawMountPoint,
    _Outptr_result_nullonfailure_ PWCHAR *OutNormalized,
    _Out_opt_ PSIZE_T OutChars) {
  *OutNormalized = NULL;
  if (OutChars != NULL) {
    *OutChars = 0;
  }
  if (RawMountPoint == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  SIZE_T rawChars = 0;
  if (!NT_SUCCESS(RtlStringCchLengthW(
          RawMountPoint, NTSTRSAFE_UNICODE_STRING_MAX_CCH, &rawChars))) {
    return STATUS_NAME_TOO_LONG;
  }
  return DokanAllocNormalizedMountPointCounted(
      RawMountPoint, rawChars * sizeof(WCHAR), /*AllowEmpty=*/TRUE,
      OutNormalized, OutChars);
}

LONG DokanSearchUnicodeStringChar(__in PUNICODE_STRING UnicodeString,
                                  __in WCHAR Char) {
  return DokanSearchStringChar(UnicodeString->Buffer, UnicodeString->Length,
                               Char);
}

LONG DokanSearchStringChar(__in PWCHAR String, __in ULONG Length,
                           __in WCHAR Char) {
  return DokanCoreSearchUtf16Char((const uint16_t *)String, Length,
                                  (uint16_t)Char);
}
