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

#ifndef STR_H_
#define STR_H_

#include <ntifs.h>

// Global string resources
extern const UNICODE_STRING g_DosDevicesPrefix;
extern const UNICODE_STRING g_VolumeGuidPrefix;
extern const UNICODE_STRING g_ObjectManagerPrefix;
extern const UNICODE_STRING g_EmptyUnicodeString;

// Returns a non-NULL UNICODE_STRING with a valid Buffer suitable for %wZ
// formatting (substituting g_EmptyUnicodeString when Str is NULL or empty).
static inline const UNICODE_STRING *DokanSafeLogUnicodeString(
    _In_opt_ const UNICODE_STRING *Str) {
  if (Str == NULL || Str->Buffer == NULL || Str->Length == 0) {
    return &g_EmptyUnicodeString;
  }
  return Str;
}

// Duplicates the given NUL-terminated string into a new NUL-terminated
// UNICODE_STRING (MaximumLength = Length + sizeof(WCHAR) <= 65534). Returns
// NULL if String is NULL, exceeds 32766 WCHARs (excluding NUL), or allocation
// fails.
_Ret_maybenull_ PUNICODE_STRING
DokanAllocateUnicodeString(_In_opt_z_ PCWSTR String);

// Free UNICODE_STRING allocated with DokanAllocateUnicodeString.
VOID DokanFreeUnicodeString(__in_opt PUNICODE_STRING UnicodeString);

// Frees UnicodeString->Buffer (if non-NULL) and resets Length, MaximumLength,
// and Buffer to zero without freeing the UNICODE_STRING struct itself.
VOID DokanResetUnicodeString(_Inout_opt_ PUNICODE_STRING UnicodeString);

// Allocates a new UNICODE_STRING and then deep copies the given one into it.
// Returns NULL if `Src` is NULL, malformed, exceeds 65532 bytes, or allocation
// fails. When `Src->Length == 0` (and `Src` is well-formed), returns a non-NULL
// UNICODE_STRING with `Buffer == NULL` (safely freed by
// DokanFreeUnicodeString).
_Ret_maybenull_ PUNICODE_STRING
DokanAllocDuplicateString(_In_opt_ const UNICODE_STRING *Src);

// Performs a deep copy of a UNICODE_STRING into an existing destination struct,
// copying only `Src->Length` bytes (never `Src->MaximumLength`) and appending
// a NUL terminator via DokanAllocZero. If `Dest->Buffer` is already allocated,
// replaces it after copying so self-copy (`Dest == Src`) is safe and failure
// leaves `Dest` unchanged. Returns FALSE if `Dest` or `Src` is NULL,
// `Src->Length` is odd, `Src->Length > Src->MaximumLength`,
// `Src->Length > 65532` (no room for NUL in USHORT MaximumLength),
// `Src->MaximumLength > 0 && Src->Buffer == NULL`, or allocation fails. When
// `Src->Length == 0` (and `Src` is well-formed), resets `Dest` to
// `{0, 0, NULL}` (freeing any prior `Dest->Buffer`) without allocating.
BOOLEAN DokanDuplicateUnicodeString(_Inout_opt_ PUNICODE_STRING Dest,
                                    _In_opt_ const UNICODE_STRING *Src);

// Copies a NUL-terminated wide string into an existing UNICODE_STRING using a
// NUL-terminated DokanAllocZero buffer. NULL or empty `Source` resets `Dest` to
// `{0, 0, NULL}` without allocating. Returns STATUS_NAME_TOO_LONG if `Source`
// exceeds 32766 WCHARs (excluding NUL), STATUS_INSUFFICIENT_RESOURCES on OOM,
// or STATUS_INVALID_PARAMETER if `Dest` is NULL; failure leaves `Dest`
// unchanged.
_Must_inspect_result_ NTSTATUS DokanCopyWideStringToUnicodeString(
    _Inout_opt_ PUNICODE_STRING Dest, _In_opt_z_ PCWSTR Source);

// Wraps the given raw string as a UNICODE_STRING with no copying.
inline UNICODE_STRING DokanWrapUnicodeString(__in WCHAR* Buffer,
                                             __in USHORT Length) {
  UNICODE_STRING result;
  result.Buffer = Buffer;
  result.Length = Length;
  result.MaximumLength = Length;
  return result;
}

// Return Char position in Unicode String if exist.
LONG DokanSearchUnicodeStringChar(__in PUNICODE_STRING UnicodeString,
                                  __in WCHAR Char);

// Return Char position in String if exist.
LONG DokanSearchStringChar(__in PWCHAR String, __in ULONG Length,
                           __in WCHAR Char);

// Check if the string start with the Prefix.
BOOLEAN StartsWith(__in const UNICODE_STRING* Str,
                   __in const UNICODE_STRING* Prefix);

// Returns TRUE if the given string starts with "\DosDevices\".
BOOLEAN StartsWithDosDevicesPrefix(__in const UNICODE_STRING* Str);

// Returns TRUE if the given string starts with "\??\Volume{".
BOOLEAN StartsWithVolumeGuidPrefix(__in const UNICODE_STRING* Str);

// Returns TRUE if the given string is in the form "\DosDevices\C:" with any
// drive letter.
BOOLEAN IsMountPointDriveLetter(__in const UNICODE_STRING* MountPoint);

// Validates and normalizes a counted UTF-16 mount point into a newly allocated
// NUL-terminated buffer (free with DokanFree), writing the normalized WCHAR
// count (excluding NUL, <= 32766) to OutChars when non-NULL:
// - "" (when AllowEmpty is TRUE) -> "" (2-byte NUL-terminated buffer)
// - "X", "X:", or "X:\" (ASCII letter) -> "\DosDevices\X:" (uppercased)
// - directory paths matching "<ASCII letter>:\<subpath>" (with no ".."
//   segments) -> "\DosDevices\<RawMountPoint>"
// Returns STATUS_NAME_TOO_LONG if RawBytes exceeds
// DOKAN_CORE_MAX_RAW_MOUNT_POINT_BYTES (32754 WCHARs),
// STATUS_INSUFFICIENT_RESOURCES on allocation failure, or
// STATUS_INVALID_PARAMETER for malformed inputs.
_Must_inspect_result_ NTSTATUS DokanAllocNormalizedMountPointCounted(
    _In_reads_bytes_opt_(RawBytes) const WCHAR *RawMountPoint,
    _In_ SIZE_T RawBytes, _In_ BOOLEAN AllowEmpty,
    _Outptr_result_nullonfailure_ PWCHAR *OutNormalized,
    _Out_opt_ PSIZE_T OutChars);

// NUL-terminated wrapper around DokanAllocNormalizedMountPointCounted with
// AllowEmpty = TRUE.
_Must_inspect_result_ NTSTATUS DokanAllocNormalizedMountPoint(
    _In_opt_z_ PCWSTR RawMountPoint,
    _Outptr_result_nullonfailure_ PWCHAR *OutNormalized,
    _Out_opt_ PSIZE_T OutChars);

// Replace the Prefix if present by the NewPrefix in the UNICODE_STRING Str.
// With HasPrefix enabled, the function will fail if Prefix is not present.
PUNICODE_STRING ChangePrefix(const UNICODE_STRING* Str,
                             const UNICODE_STRING* Prefix, BOOLEAN HasPrefix,
                             const UNICODE_STRING* NewPrefix);

#endif  // STR_H_
