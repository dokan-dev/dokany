# Migrating from Dokan 2.x to 3.0

This guide covers the breaking API, ABI, and behavioral changes when upgrading
a C/C++ file system, language binding, or standalone `sys/public.h` wire client
from Dokan 2.x (2.3.1) to Dokan 3.0.0. For the full per-PR history, see
`CHANGELOG.md`.

## Platform, Binaries, and Header Baseline

- **Side-by-side namespace:** Binaries and identifiers use major version 3
  (`dokan3.sys`, `dokan3.dll`, `dokan3.lib`, `dokannp3.dll`, `dokanfuse3.dll`,
  service `Dokan3`, `DokanLibrary3`) and install alongside Dokan 2.x.
- **Supported targets:** 64-bit Windows 10 (1507+) / Windows 11 / Windows
  Server 2016+ on `x64` (including WoW64 `Win32` user-mode DLLs) and `ARM64`.
  Windows 7/8/8.1, 32-bit x86 kernel drivers, `Dokan_x86.msi`, and ARM32 are
  dropped.
- **Standalone header:** `dokan/dokan.h` requires only `<windows.h>` and
  `<ntstatus.h>`. It no longer includes `dokan/fileinfo.h` or `sys/public.h`,
  and the SDK installer ships only `dokan.h` under `include/dokan/` (FUSE
  headers remain under `include/fuse.h` and `include/fuse/`; #1393). It
  preserves a caller-defined `WIN32_NO_STATUS` (including its value) while
  still reading `<ntstatus.h>`, and wraps all public structs in
  `#pragma pack(push, 8)` / `#pragma pack(pop)` (#1729).
- **Export macro:** `_EXPORTING` is renamed to `DOKAN_EXPORTING` so embedding
  DLLs that define `_EXPORTING` still import `dokan3.dll` with
  `__declspec(dllimport)` (#1729).
- **Opaque handle:** `DOKAN_HANDLE` is now
  `typedef struct DOKAN_HANDLE__ *DOKAN_HANDLE;` instead of `VOID *` (#1729).
- **Helper and constant updates (#1729):**
  - Timeout bounds are published as `DOKAN_IRP_TIMEOUT_DEFAULT_MS` (`15000u`),
    `DOKAN_IRP_TIMEOUT_MIN_MS` (`15000u`), and `DOKAN_IRP_TIMEOUT_MAX_MS`
    (`300000u`).
  - Negative `DOKAN_*` return macros are parenthesized, and
    `DOKAN_DRIVE_LETTER_ERROR` (`-2`) is reserved and unused in 3.0.0 (invalid
    mount points return `DOKAN_MOUNT_POINT_ERROR`).
  - `DokanNtStatusFromWin32` maps unmapped Win32 errors in `1..0xFFFF` via
    `NTSTATUS_FROM_WIN32` (round-tripping through `RtlNtStatusToDosError`) and
    values above `0xFFFF` to `STATUS_UNSUCCESSFUL`, instead of
    `STATUS_ACCESS_DENIED`.
  - `DokanNotifyXAttrUpdate` emits `FILE_ACTION_MODIFIED` with
    `FILE_NOTIFY_CHANGE_EA` (`0x00000080`).
  - `DokanMapKernelToUserCreateFileFlags` maps `FILE_OPEN_NO_RECALL` to
    `FILE_FLAG_OPEN_NO_RECALL`; `FILE_SUPERSEDE` remains a lossy mapping to
    `CREATE_ALWAYS`.
  - `DokanWaitForFileSystemClosed(NULL, ...)` returns `WAIT_FAILED` with
    `ERROR_INVALID_HANDLE`. Wait handles from
    `DokanRegisterWaitForFileSystemClosed` (one-shot `WT_EXECUTEONLYONCE`) must
    be unregistered with `DokanUnregisterWaitForFileSystemClosed`, not raw
    `UnregisterWait` or `UnregisterWaitEx`.
  - Zero-argument `DOKANAPI` prototypes specify explicit `(void)` or `(VOID)`
    (#1696, #1730).

## 1. Versioning: `DOKAN_VERSION` vs `DOKAN_DRIVER_VERSION`

Dokan 3.0 separates the SDK release version from the kernel wire-ABI epoch
(#1711, #1731):

- **Packed SDK version (`DOKAN_VERSION`):** `DOKAN_OPTIONS.Version` widens from
  `USHORT` (decimal `231` in 2.3.1) to `ULONG`. Build and inspect versions with
  the cast-free, masked macros (usable in `#if` expressions):
  - `DOKAN_MAKE_VERSION(major, minor, patch)` packs `major` (`0..65535`, bits
    `16..31`), `minor` (`0..255`, bits `8..15`), and `patch` (`0..255`, bits
    `0..7`).
  - `DOKAN_VERSION` and `DOKAN_MINIMUM_COMPATIBLE_VERSION` are both
    `DOKAN_MAKE_VERSION(3, 0, 0)` (`0x00030000u`).
  - `DOKAN_VERSION_MAJOR(v)`, `DOKAN_VERSION_MINOR(v)`, and
    `DOKAN_VERSION_PATCH(v)` extract each component.
  - `dokan3.dll` rejects `Version < DOKAN_MINIMUM_COMPATIBLE_VERSION` or
    `DOKAN_VERSION_MAJOR(Version) != 3` with `DOKAN_VERSION_ERROR` (`-7`,
    leaving `GetLastError()` unchanged). Newer `3.x` minor and patch values are
    accepted and governed by `StructSize` and `RequiredFeatures`.
- **Opaque wire-ABI epoch (`DOKAN_DRIVER_VERSION`):** `sys/public.h` defines
  `DOKAN_DRIVER_VERSION` as `0x0000300u` (guarded by `#ifndef`, immutable
  across `3.x`; was `0x0000190` in 2.3.1). Always compare
  `DokanDriverVersion()` and `EVENT_START.UserVersion` with unsigned `!=`,
  never signed or ordered `<` / `>`. `DOKAN_DRIVER_MINOR_VERSION` (`0u`) is
  informational and never rejects a mount. On a driver version mismatch,
  `DokanMain` and `DokanCreateFileSystem` return `DOKAN_VERSION_ERROR` and set
  `GetLastError()` to `ERROR_REVISION_MISMATCH` (or the Win32 error mapped from
  a non-zero driver `DetailStatus`).
- **CLI output:** `dokanctl /v` prints `Dokan version : 3.0.0 (0x00030000)` and
  `Dokan driver version : 0x00000300`.

## 2. Lifecycle, Logging, and Exports

### `DokanInit` and `DokanShutdown` (No SEH)

`DokanInit`, `DokanShutdown`, and `DokanCreateFileSystem` no longer call
`RaiseException`, and `DOKAN_EXCEPTION_NOT_INITIALIZED`,
`DOKAN_EXCEPTION_INITIALIZATION_FAILED`, and `DOKAN_EXCEPTION_SHUTDOWN_FAILED`
are removed (#1730, #1395). Both lifecycle functions are internally serialized
and reference-counted, returning `int` `DOKAN_*` codes with `SetLastError`:

```c
int DOKANAPI DokanInit(const DOKAN_INIT_OPTIONS *Options);
int DOKANAPI DokanShutdown(VOID);
```

- Pass `NULL` to `DokanInit` for defaults (debug off, `OutputDebugString` sink,
  no callback), or a zero-initialized `DOKAN_INIT_OPTIONS` with `StructSize`
  set to `sizeof(DOKAN_INIT_OPTIONS)`.
- Non-`NULL` `Options` is validated on every call (returning
  `DOKAN_INVALID_PARAMETER_ERROR` without changing the reference count on
  error) and applied only on the `0 -> 1` transition.
- Pair every successful `DokanInit` with one `DokanShutdown`. Calling
  `DokanMain`, `DokanCreateFileSystem`, or `DokanShutdown` while uninitialized
  returns `DOKAN_NOT_INITIALIZED_ERROR` (`ERROR_NOT_READY`).
- On the final `1 -> 0` `DokanShutdown`, Dokan closes any still-registered
  instances, destroys shared pools, and waits for in-flight process-default
  `DOKAN_LOG_CALLBACK` calls to finish before resetting the sink. Close all
  `DOKAN_HANDLE`s before the final `DokanShutdown`, and do not hold any lock
  needed by `LogCallback` while calling `DokanInit` or `DokanShutdown`.
- New `DOKAN_*` status codes: `DOKAN_NOT_INITIALIZED_ERROR` (`-8`,
  `ERROR_NOT_READY`), `DOKAN_INVALID_PARAMETER_ERROR` (`-9`,
  `ERROR_INVALID_PARAMETER`, or `ERROR_INVALID_SECURITY_DESCR` for an invalid
  non-empty `VolumeSecurityDescriptor`), and `DOKAN_RESOURCE_ERROR` (`-10`, for
  example `ERROR_OUTOFMEMORY` or `ERROR_ARITHMETIC_OVERFLOW`).

### Process-Default and Per-Instance Logging

`DOKAN_INIT_OPTIONS` and `DOKAN_OPTIONS` replace global debug toggles with
`DOKAN_LOG_CALLBACK` (#1730, #1731, #851):

```c
typedef VOID(DOKAN_CALLBACK *DOKAN_LOG_CALLBACK)(
    ULONG Level, LPCWSTR Message, PVOID Context);
```

- `DOKAN_INIT_OPTIONS.Flags` accepts `DOKAN_INIT_FLAG_DEBUG` (`1u << 0`) and
  `DOKAN_INIT_FLAG_STDERR` (`1u << 1`). `STDERR` no longer implies `DEBUG`.
- `DOKAN_OPTIONS` adds per-instance `LogLevel`, `LogCallback`, and `LogContext`.
  `DOKAN_LOG_LEVEL_DEFAULT` (`0u`) selects `DOKAN_LOG_LEVEL_DEBUG` (`4u`) when
  `DOKAN_OPTION_DEBUG` is set (or when `DOKAN_OPTIONS.LogCallback` is `NULL`
  and `DOKAN_INIT_FLAG_DEBUG` is set), and `DOKAN_LOG_LEVEL_INFO` (`3u`)
  otherwise. Explicit `ERROR` (`1u`), `WARNING` (`2u`), `INFO` (`3u`), and
  `DEBUG` (`4u`) override both flags; values above `4u` are rejected.
- When `DOKAN_OPTIONS.LogCallback` is `NULL`, messages fall back to the
  process-default `DokanInit` sink (with `DOKAN_OPTION_STDERR` selecting
  `stderr` when `DOKAN_INIT_OPTIONS.LogCallback` is also `NULL`). Detached
  shell/volume-broadcast callbacks always use the process-default sink.
- Callbacks may run concurrently on worker threads with internal locks held.
  They must not unwind exceptions, perform blocking I/O on a mounted Dokan
  volume, or call back into `DokanInit`, `DokanShutdown`, `DokanMain`,
  `DokanCreateFileSystem`, `DokanCloseHandle`, or
  `DokanWaitForFileSystemClosed`. Same-thread re-entrant logs are suppressed.

### Removed and `PRIVATE` Exports

`dokan3.lib` now matches the `DOKANAPI` declarations in `dokan/dokan.h` 1:1
(26 public exports in `dokan3.lib` plus 6 `PRIVATE` exports = 32 exports in
`dokan3.dll`, verified by `scripts/ci/check_dokan_exports.py`; #1730, #1731):

- **Removed:** `DokanUseStdErr` and `DokanDebugMode` (removed from
  `dokan/dokan.def` and `dokan/dokanc.h`). Unexported
  `DokanMountPointsCleanUp` moved from `dokan/dokanc.h` to internal
  `dokan/dokani.h`.
- **Added:** `DokanGetActiveFeatures` (public SDK export, #1731) and
  `DokanDriverUnload` (new in 3.0 as a non-SDK `PRIVATE` export, #1387, #1730).
- **Marked `PRIVATE` (non-SDK, omitted from `dokan3.lib`):**
  `DokanServiceInstall`, `DokanServiceDelete`, `DokanNetworkProviderInstall`,
  `DokanNetworkProviderUninstall`, and `DokanSetDebugMode` (all five previously
  in `dokan2.lib`), plus the new `DokanDriverUnload`. All six are exported from
  `dokan3.dll` for `dokanctl` and must be resolved at runtime via
  `GetProcAddress` (`dokan/dokanc.h` is not installed and provides `DOKAN_*_FN`
  typedefs for in-tree callers).

## 3. `StructSize`, `DOKAN_OPTIONS`, and `DOKAN_OPERATIONS`

### Extensibility and `3.x` Growth Rule

All 14 extensible public structs in `dokan/dokan.h` place `ULONG StructSize` at
offset 0, have zero implicit interior or tail padding on `Win32`, `x64`, and
`ARM64`, and place fixed-width scalars before an even number of pointers (using
`PVOID ReservedPtr`, which must be `NULL`, instead of architecture-conditional
padding). Every `3.x` growth step of an 8-byte-aligned extensible struct is
single-owner upstream, appends a multiple of 8 bytes with zero implicit padding
on all three architectures, and asserts `sizeof(V3_k) > sizeof(V3_{k-1})`. All
layouts are pinned in `dokan/dokan_abi_static_asserts.c` (#1738).

<!-- markdownlint-disable MD013 -->

| Struct | Win32 (B) | x64 / ARM64 (B) | Align (B) | Initialized by |
| :--- | ---: | ---: | :---: | :--- |
| `DOKAN_INIT_OPTIONS` | 16 | 24 | 4 / 8 | Caller |
| `DOKAN_OPTIONS` | 88 | 112 | 8 | Caller (snapshot by DLL) |
| `DOKAN_OPERATIONS` | 104 | 200 | 4 / 8 | Caller |
| `DOKAN_MOUNT_POINT_INFO` | 40 | 56 | 8 | Library |
| `DOKAN_FILE_INFO` | 56 | 64 | 8 | Library |
| `DOKAN_BASIC_INFORMATION` | 40 | 40 | 8 | Library |
| `DOKAN_FILE_INFORMATION` | 80 | 80 | 8 | Library (`_Inout_`) |
| `DOKAN_FIND_DATA` | 80 | 88 | 8 | Caller |
| `DOKAN_STREAM_DATA` | 32 | 40 | 8 | Caller |
| `DOKAN_CREATE_PARAMS` | 48 | 56 | 8 | Library |
| `DOKAN_CREATE_RESULT` | 32 | 32 | 8 | Library (`_Inout_`) |
| `DOKAN_WRITE_RESULT` | 40 | 40 | 8 | Library (`_Inout_`) |
| `DOKAN_MUTATION_RESULT` | 32 | 32 | 8 | Library (`_Inout_`) |
| `DOKAN_VOLUME_INFORMATION` | 56 | 64 | 8 | Library (`_Inout_`) |

<!-- markdownlint-enable MD013 -->

Each struct has a matching `*_V3_0_SIZE` macro. Three fixed, non-extensible
NT-mirror structs remain pointer-aligned (with 4-byte NT alignment padding on
64-bit): `DOKAN_UNICODE_STRING` (`8` / `16` B, replacing `UNICODE_STRING` on
`DOKAN_ACCESS_STATE.ObjectName` and `ObjectType` per #1393, with `Buffer`
typed as `PCWSTR`), `DOKAN_ACCESS_STATE` (`40` / `64` B, `SecurityDescriptor`
tightened to `const VOID *`), and `DOKAN_IO_SECURITY_CONTEXT` (`44` / `72` B)
(#1735).

- **Caller-initialized structs:** Zero-initialize, set `StructSize = sizeof(T)`,
  and leave reserved fields `0` and `ReservedPtr = NULL`. Except for
  `DOKAN_OPERATIONS` (see below), larger `3.x` `StructSize` values must be a
  multiple of 8 (`sizeof(PVOID)` for `DOKAN_INIT_OPTIONS`) with all unknown
  trailing bytes zeroed.
- **`DOKAN_OPERATIONS` tail:** `StructSize` must be at least
  `DOKAN_OPERATIONS_V3_0_SIZE` with `(StructSize - 8) % sizeof(void *) == 0`,
  and `Reserved0` must be `0`. Complete unknown trailing `3.x` callback
  pointers are ignored so newer apps with optional callbacks still run on a
  3.0 DLL; partial trailing pointers fail with `DOKAN_INVALID_PARAMETER_ERROR`.
  Set `DOKAN_OPTIONS.RequiredFeatures` when a `3.x` callback is mandatory.
- **Library-initialized `_Inout_` structs:** Do **not** call
  `ZeroMemory(ptr, sizeof(*ptr))`; that wipes `StructSize` (and the
  library-owned buffer pointers/capacities on `DOKAN_VOLUME_INFORMATION`) and
  can write past a buffer supplied by an older `3.x` DLL. Preserve `StructSize`
  and check it before accessing any future `3.x` tail field.

### `DOKAN_OPTIONS` and `DOKAN_OPERATIONS` Changes

- **`const` deep-copy snapshot (#1731):** `DokanMain` and
  `DokanCreateFileSystem` take `const DOKAN_OPTIONS *` and
  `const DOKAN_OPERATIONS *`, never mutate caller memory, and deep-copy
  `MountPoint`, `UNCName`, and `VolumeSecurityDescriptor`. Callers may reuse or
  free those inputs once `DokanCreateFileSystem` returns (keep callback
  targets such as managed delegates, any `GlobalContext` target, and
  `LogCallback`/`LogContext` alive until `DokanCloseHandle`, `DokanMain`, or a
  failing `DokanCreateFileSystem` returns, or final `DokanShutdown` if left
  open). The snapshot normalizes `StructSize` and resolves `0` geometry
  defaults.
- **Pointer `VolumeSecurityDescriptor` (#1714, #1731, #1392):** Replaces the
  inline 16 KiB `CHAR` array with `const VOID *`. Must be `NULL` iff
  `VolumeSecurityDescriptorLength == 0` (a mismatch fails with
  `DOKAN_INVALID_PARAMETER_ERROR` and `ERROR_INVALID_PARAMETER`). When
  non-`NULL`, it must be a valid self-relative `SECURITY_DESCRIPTOR`
  (`20..16384` bytes, `VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE`) with
  `SE_DACL_PRESENT` and a non-`NULL` DACL; otherwise mounting fails with
  `DOKAN_INVALID_PARAMETER_ERROR` and `ERROR_INVALID_SECURITY_DESCR`. For
  permissive access, pass an explicit DACL such as `D:(A;;GA;;;WD)`. Only the
  DACL is applied; valid `Owner`, `Group`, and `SACL` fields are ignored.
- **64-bit `Options` and POSIX rename opt-in (#1718, #1731, #1659):** `Options`
  is `ULONG64`. `DOKAN_OPTION_VALID_STANDARD_MASK` covers bits `0..13`
  (`0x3FFFULL`); unknown standard bits `14..55` fail with
  `DOKAN_INVALID_PARAMETER_ERROR`. Bits `56..63` (`DOKAN_OPTION_PRIVATE_MASK`,
  `0xFF00000000000000ULL`) are forwarded unchanged and masked off by the
  standard upstream driver. Bits `13..55` share 1:1 numbering with wire
  `DOKAN_EVENT_*` (except SDK-only bit 18, reserved-zero on the wire). Set
  `DOKAN_OPTION_POSIX_UNLINK_RENAME` (`1ULL << 13`) to opt into
  `FILE_RENAME_POSIX_SEMANTICS` on `MoveFile`; when unset, `dokan3.sys` rejects
  it with `STATUS_NOT_SUPPORTED`. `FILE_DISPOSITION_POSIX_SEMANTICS` remains
  rejected with `STATUS_NOT_SUPPORTED` in 3.0.0, so do not advertise
  `FILE_SUPPORTS_POSIX_UNLINK_RENAME` (`0x400`).
- **Validated volume geometry (#1718, #1731, #1638):** `SectorSize == 0`
  defaults to `512`; non-zero values must be a power of two in `[512, 32768]`
  (fits `USHORT DEVICE_OBJECT::SectorSize`). `AllocationUnitSize == 0` defaults
  to the resolved `SectorSize`; non-zero values must be a power of two in
  `[512, 33554432]` (32 MiB) and `>= SectorSize`. Invalid values fail with
  `DOKAN_INVALID_PARAMETER_ERROR` instead of silently resetting both fields to
  `512` (as 2.3.1 did whenever either field was `0`, outside `[512, 65536]`, or
  not a power of two); `SectorSize = 65536` and
  `AllocationUnitSize < SectorSize` (accepted in 2.3.1) are now rejected, and
  `SectorSize` propagates to both disk and network volume devices.
- **`STDERR` / `DEBUG` decoupling (#1731):** `DOKAN_OPTION_STDERR` only picks
  `stderr` for the built-in sink; it no longer enables `DOKAN_OPTION_DEBUG`,
  and neither flag mutates the process-default `DokanInit` configuration.
- **Feature negotiation (#1711, #1714, #1731):** `RequestedFeatures` and
  `RequiredFeatures` negotiate `DOKAN_FEATURE_NETWORK_FS` (`1ULL << 0`) and
  `DOKAN_FEATURE_OPTIONAL_FSCTLS` (`1ULL << 1`). Standard `RequiredFeatures`
  must be a subset of `RequestedFeatures` (else
  `DOKAN_INVALID_PARAMETER_ERROR`); unmet required standard features fail with
  `DOKAN_START_ERROR` (`ERROR_NOT_SUPPORTED`). Query the active mask via
  `DokanGetActiveFeatures(handle, &active)`. `DokanCreateFileSystem` populates
  `*DokanInstance` before calling `Mounted` so `Mounted` may query it; never
  call `DokanCloseHandle` until `DokanCreateFileSystem` and all other external
  calls using the handle have returned.
- **Mount-point, flag, and privilege rules (#1714, #1728, #1732, #1394):**
  - `MountPoint` must be non-`NULL` and non-empty (up to `32754` `WCHAR`s
    excluding NUL); `UNCName` allows up to `32766` `WCHAR`s excluding NUL.
    Trailing backslashes on directory mount points are stripped from the active
    mount name (values shrinking below 4 `WCHAR`s fail with
    `DOKAN_MOUNT_POINT_ERROR`).
  - `DOKAN_OPTION_NETWORK` requires a drive-letter `MountPoint` and a
    non-`NULL` `UNCName` (pass `L""` to skip MUP registration). Non-empty
    `UNCName` on a non-network mount, `DOKAN_OPTION_CURRENT_SESSION` on a
    non-drive-letter mount, and combining `DOKAN_OPTION_MOUNT_MANAGER` with
    either `DOKAN_OPTION_NETWORK` or `DOKAN_OPTION_CURRENT_SESSION` all fail
    with `DOKAN_MOUNT_POINT_ERROR`.
  - `DOKAN_OPTION_MOUNT_MANAGER` remains allowed for unsandboxed non-elevated
    callers and delegates machine-global `\GLOBAL??` symbolic links and
    `MountedDevices` registry entries to Windows Mount Manager. Global
    non-MountManager mounts, `DOKAN_OPTION_DISPATCH_DRIVER_LOGS`, and network
    mounts with a non-empty `UNCName` (even with
    `DOKAN_OPTION_CURRENT_SESSION`) require a privileged caller.
- **`DOKAN_OPERATIONS`:** Prepends `StructSize` and `Reserved0` before 24
  callbacks (25 in 2.x).

```c
DOKAN_INIT_OPTIONS initOpts = {0};
initOpts.StructSize = sizeof(initOpts);
int rc = DokanInit(&initOpts);
if (rc != DOKAN_SUCCESS) {
  return rc;
}

DOKAN_OPTIONS opts = {0};
opts.StructSize = sizeof(opts);
opts.Version = DOKAN_VERSION;
opts.Options = DOKAN_OPTION_MOUNT_MANAGER;
opts.MountPoint = L"M:\\";

DOKAN_OPERATIONS ops = {0};
ops.StructSize = sizeof(ops);
/* Populate callbacks... */

DOKAN_HANDLE handle = NULL;
rc = DokanCreateFileSystem(&opts, &ops, &handle);
if (rc == DOKAN_SUCCESS) {
  ULONG64 features = 0;
  (void)DokanGetActiveFeatures(handle, &features);
  (void)DokanWaitForFileSystemClosed(handle, INFINITE);
  DokanCloseHandle(handle);
}
(void)DokanShutdown();
```

## 4. `DOKAN_MOUNT_POINT_INFO` Arena

`DOKAN_MOUNT_POINT_INFO` changes from a fixed-array 788-byte struct in 2.x
(`WCHAR[MAX_PATH]` and `WCHAR[64]`) to a `40` / `56`-byte header inside a
single-allocation, 8-byte-aligned `LPCWSTR` arena (#1732, #1394).

- **Signatures:** `DokanGetMountPointList` returns `PCDOKAN_MOUNT_POINT_INFO`
  (an alias for `const DOKAN_MOUNT_POINT_INFO *`), and
  `DokanReleaseMountPointList` accepts `const DOKAN_MOUNT_POINT_INFO *`.
  Passing `nbRead == NULL` returns `NULL` with `ERROR_INVALID_PARAMETER`.
- **No `list[i]` indexing:** Entries have variable strides. Walk with
  `DOKAN_NEXT_MOUNT_POINT_INFO(entry)` bounded by `*nbRead`. When no mounts
  match, `DokanGetMountPointList` returns a non-`NULL` sentinel with
  `*nbRead == 0`; do not dereference it, and still pass it to
  `DokanReleaseMountPointList`.
- **Normalized `Type`:** `DOKAN_DISK_FILE_SYSTEM` (`0u`) or
  `DOKAN_NETWORK_FILE_SYSTEM` (`1u`), exposed in `dokan/dokan.h` (no longer
  WDK `FILE_DEVICE_*` values; #1711, #1732).
- **Translated `MountOptions`:** Contains `DOKAN_OPTION_*` bits (never raw
  `DOKAN_EVENT_*`). `DOKAN_OPTION_NETWORK` is set for network mounts; bits
  `13..55` (excluding SDK-only bit 18) map 1:1; `DEBUG`, `STDERR`, and
  wire-only flags are omitted; bits `56..63` are preserved from the wire entry
  (masked off at mount time by the standard upstream driver).
- **Stripped `MountPoint`:** Leading `\DosDevices\` prefixes are stripped ASCII
  case-insensitively: `\DosDevices\M:` becomes `M:\` (with a trailing
  backslash), and `\DosDevices\C:\mount` becomes `C:\mount`. `MountPoint`,
  `UNCName`, and `DeviceName` are always non-`NULL` (`L""` when empty) and
  remain valid only until `DokanReleaseMountPointList`.

```c
ULONG count = 0;
const DOKAN_MOUNT_POINT_INFO *list = DokanGetMountPointList(FALSE, &count);
if (list != NULL) {
  const DOKAN_MOUNT_POINT_INFO *entry = list;
  for (ULONG i = 0; i < count && entry != NULL;
       ++i, entry = DOKAN_NEXT_MOUNT_POINT_INFO(entry)) {
    /* Read entry->Type, entry->MountOptions, entry->MountPoint, ... */
  }
  DokanReleaseMountPointList(list);
}
```

## 5. `DOKAN_FILE_INFO`

`DOKAN_FILE_INFO` is `56` bytes on `Win32` and `64` bytes on `x64`/`ARM64`
(#1692, #1733, #1308, #1660):

- **Write-once `Context` and `const` parameter:** Only `ZwCreateFile` receives
  a mutable `DOKAN_FILE_INFO *`, and it may modify only `Context` and
  `IsDirectory`. All other 23 callbacks, `PFillFindData`,
  `PFillFindStreamData`, `DokanResetTimeout`, and `DokanOpenRequestorToken`
  receive `const DOKAN_FILE_INFO *`. Post-create writes to `Context` are never
  persisted. Store mutable per-open state (such as a backing `HANDLE`) in a
  synchronized struct allocated in `ZwCreateFile`, close the backing `HANDLE`
  in `Cleanup`, and free the struct in `CloseFile` (with a fallback close in
  case `CloseFile` runs without a prior `Cleanup`). Because `CloseFile` itself
  can be skipped on forced unmount, lost close delivery (such as kernel
  close-event allocation failure), or orphaned `IRP_MJ_CREATE` retirement once
  `Unmounted` has begun (the final teardown drain after joining workers
  reclaims only library-side records without calling `Cleanup` or `CloseFile`),
  track live per-open state per mount, remove it in `CloseFile`, and reconcile
  any leftovers only after `DokanCloseHandle`, `DokanMain`, or a failing
  `DokanCreateFileSystem` returns (not inside `Unmounted`, because
  already-admitted callbacks may still run concurrently with or after
  `Unmounted`).
- **Removed `ProcessingContext`:** Per-dispatch fill state is now internal to
  `dokan3.dll` and resolved through `DokanContext`.
- **`const DOKAN_OPTIONS *DokanOptions`:** Points to the shared, read-only,
  library-owned snapshot (never the caller's original struct).
- **`FcbId` (`ULONG64`):** Stable, non-zero per-mount kernel FCB identifier
  shared across concurrent opens of the same FCB and preserved through
  `CloseFile`. It is `0` on `Mounted`, `Unmounted`, handle-less volume calls,
  nested lazy `GetVolumeInformation`, and child-probe calls.
- **`LockKey` (`ULONG`):** Mirrors `Key` during `LockFile` and `UnlockFile`;
  `0` on all other callbacks in 3.0.0 (reserved for `3.x` `ReadFile`/`WriteFile`
  lock extensions, #1571).
- **`CaseSensitive` (`UCHAR`):** Populated only in `ZwCreateFile` from
  `SL_CASE_SENSITIVE` (`FALSE` on later callbacks). `dokan3.sys` still keys
  FCBs mount-wide by `DOKAN_OPTION_CASE_SENSITIVE`.
- **`Flags` (`ULONG`):**
  - `DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED` (`1u << 0`): Set on synthetic
    `Cleanup` and `CloseFile` when retiring an orphaned or locally rejected
    `IRP_MJ_CREATE` (`DeletePending = FALSE`, `DokanContext = 0`, no synthetic
    `SetFileDisposition`), and on a real `IRP_MJ_CLEANUP` when
    `FO_FILE_OPEN_CANCELLED` was already set at kernel dispatch (report-only).
    Clear a handle's latched `FILE_DELETE_ON_CLOSE` when `OPEN_CANCELLED` is
    set, `DeletePending == FALSE`, and `HANDLE_DELETE_ON_CLOSE` is clear, while
    preserving delete-pending state set by another handle.
  - `DOKAN_FILE_INFO_FLAG_CHILD_PROBE` (`1u << 1`): Set on the isolated scratch
    `SL_OPEN_TARGET_DIRECTORY` child existence probe (`FcbId = 0`;
    `DokanContext` is valid only during probe `ZwCreateFile` for
    `DokanOpenRequestorToken`/`DokanResetTimeout`, and `0` during probe
    `Cleanup`/`CloseFile`).
  - `DOKAN_FILE_INFO_FLAG_NESTED` (`1u << 2`): Set on internal nested calls
    (lazy `GetVolumeInformation` for `FileIdInformation`, and the read-only
    `GetFileInformation` check before `SetFileDisposition`).
  - `DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE` (`1u << 3`): Set on a
    non-final `Cleanup` when the closing handle had `FILE_DELETE_ON_CLOSE`
    armed on a non-POSIX-unlinked FCB.

## 6. Callback Signature Changes (2.x to 3.0.0)

All callbacks use `DOKAN_CALLBACK` (`__stdcall`). The table below summarizes
every callback and filler whose parameters or return type changed beyond
`PDOKAN_FILE_INFO` becoming `const DOKAN_FILE_INFO *` (abbreviated `FI *` and
`const FI *` below; `CloseFile` also changes `void` to `VOID`, while
`ReadFile`, `FlushFileBuffers`, `SetEndOfFile`, `GetDiskFreeSpace`, `Mounted`,
and `Unmounted` change only to `const DOKAN_FILE_INFO *`).

<!-- markdownlint-disable MD013 -->

| Callback / Filler | Dokan 2.x (2.3.1) | Dokan 3.0.0 |
| :--- | :--- | :--- |
| `ZwCreateFile` | `NTSTATUS (LPCWSTR, PDOKAN_IO_SECURITY_CONTEXT, ACCESS_MASK, ULONG, ULONG, ULONG, ULONG, FI *)` | `NTSTATUS (LPCWSTR, const DOKAN_CREATE_PARAMS *, DOKAN_CREATE_RESULT *, FI *)` |
| `Cleanup` | `void (LPCWSTR, FI *)` | `VOID (LPCWSTR, DOKAN_MUTATION_RESULT *, const FI *)` |
| `WriteFile` | `NTSTATUS (LPCWSTR, LPCVOID, DWORD, LPDWORD, LONGLONG, FI *)` | `NTSTATUS (LPCWSTR, LPCVOID, DWORD, LONGLONG, DOKAN_WRITE_RESULT *, const FI *)` |
| `GetFileInformation` | `NTSTATUS (LPCWSTR, LPBY_HANDLE_FILE_INFORMATION, FI *)` | `NTSTATUS (LPCWSTR, PDOKAN_FILE_INFORMATION, const FI *)` |
| `FindFiles` | `NTSTATUS (LPCWSTR, PFillFindData, FI *)` | `NTSTATUS (LPCWSTR, PFillFindData, ULONG FindFlags, const FI *)` |
| `FindFilesWithPattern` | `NTSTATUS (LPCWSTR, LPCWSTR, PFillFindData, FI *)` | `NTSTATUS (LPCWSTR, LPCWSTR, PFillFindData, ULONG FindFlags, const FI *)` |
| `SetFileBasicInformation` | *(replaced `SetFileAttributes` and `SetFileTime`)* | `NTSTATUS (LPCWSTR, const DOKAN_BASIC_INFORMATION *, const FI *)` |
| `SetFileDisposition` | *(replaced `DeleteFile` and `DeleteDirectory`)* | `NTSTATUS (LPCWSTR, ULONG DispositionFlags, const FI *)` |
| `MoveFile` | `NTSTATUS (LPCWSTR, LPCWSTR, BOOL ReplaceIfExisting, FI *)` | `NTSTATUS (LPCWSTR, LPCWSTR, ULONG RenameFlags, const FI *)` |
| `SetAllocationSize` | `NTSTATUS (LPCWSTR, LONGLONG, FI *)` | `NTSTATUS (LPCWSTR, LONGLONG, DOKAN_MUTATION_RESULT *, const FI *)` |
| `SetValidDataLength` | *(new; optional, `NULL` returns `STATUS_NOT_IMPLEMENTED`)* | `NTSTATUS (LPCWSTR, LONGLONG, const FI *)` |
| `LockFile` | `NTSTATUS (LPCWSTR, LONGLONG, LONGLONG, FI *)` | `NTSTATUS (LPCWSTR, ULONGLONG, ULONGLONG, ULONG Key, ULONG LockFlags, const FI *)` |
| `UnlockFile` | `NTSTATUS (LPCWSTR, LONGLONG, LONGLONG, FI *)` | `NTSTATUS (LPCWSTR, ULONGLONG, ULONGLONG, ULONG Key, const FI *)` |
| `GetVolumeInformation` | `NTSTATUS (LPWSTR, DWORD, LPDWORD, LPDWORD, LPDWORD, LPWSTR, DWORD, FI *)` | `NTSTATUS (DOKAN_VOLUME_INFORMATION *, const FI *)` |
| `GetFileSecurity` | `NTSTATUS (LPCWSTR, PSECURITY_INFORMATION, PSECURITY_DESCRIPTOR, ULONG, PULONG, FI *)` | `NTSTATUS (LPCWSTR, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR, ULONG, PULONG, const FI *)` |
| `SetFileSecurity` | `NTSTATUS (LPCWSTR, PSECURITY_INFORMATION, PSECURITY_DESCRIPTOR, ULONG, FI *)` | `NTSTATUS (LPCWSTR, SECURITY_INFORMATION, const VOID *, ULONG, const FI *)` |
| `FindStreams` | `NTSTATUS (LPCWSTR, PFillFindStreamData, PVOID, FI *)` | `NTSTATUS (LPCWSTR, PFillFindStreamData, const FI *)` |
| `PFillFindData` | `int (PWIN32_FIND_DATAW, FI *)` | `NTSTATUS (const DOKAN_FIND_DATA *, const FI *)` |
| `PFillFindStreamData` | `BOOL (PWIN32_FIND_STREAM_DATA, PVOID)` | `NTSTATUS (const DOKAN_STREAM_DATA *, const FI *)` |

<!-- markdownlint-enable MD013 -->

### Key Callback Contract Changes

- **`ZwCreateFile` (#1722, #1727, #1735, #1424, #898):**
  - `STATUS_OBJECT_NAME_COLLISION` is **always a failure** (never rewritten to
    success). Return `STATUS_SUCCESS` and set `Result->Information`
    (`FILE_SUPERSEDED` = `0`, `FILE_OPENED` = `1`, `FILE_CREATED` = `2`,
    `FILE_OVERWRITTEN` = `3`) with `DOKAN_CREATE_RESULT_HAS_INFORMATION`
    (`1u << 0`). The flag is **required** on `FILE_OPEN_IF`,
    `FILE_OVERWRITE_IF`, and `FILE_SUPERSEDE` (because `FILE_SUPERSEDED` is
    `0`) and validated against `CreateDisposition`. `dokan3.sys` also enforces
    `Information` (treating read-only `FILE_OPEN_IF` as `FILE_OPEN`) and
    rejects a `DokanFileInfo->IsDirectory` value that contradicts
    `FILE_DIRECTORY_FILE`, `FILE_NON_DIRECTORY_FILE`, a destructive disposition
    (`FILE_SUPERSEDE`, `FILE_OVERWRITE`, `FILE_OVERWRITE_IF`),
    `SL_OPEN_TARGET_DIRECTORY`, or a live or section-backed FCB of the opposite
    type with `STATUS_INVALID_PARAMETER` (retiring the open via inline `0x21`
    `DOKAN_IRP_ORPHAN_CREATE`).
  - `DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS` (`1u << 1`) is **required** when
    `MAXIMUM_ALLOWED` is set in `Params->DesiredAccess` (validated against
    `RemainingDesiredAccess`, or `DesiredAccess` when both
    `RemainingDesiredAccess` and `PreviouslyGrantedAccess` are `0`) and
    **forbidden** when clear (`GrantedAccess` must stay `0`). Rejects
    `MAXIMUM_ALLOWED`, `GENERIC_*`, and bits outside `FILE_ALL_ACCESS` (plus
    `ACCESS_SYSTEM_SECURITY` only when in `RemainingDesiredAccess` or
    `PreviouslyGrantedAccess`) with `STATUS_INVALID_PARAMETER`; requires
    `GrantedAccess | PreviouslyGrantedAccess` to be non-zero and cover all
    explicitly requested bits after mapping `GENERIC_*` (else
    `STATUS_ACCESS_DENIED`); `dokan3.sys` also checks `SeSecurityPrivilege` for
    newly granted `ACCESS_SYSTEM_SECURITY`. ACL-less file systems should
    explicitly return `FILE_ALL_ACCESS` (or read-only rights when
    write-protected, failing mixed opens whose explicit write bits cannot be
    granted) only on `MAXIMUM_ALLOWED` opens.
  - `Params->AllocationSize` forwards initial allocation size (negative values
    are rejected before calling `ZwCreateFile`). Optional
    `DOKAN_CREATE_RESULT_HAS_SIZES` (`1u << 2`) takes raw non-negative
    `EndOfFile` and `AllocationSize` (never `DOKAN_ALLOCATION_SIZE_ZERO`).
  - When `DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED` (`1u << 0`) is set in
    `Params->Flags` (on `FILE_OPEN_IF`, `FILE_OVERWRITE_IF`, or
    `FILE_SUPERSEDE`), return `Params->SdAssignStatus` only when creating a new
    object; opening or superseding an existing file succeeds without changing
    its security descriptor. Any `FILE_CREATED` reply is rejected with
    `SdAssignStatus` (`FILE_CREATE` fails at kernel dispatch).
  - Post-callback validation failures after `STATUS_SUCCESS` retire the
    unpublished open locally via `Cleanup` and `CloseFile` with
    `DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED` (even when `Context == 0`).
  - `FILE_OPEN_BY_FILE_ID` is rejected in `dokan3.sys` with
    `STATUS_NOT_IMPLEMENTED` before reaching user mode (#1718).
- **`WriteFile`, `Cleanup`, and `SetAllocationSize`
  (#1727, #1737, #1555, #1642, #1643):**
  - `WriteFile` places `Result` after `Offset`. On `STATUS_SUCCESS`, set
    `Result->BytesWritten` (`<= NumberOfBytesToWrite`). On non-empty non-paging
    append writes (`WriteToEndOfFile != 0` or `Offset == -1`),
    `DOKAN_WRITE_RESULT_HAS_END_OFFSET` (`1u << 0`) with
    `EndOffset.QuadPart >= BytesWritten` is **required** (enforced in both
    `dokan3.dll` and `dokan3.sys`). Optional flags:
    `DOKAN_WRITE_RESULT_HAS_SIZES` (`1u << 1`, raw `>= 0`),
    `DOKAN_WRITE_RESULT_GROWTH_KNOWN` (`1u << 2`), and
    `DOKAN_WRITE_RESULT_EOF_EXTENDED` (`1u << 3`, requires `GROWTH_KNOWN`).
  - `Cleanup` stays `VOID` (outward `IRP_MJ_CLEANUP` always completes with
    `STATUS_SUCCESS`). Report `Result->Outcome` using
    `DOKAN_CLEANUP_OUTCOME_UNKNOWN` (`0u`),
    `DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING` (`1u`),
    `DOKAN_CLEANUP_OUTCOME_DECLINED` (`2u`), or
    `DOKAN_CLEANUP_OUTCOME_REMOVED` (`3u`), leaving `Flags`, `NotifyFilter`,
    `EndOfFile`, and `AllocationSize` zero (invalid results default to
    `UNKNOWN`; `Result` is ignored on synthetic `DokanContext == 0` cleanups).
  - `SetAllocationSize` optionally sets `DOKAN_MUTATION_RESULT_HAS_SIZES`
    (`1u << 0`) with raw non-negative `EndOfFile` and `AllocationSize` (never
    `DOKAN_ALLOCATION_SIZE_ZERO`) and leaves `Outcome` and `NotifyFilter` zero.
- **Metadata and fill callbacks (#1734, #1389, #1396, #1398):**
  - On `DOKAN_FILE_INFORMATION`, set `DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS`
    (`1u << 0`) to report `EffectiveAccess` (including literal `0` for
    deny-all). When clear, `EffectiveAccess` must remain `0` and `dokan3.dll`
    defaults `FileStatInformation` / `FileStatLxInformation` to
    `FILE_ALL_ACCESS`.
  - `DOKAN_ALLOCATION_SIZE_ZERO` (`-1LL`) applies to `DOKAN_FILE_INFORMATION`,
    `DOKAN_FIND_DATA`, and `DOKAN_STREAM_DATA` (where `0` auto-aligns to
    `AllocationUnitSize`), not to `DOKAN_*_RESULT` structs.
  - `PFillFindData` and `PFillFindStreamData` return `STATUS_SUCCESS`
    (continue), `STATUS_BUFFER_OVERFLOW` (stop on full buffer; in 3.0.0
    `PFillFindData` buffers into a growable list and does not emit overflow),
    or an `NT_ERROR` (`STATUS_INVALID_PARAMETER`, `STATUS_NAME_TOO_LONG` past
    `32767` `WCHAR`s, or `STATUS_INSUFFICIENT_RESOURCES`). Errors (and stream
    overflow) are latched for the dispatch. Dropping `FindStreamContext` from
    `FindStreams` intentionally breaks compilation of stale `BOOL`-polarity
    callers.
  - **3.0.0 directory-entry and stream name contract:**
    `DOKAN_FIND_DATA.FileName` (and `ShortName` on the wire) must not contain
    `U+0000`, backslash (`U+005C`), `'/'`, or `':'`; `"."` and `".."` remain
    valid whole `FileName` entries. `DOKAN_STREAM_DATA.StreamName` must not
    contain backslash (`U+005C`) or `'/'`, and wire
    `FILE_STREAM_INFORMATION.StreamName` must also not contain `U+0000` (`':'`
    remains valid). Reported `EndOfFile` and `StreamSize` values must be
    non-negative (otherwise `dokan3.sys` rejects size-bearing
    `IRP_MJ_QUERY_INFORMATION` replies with `STATUS_INVALID_PARAMETER`;
    `DOKAN_ALLOCATION_SIZE_ZERO` remains mapped to `0` by `dokan3.dll`).
- **`GetVolumeInformation`, `LockFile`, and `UnlockFile` (#1738, #1353):**
  - `DOKAN_VOLUME_INFORMATION` carries a 64-bit `VolumeSerialNumber` (full 64
    bits in `FILE_ID_INFORMATION`, low 32 bits in
    `FILE_FS_VOLUME_INFORMATION`), optional `VolumeCreationTime` (gated by
    `DOKAN_VOLUME_INFO_HAS_CREATION_TIME = 1u << 0`), `SupportsObjects`, and
    `WCHAR`-counted `VolumeNameSize` / `FileSystemNameSize` (including NUL).
    Returning `STATUS_NOT_IMPLEMENTED` resets partial edits to built-in
    defaults; returning `STATUS_BUFFER_OVERFLOW` is rejected with
    `STATUS_INVALID_PARAMETER`.
  - `LockFile` and `UnlockFile` take `ULONGLONG` ranges (values `>= 2^63` are
    valid) and `ULONG Key`; `LockFile` adds `DOKAN_LOCK_EXCLUSIVE` (`1u << 0`)
    and `DOKAN_LOCK_FAIL_IMMEDIATELY` (`1u << 1`) without leaking WDK `SL_*`
    macros. In 3.0.0, `LockFile` is synchronous with no cancel notification, so
    fail immediately on contention (or bound waits below `Timeout`) until async
    completion ships (#1386).
- **Reserved `STATUS_PENDING`:** Returning `STATUS_PENDING` or any other
  non-zero `NT_SUCCESS` value fails with `STATUS_INVALID_PARAMETER` on
  `ZwCreateFile`, `WriteFile`, `SetAllocationSize`, `GetVolumeInformation`,
  `LockFile`, and `UnlockFile` (#1386), as well as on
  `IRP_MJ_QUERY_INFORMATION` dispatches of `GetFileInformation` and
  `FindStreams` (except `dokan3.dll` maps `FindStreams` `STATUS_PENDING` to
  `STATUS_INTERNAL_ERROR`). `FindFiles` and `FindFilesWithPattern` may return
  `STATUS_MORE_ENTRIES` for chunked enumeration (new in 3.0, #1389).

## 7. FFI Binding Notes

### `dokan-dotnet` (C#)

- Use a single `AnyCPU` `[StructLayout(LayoutKind.Sequential, Pack = 8)]`
  definition per struct with `IntPtr` for pointer fields and `ReservedPtr` (no
  separate x86/x64 layouts). Set `StructSize = (uint)Marshal.SizeOf<T>()` on
  caller-initialized structs and preserve `StructSize` on `_Inout_` structs.
- Wrap the opaque `DOKAN_HANDLE` in a `SafeHandle` calling `DokanCloseHandle`.
  Declare `DokanInit` and `DokanShutdown` P/Invokes with `SetLastError = true`
  instead of catching SEH exceptions, and read `Marshal.GetLastWin32Error()`
  immediately only when the returned `int` is not `DOKAN_SUCCESS` (the native
  functions set the last error on failure, not on success).
- Keep one `GCHandle` wrapping a synchronized mutable holder in
  `DOKAN_FILE_INFO.Context` from `ZwCreateFile` until `CloseFile` (never free
  or replace `Context` in `Cleanup`), and track live handles per mount to
  release any leftovers after `DokanCloseHandle` or `DokanMain` returns in case
  `CloseFile` is skipped during teardown (see Section 5).
- Use `uint` for packed `DOKAN_OPTIONS.Version`, `ulong` for `Options`,
  `MountOptions`, `RequestedFeatures`/`RequiredFeatures`, and
  `LockFile`/`UnlockFile` ranges, and `CallingConvention.StdCall` (or
  `Winapi`). Because `dokan3.dll` snapshots only native function-pointer
  addresses, strongly root all `DOKAN_OPERATIONS` delegates plus per-instance
  `DOKAN_LOG_CALLBACK` and `LogContext` targets until `DokanCloseHandle`,
  `DokanMain`, or a failing `DokanCreateFileSystem` returns (or final
  `DokanShutdown` if left open), and root process-default
  `DOKAN_INIT_OPTIONS.LogCallback` and `LogContext` targets until the final
  `DokanShutdown` returns. Never let managed exceptions unwind into
  `dokan3.dll`.
- Walk `DOKAN_MOUNT_POINT_INFO` by adding `NextEntryOffset` bytes with
  `IntPtr.Add` (bounded by `nbRead`; never index as an array, and still call
  `DokanReleaseMountPointList` when `nbRead == 0`).

### `dokan-rust` (Rust)

- Declare structs `#[repr(C)]` with zero `#[cfg(target_pointer_width)]` padding
  fields using `usize` / `*mut c_void` (and `*const c_void` / `*const u16`) for
  pointers and `ReservedPtr`; assert `size_of` and `align_of` against the table
  in Section 3 on both 32-bit and 64-bit Windows targets.
- Expose `DOKAN_FILE_INFO` as a shared `&DokanFileInfo` on all 23
  non-`ZwCreateFile` callbacks and fillers, and allow mutating only `Context`
  and `IsDirectory` in `ZwCreateFile`. Store synchronized shared/owned state
  behind `Context`, release it in `CloseFile`, and track live entries per mount
  to reclaim any leftovers after `DokanCloseHandle` or `DokanMain` returns if
  `CloseFile` is skipped during teardown (see Section 5).
- Model `ZwCreateFile` with a standard `Result<(), NtStatus>` (or
  `Result<CreateOutcome, NtStatus>`) now that `STATUS_OBJECT_NAME_COLLISION` is
  strictly an error, and use `u64` for `LockFile`/`UnlockFile` offsets and
  lengths.
- Represent `DOKAN_HANDLE` as an opaque pointer (not `*mut c_void`), use
  `extern "system"` for callbacks and `DOKAN_LOG_CALLBACK` (catching panics
  before crossing FFI; no SEH from `DokanInit`/`DokanShutdown`), and step
  `DOKAN_MOUNT_POINT_INFO` by `NextEntryOffset` bytes via raw pointer
  arithmetic bounded by `nbRead` (still releasing the non-null sentinel when
  `nbRead == 0`).

## 8. Wire-ABI Summary (`sys/public.h` Clients)

Standalone wire clients (not using `dokan3.dll`) share identical `sizeof`,
`_Alignof`, and `offsetof` across `Win32` (WoW64), `x64`, and `ARM64` under
`#pragma pack(push, 8)`, pinned in `sys/abi_static_asserts.c`
(#1711, #1714, #1718, #1720, #1721, #1722, #1724, and #1726). `sys/public.h` is
not installed by the SDK.

<!-- markdownlint-disable MD013 -->

| Wire struct | Size (B) | Align (B) | Notes |
| :--- | ---: | :---: | :--- |
| `EVENT_START` | 96 | 8 | `DOKAN_EVENT_START_V3_0_SIZE`; adds `StructSize`, `MinorVersion`, 64-bit `Flags`, `RequestedFeatures`, `RequiredFeatures`, `BaseVolumeGuid`, `SectorSize`, `AllocationUnitSize`, and trailing offset/length slices replacing inline arrays |
| `EVENT_DRIVER_INFO` | 184 | 8 | `DOKAN_EVENT_DRIVER_INFO_V3_0_SIZE`; adds `StructSize`, `MinorVersion`, `Reserved0`, `SupportedFeatures`, `ActiveFeatures`, `DetailStatus`, `Reserved1` (`ActualDriveLetter` before `DeviceName`) |
| `EVENT_CONTEXT` | 128 | 8 | `DOKAN_EVENT_CONTEXT_V3_0_SIZE`; 40 B header + 88 B `Operation` union |
| `CREATE_CONTEXT` | 88 | 8 | Adds `FcbId`, `AllocationSize`, `SecurityDescriptorLength`, `CreateFlags`, `SdAssignStatus`, `Reserved0` |
| `ORPHAN_CREATE_CONTEXT` | 16 | 8 | `OriginalSerialNumber`, `Reason`, `Reserved0` (for `0x21`) |
| `EVENT_INFORMATION` | 136 | 8 | `DOKAN_EVENT_INFO_HEADER_SIZE` = `128u`; `Buffer[8]` at offset 128 |
| `VOLUME_METRICS` | 72 | 8 | `DOKAN_VOLUME_METRICS_V3_0_SIZE`; largest complete known prefix copy |
| `EVENT_MOUNT_POINT_INFO` | 48 | 8 | `DOKAN_EVENT_MOUNT_POINT_INFO_V3_0_SIZE`; replaces `DOKAN_MOUNT_POINT_INFO` on `FSCTL_EVENT_MOUNTPOINT_LIST`, trailing slices, `Type` is `0u` / `1u` |
| `DOKAN_RENAME_INFORMATION` | 12 | 4 | Variable-length `FileName[1]` at offset 8 (2 B tail padding) |

<!-- markdownlint-enable MD013 -->

Other `EVENT_CONTEXT.Operation` arms have zero implicit padding:
`DIRECTORY_CONTEXT` (`24`/4), `WRITE_CONTEXT` (`24`/8), `LOCK_CONTEXT` (`24`/8,
`ULONGLONG` `ByteOffset` and `Length`), `READ_CONTEXT` (`16`/8),
`SETFILE_CONTEXT` (`16`/4), `SET_SECURITY_CONTEXT` (`16`/4), and 8-byte
(align 4) `CLEANUP_CONTEXT`, `CLOSE_CONTEXT`, `FILEINFO_CONTEXT`,
`VOLUME_CONTEXT`, `FLUSH_CONTEXT`, `SECURITY_CONTEXT`, `LOG_CONTEXT`, and
`STAGED_CONTEXT`. The 11 handle-scoped non-create `EVENT_CONTEXT.Operation.*`
arms no longer carry inline `FileName`/`DirectoryName` payloads (#1060), and
`DOKAN_EVENT_*` mount flags are widened to `ULONG64` (adding privileged
`DOKAN_EVENT_DEBUG_LOCK` bit 11 and `DOKAN_EVENT_DEBUG_OPLOCKS` bit 12, plus
`DOKAN_EVENT_POSIX_UNLINK_RENAME` bit 13). `UNMOUNT_CONTEXT`, `WRITE_MAX_SIZE`,
`DOKAN_FILE_DELETED`, `DRIVER_FUNC_INSTALL`, `DRIVER_FUNC_REMOVE`,
`DOKAN_USED`, and `DOKAN_DEVICE_MAX` are removed from `sys/public.h`, and
`DOKAN_LOG_MESSAGE` is kernel-internal.

- **`FSCTL_EVENT_START` (`0x805`) and `EVENT_DRIVER_INFO`:** `StructSize` must
  be 8-byte aligned with `96 <= StructSize <= InputBufferLength` and zeroed
  unknown tail bytes; trailing slices must not overlap and unreferenced gap
  bytes are ignored. `MountPoint` allows up to `65508` bytes (`32754` `WCHAR`s)
  and `UNCName` up to `65532` bytes (`32766` `WCHAR`s) (#1728). Empty
  `MountPoint` is rejected for both disk and network mounts until
  `DRIVELESS_UNC` (reserved feature bit 14, #879) ships. Non-empty
  `VolumeSecurityDescriptor` must be self-relative (`<= 16384` B) with
  `SE_DACL_PRESENT` and a non-`NULL` DACL (else Tier 1
  `STATUS_INVALID_SECURITY_DESCR`); only the DACL is applied (`Owner`, `Group`,
  and `SACL` are accepted and ignored). `DOKAN_EVENT_MOUNT_MANAGER` remains
  allowed for unsandboxed non-elevated callers and delegates `\GLOBAL??` links
  and `MountedDevices` entries to Mount Manager. Tier 1 failures (undersized
  buffers, malformed framing, invalid SD, `STATUS_ACCESS_DENIED`, runtime
  resource/unload/pre-publication failures) fail the IRP directly with
  `Information == 0`. Tier 2 negotiation/semantic failures (including
  `UserVersion != DOKAN_DRIVER_VERSION`, non-zero unknown tail, unknown
  standard `Flags` outside `0x3FFFULL`, unmet `RequiredFeatures`, invalid
  geometry, empty `MountPoint`, `NETWORK` or `CURRENT_SESSION` with
  `MOUNT_MANAGER`, non-empty `UNCName` on disk mounts, and MUP failure flagged
  by `DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED = 64u`) return `STATUS_SUCCESS`
  with `DOKAN_START_FAILED`, `DetailStatus`, `SupportedFeatures`, and zeroed
  `DeviceNumber`, `MountId`, `ActualDriveLetter`, `ActiveFeatures`, and
  `DeviceName`.
- **`EVENT_CONTEXT` framing and unified offsets:** `SerialNumber` is `ULONG64`
  (offset 8; `0` denotes a no-reply notification). `HeaderSize` (`USHORT`,
  offset 22) must be validated as `128 <= HeaderSize <= Length` rather than
  compared against `sizeof(EVENT_CONTEXT)`. `Flags` is `UCHAR` (offset 24,
  matching `IO_STACK_LOCATION::Flags`), and `FileFlags` is masked to the closed
  5-bit `DOKAN_EVENT_FILE_FLAGS_MASK` (`0x1F0u`; `DOKAN_DELETE_ON_CLOSE` is
  meaningful only on `IRP_MJ_CLEANUP`). Every variable-length payload offset is
  relative to the start of `EVENT_CONTEXT` (`>= HeaderSize` when present, `0`
  iff absent), including `CREATE_CONTEXT` (`SecurityDescriptorOffset`,
  `UnicodeStringObjectNameOffset`, `UnicodeStringObjectTypeOffset`,
  `FileNameOffset`), counted `DIRECTORY_CONTEXT.SearchPatternOffset`
  (`SearchPatternBase` removed), `LOG_CONTEXT.MessageOffset`,
  `SETFILE_CONTEXT.BufferOffset`, `SET_SECURITY_CONTEXT.BufferOffset`, and
  `WRITE_CONTEXT.BufferOffset` (`0` on staged-write stubs with
  `RequestLength > 0`).
- **`EVENT_INFORMATION` framing:** Prepends `ULONG Length` at offset 0 (total
  frame bytes; 2.3.1 started with `ULONG SerialNumber`, and earlier pre-freeze
  3.0 drafts called this field `StructSize`), places `Flags` at offset 4, and
  widens `SerialNumber` to `ULONG64` at offset 8. Multi-frame reply batches on
  `0x812` require `DOKAN_EVENT_ALLOW_IPC_BATCHING`, advance each non-final
  frame by `Length` rounded up to an 8-byte boundary (`(Length + 7u) & ~7u`),
  and must have strictly increasing non-zero serials (disabled batching,
  truncated trailing entries, duplicates, and unsorted batches fail with
  `STATUS_INVALID_PARAMETER` before detaching any IRP). Standalone
  `SerialNumber == 0` control frames require `Length == InputBufferLength`.
  `Context` (offset 64) is create-only: on `0x812`, it must be `0` on
  non-create, failed-create, and `SerialNumber == 0` frames (non-zero is
  rejected with `STATUS_INVALID_PARAMETER`); callers of `0x806`, `0x80B`, and
  `0x80C` should also leave `Context` zeroed (the kernel does not check
  `Context` on those three FSCTLs in 3.0.0). `Reserved0`, `MetadataOffset`
  (72), `MetadataBytes` (76), and `Reserved[0..5]` (80) must be `0`.
  `BufferLength` unconditionally counts inline bytes in
  `Buffer[0..BufferLength)` and must satisfy `BufferLength <= Length - 128`
  with no per-IRP exemptions (`0` on `0x806`, `0x80B`, `0x80C`,
  `SerialNumber == 0` control frames, `IRP_MJ_WRITE`, and
  `IRP_MJ_QUERY_SECURITY` `STATUS_BUFFER_OVERFLOW`).
  `DOKAN_EVENT_INFO_NONBLOCKING` (`1u`), `DOKAN_EVENT_INFO_NO_PULL` (`4u`,
  mutually exclusive with `NONBLOCKING`), and non-zero `PullEventTimeoutMs` are
  permitted only on frame 0 of `0x812`; trailing frames (`>= 1`) may set only
  `DOKAN_EVENT_INFO_CREATE_REPLY` (`2u`) and must set `PullEventTimeoutMs = 0`.
  On `0x806`, `0x80B`, and `0x80C`, `Flags` and `PullEventTimeoutMs` must be
  `0`. `FSCTL_GET_ACCESS_TOKEN` (`0x80C`) requires `OutputBufferLength >= 128`
  and returns a zeroed 128-byte header (`Length == Information == 128`).
- **`FSCTL_EVENT_PROCESS_N_PULL` (`0x812`) and `NO_PULL`:** Queued events are
  pulled in strict FIFO order. Unless `DOKAN_EVENT_INFO_NO_PULL` (`4u`) is set
  on frame 0, `OutputBufferLength` must be `0` or at least
  `EVENT_CONTEXT_MAX_SIZE` (32 KiB). `NO_PULL` bypasses the 32 KiB floor,
  ignores `PullEventTimeoutMs`, and never pulls queued events, arms event
  dispatch, or parks. In all modes, `OutputBufferLength` must also be at least
  `C * DOKAN_EVENT_CONTEXT_V3_0_SIZE` (`C * 128`), where `C` counts frames with
  `DOKAN_EVENT_INFO_CREATE_REPLY` and `NT_SUCCESS(Status)` on raw `Status`
  (including `Context == 0` and `STATUS_PENDING`). Either shortfall fails with
  `STATUS_BUFFER_TOO_SMALL` (`Information == 0`, mount stays active) before
  applying any reply. Frame-0 `Length`, `Flags`, reserved-field, and
  `SerialNumber == 0` control-frame rejections also leave the mount active,
  whereas reply-batch validation failures on a non-zero frame-0 `SerialNumber`
  reject the batch before detaching any IRP and queue a deferred unmount.
- **Inline-only `DOKAN_IRP_ORPHAN_CREATE` (`0x21`, #1461):** Set
  `DOKAN_EVENT_INFO_CREATE_REPLY` (`2u`) on every `IRP_MJ_CREATE` reply
  (including error replies) and never on other frames. When `K > 0`
  `NT_SUCCESS` create replies are unmatched, cancelled, or fail completion,
  `0x812` rewrites them in place (zero pool allocations) into `K` 128-byte
  `0x21` frames (`Length == HeaderSize == DOKAN_EVENT_CONTEXT_V3_0_SIZE`,
  `SerialNumber == 0`, carrying `Context` and `ORPHAN_CREATE_CONTEXT`),
  including when `Context == 0`, and skips pulling, arming, and waiting. Never
  retransmit an already-accepted `CREATE_REPLY`. If `0x812` itself fails (for
  example `STATUS_NO_SUCH_DEVICE` during teardown), `METHOD_BUFFERED` returns
  no `0x21` frames and callers must reconcile remaining opens at unmount.
- **Typed `Operation` reply arms and cleanup flags:**
  - `Create` (32 B): `DOKAN_CREATE_REPLY_DIRECTORY` (`1u`),
    `DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS` (`2u`, required on
    `MAXIMUM_ALLOWED` opens and forbidden otherwise; #1727, #1735), and
    `DOKAN_CREATE_REPLY_HAS_SIZES` (`4u`). On `STATUS_SUCCESS`, `dokan3.sys`
    requires `Operation.Create.Information` to match `SL_OPEN_TARGET_DIRECTORY`
    (`FILE_EXISTS` or `FILE_DOES_NOT_EXIST`) or the effective disposition
    (read-only `FILE_OPEN_IF` is treated as `FILE_OPEN`): `FILE_OPEN` ->
    `FILE_OPENED`, `FILE_CREATE` -> `FILE_CREATED`, `FILE_OPEN_IF` ->
    `FILE_OPENED`/`FILE_CREATED`, `FILE_OVERWRITE` -> `FILE_OVERWRITTEN`,
    `FILE_OVERWRITE_IF` -> `FILE_OVERWRITTEN`/`FILE_CREATED`, `FILE_SUPERSEDE`
    -> `FILE_SUPERSEDED`/`FILE_CREATED`. It also requires
    `DOKAN_CREATE_REPLY_DIRECTORY` on `SL_OPEN_TARGET_DIRECTORY`, forbids it on
    non-target-directory `FILE_SUPERSEDE`/`FILE_OVERWRITE`/`FILE_OVERWRITE_IF`,
    and requires it to agree with `FILE_DIRECTORY_FILE`,
    `FILE_NON_DIRECTORY_FILE`, and the live FCB type (including closed
    regular-file FCBs with an active `DataSectionObject` or
    `ImageSectionObject`; closed FCBs resurrected from the GC list with no
    active section may change type). Violations fail with
    `STATUS_INVALID_PARAMETER`, `Information == 0`, and inline `0x21`. On
    `!NT_SUCCESS`, `Information` keeps `FILE_EXISTS` only on
    `STATUS_OBJECT_NAME_COLLISION` and `FILE_DOES_NOT_EXIST` on other failure
    statuses, clamping all other values to `0`.
  - `Read` (8 B): `CurrentByteOffset` is removed; `Flags` and `DirectLength`
    must be `0` on `0x812`.
  - `Write` (32 B): `BytesWritten` replaces `BufferLength`;
    `DOKAN_WRITE_REPLY_HAS_END_OFFSET` (`1u`) is required on non-empty
    non-paging `FILE_WRITE_TO_END_OF_FILE` writes with
    `EndOffset >= BytesWritten` (#1737), alongside optional `HAS_SIZES` (`2u`),
    `GROWTH_KNOWN` (`4u`), and `EOF_EXTENDED` (`8u`).
  - `SetFile` (32 B): replaces `Operation.Delete` and drops the `DeletePending`
    echo (the driver applies the validated request's delete intent).
    `DOKAN_SETFILE_REPLY_HAS_SIZES` (`1u`) is valid only on
    `FileAllocationInformation` and `FileEndOfFileInformation`; `Outcome`,
    `NotifyFilter`, and `Reserved0` must be `0`.
  - `Security` (8 B): on `STATUS_BUFFER_OVERFLOW`, `LengthNeeded` must be
    strictly greater than the caller's `QuerySecurity.Length` and in
    `[20, 131220]` (`DOKAN_MAX_SELF_RELATIVE_SD_BYTES`), with
    `BufferLength == 0` and `Reserved0 == 0`; on `STATUS_SUCCESS`,
    `LengthNeeded` must be `0`.
  - `Cleanup`, `Directory`, `ResetTimeout`, and `AccessToken` (8 B each):
    `Cleanup` carries `Flags` (`0`) and `Outcome` (`0u..3u`); `Directory` and
    `ResetTimeout` require `Reserved0 == 0`; `AccessToken` carries
    `ULONG64 Handle` (replacing pointer-sized `HANDLE` in 2.3.1).
  - `CLEANUP_CONTEXT.Flags`: `DOKAN_CLEANUP_FLAG_HANDLE_DELETE_ON_CLOSE` (`1u`)
    and `DOKAN_CLEANUP_FLAG_OPEN_CANCELLED` (`2u`). Bit `2u` is **report-only**
    when `FO_FILE_OPEN_CANCELLED` is already set at `IRP_MJ_CLEANUP` dispatch
    (it does not suppress `FILE_DELETE_ON_CLOSE` or close-time notifications;
    on tested Windows builds, `FltCancelFileOpen` and `IoCancelFileOpen` set
    `FO_FILE_OPEN_CANCELLED` after `IRP_MJ_CLEANUP` completes).
- **Directory-entry 3.0.0 caller contract:** `IRP_MJ_DIRECTORY_CONTROL` reply
  `FileName` and `ShortName` values must not contain `U+0000`, backslash
  (`U+005C`), `'/'`, or `':'` (`"."` and `".."` remain valid whole `FileName`
  entries). `dokan3.sys` rejects replies violating this rule, non-zero
  `NT_SUCCESS` directory replies, multi-entry `STATUS_SUCCESS` replies when
  `SL_RETURN_SINGLE_ENTRY` is set, and truncated `STATUS_BUFFER_OVERFLOW`
  replies ending in an odd partial code unit shorter than the caller buffer
  with `STATUS_INVALID_PARAMETER`, `Information == 0`, and no cursor advance
  (rewinding `SL_RESTART_SCAN` without `SL_INDEX_SPECIFIED`).
- **Query-information 3.0.0 caller contract:** `dokan3.sys` enforces the
  `IRP_MJ_QUERY_INFORMATION` allowlist at both dispatch and completion,
  forwarding only the 10 fixed-size classes (`FileBasicInformation` 40 B,
  `FileStandardInformation` 24 B, `FileInternalInformation` 8 B,
  `FileEaInformation` 4 B, `FileNetworkOpenInformation` 56 B,
  `FileAttributeTagInformation` 8 B, `FileStandardLinkInformation` 12 B,
  `FileIdInformation` 24 B, `FileStatInformation` 72 B,
  `FileStatLxInformation` 96 B), `FileAllInformation` (minimum 100 B header),
  and `FileStreamInformation` (minimum 24 B header, when
  `DOKAN_EVENT_ALTERNATIVE_STREAM_ON` is set). `FileNameInformation`,
  `FileNormalizedNameInformation`, `FilePositionInformation`, and (when
  `DOKAN_ENABLE_NETWORK_FS` is enabled) `FileNetworkPhysicalNameInformation`
  remain handled by `dokan3.sys` without IPC. Unsupported classes fail before
  IPC with `STATUS_NOT_IMPLEMENTED` for `FileAlternateNameInformation` and
  `FileCompressionInformation` and `STATUS_INVALID_PARAMETER` otherwise. At
  completion, non-zero `NT_SUCCESS` replies fail with
  `STATUS_INVALID_PARAMETER`, and non-output `NT_WARNING` / `NT_ERROR` replies
  preserve their status with `Information == 0` (only `STATUS_SUCCESS` and
  `FileStreamInformation` `STATUS_BUFFER_OVERFLOW` copy reply bytes;
  `FileAllInformation` may still return `STATUS_BUFFER_OVERFLOW` when the
  kernel appends `FileName`). Fixed-size `STATUS_SUCCESS` replies must have
  exact `BufferLength` (replies exceeding `QueryFile.Length` fail with
  `STATUS_INSUFFICIENT_RESOURCES`, and other mismatches fail with
  `STATUS_INVALID_PARAMETER`), `AllocationSize` and `EndOfFile` must be
  non-negative across `FileAllInformation`, `FileStandardInformation`,
  `FileNetworkOpenInformation`, `FileStatInformation`, and
  `FileStatLxInformation`, and non-empty `FileStreamInformation` replies must
  be 8-byte-aligned, non-truncated chains with non-negative `StreamSize` and
  `StreamAllocationSize` and `StreamName` free of `U+0000`, backslash
  (`U+005C`), and `'/'` (`':'` allowed; `BufferLength == 0` remains valid on
  `STATUS_SUCCESS` and `STATUS_BUFFER_OVERFLOW`).
- **Control FSCTLs and extension boundary:** `FSCTL_SET_DEBUG_MODE` (`0x801`)
  rejects bits outside `DOKAN_DEBUG_VALID_MASK` (`0x7u`).
  `FSCTL_ACTIVATE_KEEPALIVE` (`0x80F`) and `FSCTL_NOTIFY_PATH` (`0x813`,
  `0x0009204Cu`, moved from `0x810`) run on direct control handles; the legacy
  magic keepalive/notification filenames are removed. `FSCTL_VOLUME_LABEL`
  (`0x810`, `0x00092040u`) and `FSCTL_UNLOAD` (`0x814`, `0x00092050u`) are
  pinned. Function codes `0x800..0x8FF` belong to upstream (`0x802..0x803`
  retired, `0x807..0x80A` unused, `0x815..0x81C` comment-reserved for `3.x`),
  and `0x900..0x9FF` are permanently reserved for implementation-private
  extensions (use private FSCTLs instead of appending to shared structs). Bits
  `56..63` (`0xFF00000000000000ULL`: `DOKAN_EVENT_PRIVATE_MASK`,
  `DOKAN_OPTION_PRIVATE_MASK`, `DOKAN_FEATURE_PRIVATE_MASK`) are never assigned
  or rejected by standard upstream code.

## 9. Draft PR Rebase Checklist and ABI Freeze Status

### Rebase Checklist for Open Draft PR #1405 (`dokan_np`)

Draft PR #1351 is already closed and superseded by merged #1700. When rebasing
open draft PR #1405 onto `master`:

- **Align with `dokan/dokanc.h` and exports (#1730):** Remove references to
  `DokanUseStdErr` and `DokanDebugMode`; keep `DokanMountPointsCleanUp` in
  `dokan/dokani.h`, `NT_SUCCESS` guarded, and internal log helpers under
  `DOKAN_EXPORTING`; keep `DokanNetworkProviderInstall` and
  `DokanNetworkProviderUninstall` marked `PRIVATE` in `dokan/dokan.def`
  (resolve via `GetProcAddress` outside `dokan3.dll`), and keep
  `scripts/ci/check_dokan_exports.py` passing (26 public + 6 `PRIVATE`).
- **Drop `sys/public.h` from `dokan_np` (#1732):** Keep `#include "public.h"`
  and the `../sys` include directory removed from `dokan_np/` and
  `dokan_np/dokan_np.vcxproj`.
- **Use the `DOKAN_MOUNT_POINT_INFO` arena (#1732):** Switch
  `DokanGetMountPointList` / `DokanReleaseMountPointList` callers in
  `dokan_np/` and `tests/np/` to `const DOKAN_MOUNT_POINT_INFO *`, walk with
  `DOKAN_NEXT_MOUNT_POINT_INFO` bounded by `*nbRead` (no `list[i]`; do not
  dereference when `*nbRead == 0`, still release the sentinel), and drop
  fixed-array `ARRAYSIZE` / `MAX_PATH` / 64-`WCHAR` `UNCName` assumptions.
- **Match normalized fields (#1711, #1732):** Expect stripped `MountPoint`
  values (`X:\` and `C:\...`, no `\DosDevices\` prefix), `Type` values
  `DOKAN_DISK_FILE_SYSTEM` (`0u`) / `DOKAN_NETWORK_FILE_SYSTEM` (`1u`), and
  `DOKAN_OPTION_*` flags (for example
  `DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE` instead of
  `DOKAN_EVENT_ENABLE_NETWORK_UNMOUNT`).
- **Preserve fixes and update test mounts:** Keep the `NPGetConnection`
  `CopyMemory` length fix from #1732 (copying only `UNCName` bytes, excluding
  the prepended backslash), and update `tests/np/` mount helpers for `int`
  `DokanInit`/`DokanShutdown`, `StructSize`, packed `DOKAN_VERSION`, and
  `DOKAN_OPTION_NETWORK` drive-letter and non-empty `UNCName` privilege rules.

### Gate 1 and Gate 2 Freeze Checklist

- **Gate 1 (#1381, kernel wire ABI):** `sys/public.h` and
  `sys/abi_static_asserts.c` are locked by the wire-ABI freeze
  (#1711, #1714, #1718, #1720, #1721, #1722, #1724, and #1726, with kernel
  reply consumption in #1727), compiled in CI under user-mode `/Zp1` (`Win32`,
  `x64`, `ARM64`) and kernel-mode `NTDDI_WIN10_FE` (`x64`, `ARM64`).
- **Gate 2 (#1382, userland SDK ABI):** `dokan/dokan.h`, `dokan/dokan.def`
  (26 public + 6 `PRIVATE`), and `dokan/dokan_abi_static_asserts.c` locked
  across #1729, #1730, #1731, #1732, #1733, #1734, #1735, #1737, and #1738,
  compiled in CI under `/Zp1` (`Win32`, `x64`, `ARM64`) with
  `scripts/ci/check_dokan_exports.py` verifying `dokan3.lib` and `dokan3.dll`.
- **Combined long-path and long-UNC coverage:** Kernel dynamic `DOKAN_CONTROL`
  strings (#1728) and user-mode dynamic `DOKAN_INSTANCE` /
  `DOKAN_MOUNT_POINT_INFO` arena (#1732) are covered end to end in
  `tests/driver_test/` by
  `IoctlSecurityAndBoundsSuite.SdkLongDirectoryMountPointRoundTripsAndUnmounts`
  and `UncRoutingSuite.SdkLongUncNameMountsListsAndNotifies` (plus raw-FSCTL
  `LongDirectoryMountPointRoundTripsAndReleases` and
  `RawLongUncNameRoundTripsAndRoutesThroughMup`).
- **Issue #1401 ABI-affecting items and remaining scope:** All ABI-affecting
  items from the #1401 kernel audit are folded above with no further
  struct-layout changes. Remaining non-layout #1401 hardening changes are
  tracked separately for the 3.0.0 release; do not assume their runtime
  enforcement (such as kernel-side directory-entry character rejection) is
  active until each respective change merges.
- **`master` push CI gate:** All six `master` push workflows (`Build and Test`
  including all 15 Driver Verifier VM shards and `Win32` WoW64 coverage,
  `FsTest Real NTFS Conformance`, `CodeQL`, `CodeQL Driver (WHCP)`,
  `SonarCloud`, and `Documentation`) passed on the merged code commit covering
  PRs #1726, #1728, and #1738 (`7152e503cc`; `CodeQL Driver (WHCP)` ran its
  `full` and `minimal` `dokan3.sys` analyses on `66ed76664a`, the last
  `sys/`-touching commit, and skipped analysis on `7152e503cc`).
