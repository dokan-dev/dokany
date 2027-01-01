# Change Log
All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](http://keepachangelog.com/) and this project adheres to [Semantic Versioning](http://semver.org/).

## [Unreleased] - 3.0.0.1000

### Added

- Documentation - Add the Dokan 2.x-to-3.0 C/C++, FFI, and standalone wire-ABI
  migration guide (`documentations/migration-3.0.md`), including the draft PR
  #1405 rebase checklist and Gate 1/2 freeze checklist, register it in
  `documentations/Doxyfile`, and sync `documentations/mainpage.md` (#1381,
  #1382).
- Library / CI / Testing - Add `DokanGetActiveFeatures`,
  `DOKAN_INIT_OPTIONS`, `DOKAN_LOG_CALLBACK`, `DOKAN_LOG_LEVEL_*`,
  `DOKAN_INIT_FLAG_{DEBUG,STDERR}`, `DOKAN_OPTION_POSIX_UNLINK_RENAME`
  (`1ULL << 13`), `DOKAN_OPTION_{VALID_STANDARD_MASK,PRIVATE_MASK}`,
  `DOKAN_FEATURE_{NETWORK_FS,OPTIONAL_FSCTLS,PRIVATE_MASK}`,
  `DOKAN_IRP_TIMEOUT_{DEFAULT,MIN,MAX}_MS` (`15000u`/`15000u`/`300000u`),
  `#ifndef`-guarded NT `FILE_*` create-option and
  `FILE_SUPERSEDED`..`FILE_DOES_NOT_EXIST` constants,
  `DOKAN_NEXT_MOUNT_POINT_INFO`, and `PCDOKAN_MOUNT_POINT_INFO` in
  `dokan/dokan.h`. Add Gate 2 compile-time ABI assertions in
  `dokan/dokan_abi_static_asserts.c` (checked in CI under `/Zp1` +
  `DOKAN_REQUIRE_ZP1` + `/WX` on Win32, x64, and ARM64), C11/C++20 header
  checks in `tests/driver_test/`, and `scripts/ci/check_dokan_exports.py`
  enforcing 26 public `dokan3.lib` exports plus 6 `PRIVATE` exports (32 in
  `dokan3.dll`) across Win32, x64, and ARM64 (#1729, #1730, #1731, #1732,
  #1735, #1738, #851, #1382, #1395, #1398, #1659).
- Kernel / CI - Publish `DOKAN_DEBUG_*` and `DOKAN_DEBUG_VALID_MASK` (`0x7u`),
  `DOKAN_FEATURE_{NETWORK_FS,OPTIONAL_FSCTLS}` (reported from active build
  gates via `DokanGetSupportedFeatures()`),
  `DOKAN_{MIN,MAX}_{SECTOR,ALLOCATION_UNIT}_SIZE`,
  `DOKAN_DRIVER_INFO_UNC_REGISTER_FAILED` (`64u`),
  `DOKAN_MAX_SELF_RELATIVE_SD_BYTES` (`131220u`), `*_V3_0_SIZE` constants, and
  comment-only `3.x` slot reservations (`0x815..0x81C`, `DOKAN_EVENT_*` bits
  `14..18`, `DOKAN_FEATURE_*` bits `2..30`, `DOKAN_IRP_*` `0x22`) in
  `sys/public.h`. Expand `sys/abi_static_asserts.c` to pin all 15 full 32-bit
  FSCTL `CTL_CODE`s, all 14 `DOKAN_EVENT_*` bits, and all wire struct layouts,
  with CI compile checks under user-mode `/Zp1` (Win32/x64/ARM64) and
  kernel-mode `NTDDI_WIN10_FE` (x64/ARM64) (#1711, #1714, #1718, #1721, #1724,
  #1726, #1381, #1388, #1401).
- Kernel / Library / Control / Testing / CI - Add privileged, rebootless driver
  unload via `FSCTL_UNLOAD` (`0x814`, `0x00092050`, gated behind
  `DOKAN_ENABLE_OPTIONAL_FSCTLS`), `DokanDriverUnload()` in `dokan3.dll`, and
  `dokanctl /s`: tracks active control handles (Dekker gate against
  `UnloadState`), disk devices/handles (`ActiveRefCount` ->
  `ActiveDiskDevices`), and queued work items (`ActiveWorkItems`), returns
  `STATUS_DEVICE_BUSY` while any mount, mount entry, disk device, extra control
  handle, or work item remains active, rejects `FSCTL_EVENT_START` with
  `STATUS_DELETE_PENDING` once unloading, calls `ZwUnloadDriver` via
  `RunAsSystem`, unregisters and deletes the global/filesystem control devices
  while pinning `DOKAN_GLOBAL` until `DokanUnload` releases its `ERESOURCE`s,
  defers `g_DokanGlobalDeviceObject` publication and `IoRegisterFileSystem`
  until `DriverEntry` completes fallible initialization
  (`DokanRegisterGlobalFileSystems` / `FsRegistered`), pairs
  `IOCTL_MOUNTMGR_VOLUME_ARRIVAL_NOTIFICATION` with
  `IOCTL_MOUNTMGR_VOLUME_REMOVAL_NOTIFICATION` on Windows 10 2004+ so Mount
  Manager drops non-PnP device records on unmount, seeds the initial `MountId`
  on every load when `DOKAN_ENABLE_OPTIONAL_FSCTLS` is enabled so same-boot
  reloads avoid reusing a volume GUID against retained Mount Manager records or
  stale per-session symbolic links, adds `UnloadSuite` in `driver_test`, and
  unloads `dokan3.sys` at the end of each CI VM shard to assert zero Driver
  Verifier leaks and matching load/unload counts (#1387, #1408).
- Kernel / Testing - Add `FSCTL_VOLUME_LABEL` (`0x810`, `0x00092040`) returning
  the NUL-terminated `VOLUME_LABEL` string via the pure-C11 helper
  `DokanCoreCopyVolumeLabel` (`sys/core/volume_label.{h,c}` with
  `tests/sys_core/volume_label_test.cpp`) and track successful queries in
  `VOLUME_METRICS.FsctlVolumeLabelCount` (#1397).
- Packaging / CMake - Add relocatable `DokanConfig.cmake` and
  `DokanConfigVersion.cmake` (`SameMajorVersion`, `Dokan::dokan` and optional
  `Dokan::fuse` imported targets, x64/Win32/ARM64 dispatch), package them in
  `Dokan_x64.msi` and `Dokan_ARM64.msi` with CMake Windows Package Registry
  registration, add `tests/packaging/` CMake consumer tests, and update the
  `dokany3` Chocolatey package for dual-architecture (`x64`/`ARM64`) silent
  install/uninstall, `/DevFiles` parameter support, and generated SHA-256
  `VERIFICATION.txt` (#1402, #1385).
- Installer / Docs - Add in-place 3.x minor/patch `MajorUpgrade` support
  (`Schedule="afterInstallInitialize"`, stable `DokanLibrary-3` install path,
  `UPGRADINGPRODUCTCODE` uninstall guard, and idempotent service/network
  provider reconciliation), WiX dependency provider registration
  (`DokanLibrary_3_x64` / `DokanLibrary_3_ARM64`), stable
  `HKLM\SOFTWARE\Dokan\DokanLibrary3` discovery metadata, enabled Repair
  support, per-DLL `System32`/`SysWOW64` MSI components, and
  `documentations/packaging.md` (#321, #322, #425, #1385).
- Kernel / Testing - Add portable pure-C11 (`uint16_t`-only) `sys/core/`
  modules (`wire_validate`, `path_rules`, `irp_math`) with GoogleTest CMake
  suite (`tests/sys_core/`), enable `stdc11` in `sys/sys.vcxproj` and
  `dokan/dokan.vcxproj`, and add Layer 2 compile-time ABI assertions in
  `sys/abi_static_asserts.c` (#1409).
- FsTest - Add standalone C++20 NTFS conformance test suite and CLI runner (`tests/fstest/`: `ntfs_helpers`, 472-test `ntfs_suite` across 12 NTFS domains, `dokan_fstest.exe` baseline/scorecard runner, `memfs`/`mirror` baseline manifests, and `CONFORMANCE_GAPS.md` defect catalog) (#1365).
- Documentation - Add `winget` installation instructions (#1319).

### Changed

- **Breaking (3.0 API/ABI)** - Library / Control / FUSE / Samples / Testing -
  Finalize and lock the Gate 2 userland SDK ABI in `dokan/dokan.h`,
  `dokan/dokanc.h`, and `dokan/dokan.def` (superseding earlier `[Unreleased]`
  pre-freeze sizes and `DOKAN_VERSION = 300`; see
  `documentations/migration-3.0.md`) (#1382, #1398):
  - **Header hygiene and opaque handle (#1729):** Wrap all public structs in
    `#pragma pack(push, 8)` / `pack(pop)`, rename `_EXPORTING` to
    `DOKAN_EXPORTING`, change `DOKAN_HANDLE` from `VOID *` to
    `struct DOKAN_HANDLE__ *`, parenthesize negative `DOKAN_*` return codes
    (marking `DOKAN_DRIVE_LETTER_ERROR` `-2` reserved/unused), and require
    `DokanUnregisterWaitForFileSystemClosed` for wait handles returned by
    `DokanRegisterWaitForFileSystemClosed`.
  - **Lifecycle, logging, and `PRIVATE` exports (#1730, #851, #1395):** Change
    `DokanInit(const DOKAN_INIT_OPTIONS *)` (`16`/`24` B, `NULL` for defaults,
    validated on every call and applied on `0 -> 1`) and `DokanShutdown(VOID)`
    to `SRWLOCK`-serialized, reference-counted `int` `DOKAN_*` returns with
    `SetLastError` (no SEH `RaiseException`), adding
    `DOKAN_NOT_INITIALIZED_ERROR` (`-8`), `DOKAN_INVALID_PARAMETER_ERROR`
    (`-9`), and `DOKAN_RESOURCE_ERROR` (`-10`). Mark the 6 non-SDK control
    exports (`DokanServiceInstall`, `DokanServiceDelete`,
    `DokanNetworkProviderInstall`, `DokanNetworkProviderUninstall`,
    `DokanSetDebugMode`, `DokanDriverUnload`) `PRIVATE` in `dokan/dokan.def`
    (resolved via `GetProcAddress` in `dokanctl`), guard `NT_SUCCESS`, and
    gate internal log helpers in `dokan/dokanc.h` under `DOKAN_EXPORTING`.
  - **Packed version, `DOKAN_OPTIONS`, and `DOKAN_OPERATIONS` (#1731, #851,
    #1388, #1392, #1394, #1395, #1659):** Widen `DOKAN_OPTIONS.Version` to
    `ULONG` with cast-free `DOKAN_MAKE_VERSION` and
    `DOKAN_VERSION_{MAJOR,MINOR,PATCH}` (`DOKAN_VERSION` and
    `DOKAN_MINIMUM_COMPATIBLE_VERSION` = `0x00030000u`; accepts newer `3.x`
    minor/patch, rejects other majors with `DOKAN_VERSION_ERROR`), updating
    `dokanctl /v` and standalone `scripts/set_assembly_version.ps1`. Relayout
    `DOKAN_OPTIONS` (`88`/`112` B, align 8) with `StructSize`,
    `RequestedFeatures`, `RequiredFeatures`, `LogLevel`, `Reserved0[3]`,
    `const VOID *VolumeSecurityDescriptor` (replacing the inline 16 KiB array;
    requires a valid self-relative descriptor with a present, non-`NULL` DACL,
    DACL-only apply), `LogCallback`, `LogContext`, and `ReservedPtr`, and
    prepend `StructSize` + `Reserved0` to `DOKAN_OPERATIONS` (`104`/`200` B;
    ignores complete unknown trailing callback pointers, rejects partial
    tails). Change `DokanMain` and `DokanCreateFileSystem` to accept `const`
    pointers and deep-copy them into a library-owned snapshot, populate
    `*DokanInstance` before `Mounted`, decouple `DOKAN_OPTION_STDERR` from
    `DOKAN_OPTION_DEBUG` without mutating `DokanInit` globals, reject unknown
    standard `Options` bits (`14..55`) and invalid geometry with
    `DOKAN_INVALID_PARAMETER_ERROR`, and gate `FILE_RENAME_POSIX_SEMANTICS` on
    `DOKAN_OPTION_POSIX_UNLINK_RENAME` (enabled in `dokan_mirror` and
    `dokan_memfs`).
  - **`DOKAN_MOUNT_POINT_INFO` arena and dynamic strings (#1732, #136, #1328,
    #1388, #1394):** Replace the fixed-array `DOKAN_MOUNT_POINT_INFO` with a
    single-allocation, 8-byte-aligned `LPCWSTR` arena (`40`/`56` B; walk via
    `DOKAN_NEXT_MOUNT_POINT_INFO`, no `list[i]`; non-`NULL` empty-list
    sentinel when `*nbRead == 0`). Update `DokanGetMountPointList` and
    `DokanReleaseMountPointList` to `const` pointers, expose
    `DOKAN_DISK_FILE_SYSTEM` (`0u`) / `DOKAN_NETWORK_FILE_SYSTEM` (`1u`),
    translate `MountOptions` from `DOKAN_EVENT_*` to `DOKAN_OPTION_*`, and
    strip leading `\DosDevices\` prefixes (`\DosDevices\X:` -> `X:\`). Replace
    fixed `DOKAN_INSTANCE` string arrays with heap-allocated `PWSTR`s (up to
    `32754` `MountPoint` and `32766` `UNCName` `WCHAR`s), and drop
    `sys/public.h` and `../sys` from `dokan_np`.
  - **`DOKAN_FILE_INFO` and probe/nested isolation (#1733, #1401, #1461,
    #1571, #1660):** Relayout `DOKAN_FILE_INFO` (`56`/`64` B, align 8) with
    `StructSize`, `Flags` (`DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED`,
    `DOKAN_FILE_INFO_FLAG_CHILD_PROBE`, `DOKAN_FILE_INFO_FLAG_NESTED`,
    `DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE`), `FcbId`, `LockKey`,
    `Reserved0`, `const DOKAN_OPTIONS *DokanOptions`, and `ReservedPtr`, moving
    directory fill state off `ProcessingContext` onto internal
    `DOKAN_IO_EVENT`. Isolate `SL_OPEN_TARGET_DIRECTORY` child probes
    (`FcbId = 0`, `CHILD_PROBE`, `DokanContext` valid only during probe
    `ZwCreateFile`) and tag nested `GetVolumeInformation` /
    `GetFileInformation` calls with `NESTED`. Update `dokan_mirror` and
    `dokan_memfs` to clear latched per-handle `FILE_DELETE_ON_CLOSE` on
    `OPEN_CANCELLED` when `DeletePending == FALSE` and
    `HANDLE_DELETE_ON_CLOSE` is clear.
  - **Metadata structs and `NTSTATUS` fillers (#1734):** Add `StructSize` at
    offset 0 (zero implicit padding) to `DOKAN_BASIC_INFORMATION` (`40` B),
    `DOKAN_FILE_INFORMATION` (`80` B, `_Inout_`, adding `Flags` and
    `DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS` to preserve literal `0` and default
    to `FILE_ALL_ACCESS` when clear), `DOKAN_FIND_DATA` (`80`/`88` B), and
    `DOKAN_STREAM_DATA` (`32`/`40` B), validating `StructSize`, `Flags`,
    `ReservedPtr`, and zero tails on `DOKAN_FIND_DATA` and `DOKAN_STREAM_DATA`
    (and `Flags` plus unflagged `EffectiveAccess` on `DOKAN_FILE_INFORMATION`).
    Unify `PFillFindData` and `PFillFindStreamData` on `NTSTATUS` with
    `const DOKAN_FILE_INFO *`, and drop `PVOID FindStreamContext` from
    `FindStreams`.
  - **`ZwCreateFile` and security callbacks (#1735, #149, #316, #898, #1386,
    #1424):** Replace the 8-argument `ZwCreateFile` with `FileName`,
    `const DOKAN_CREATE_PARAMS *` (`48`/`56` B), `DOKAN_CREATE_RESULT *`
    (`32` B), and `DOKAN_FILE_INFO *`, removing
    `STATUS_OBJECT_NAME_COLLISION`-as-success in favor of explicit
    `Information` + `DOKAN_CREATE_RESULT_HAS_INFORMATION` (required on
    `FILE_OPEN_IF`, `FILE_OVERWRITE_IF`, and `FILE_SUPERSEDE`), forwarding
    `AllocationSize` and `DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED` /
    `SdAssignStatus`, supporting optional `DOKAN_CREATE_RESULT_HAS_SIZES`,
    rejecting non-zero `NT_SUCCESS` (including `STATUS_PENDING`), and
    enforcing mandatory `DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS` (wire
    `DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS`) on `MAXIMUM_ALLOWED` opens in
    both `dokan3.dll` and `dokan3.sys` (retiring rejected opens with
    `OPEN_CANCELLED` / `0x21`). Tighten `DOKAN_UNICODE_STRING.Buffer` to
    `PCWSTR` and `DOKAN_ACCESS_STATE.SecurityDescriptor` to `const VOID *`,
    and pass `SECURITY_INFORMATION` by value to `GetFileSecurity` and
    `SetFileSecurity` (`const VOID *SecurityDescriptor` on `SetFileSecurity`).
  - **`WriteFile`, `Cleanup`, and `SetAllocationSize` (#1737, #1555, #1642,
    #1643):** Replace `WriteFile`'s `LPDWORD NumberOfBytesWritten` with
    `DOKAN_WRITE_RESULT *` (`40` B, placed after `Offset`), add
    `DOKAN_MUTATION_RESULT *` (`32` B) to `VOID Cleanup` (reporting
    `DOKAN_CLEANUP_OUTCOME_*` `0u..3u` while outward `IRP_MJ_CLEANUP` stays
    `STATUS_SUCCESS`) and `SetAllocationSize`
    (`DOKAN_MUTATION_RESULT_HAS_SIZES`), normalize `CloseFile` to `VOID`,
    reject non-zero `NT_SUCCESS` (including `STATUS_PENDING`) on `WriteFile`
    and `SetAllocationSize`, and require `DOKAN_WRITE_RESULT_HAS_END_OFFSET`
    (wire `DOKAN_WRITE_REPLY_HAS_END_OFFSET`) on non-empty non-paging
    `FILE_WRITE_TO_END_OF_FILE` writes in both `dokan3.dll` and `dokan3.sys`
    (via `DokanCoreValidateIoReply` in `sys/core/irp_math.c`).
  - **`GetVolumeInformation` and `LockFile`/`UnlockFile` (#1738, #1353):**
    Replace the 8-argument `GetVolumeInformation` with
    `(DOKAN_VOLUME_INFORMATION *, const DOKAN_FILE_INFO *)` (`56`/`64` B;
    64-bit `VolumeSerialNumber` cached per instance,
    `DOKAN_VOLUME_INFO_HAS_CREATION_TIME`, `SupportsObjects`, `WCHAR`-counted
    buffers; rejects non-zero `NT_SUCCESS` and `STATUS_BUFFER_OVERFLOW`). Widen
    `LockFile` and `UnlockFile` `ByteOffset`/`Length` to `ULONGLONG`, add
    `ULONG Key` (mirrored into `DOKAN_FILE_INFO.LockKey`) and `LockFile`
    `LockFlags` (`DOKAN_LOCK_EXCLUSIVE`, `DOKAN_LOCK_FAIL_IMMEDIATELY`,
    translated without leaking WDK `SL_*`), reject non-zero `NT_SUCCESS`, and
    document the 3.0.0 directory-entry name caller contract (no `U+0000`,
    backslash, `'/'`, or `':'`).
- **Breaking (3.0 Wire ABI)** - Kernel / Library / Testing - Finalize and lock
  the Gate 1 architecture-invariant wire ABI in `sys/public.h` across Win32
  (WoW64), x64, and ARM64 (superseding earlier `[Unreleased]` pre-freeze
  layouts and mount-flag rejection behavior from #1675; see
  `documentations/migration-3.0.md`) (#1381, #1388):
  - **Wire hygiene and prefix copies (#1711, #1401):** Wrap `sys/public.h`
    structs in `#pragma pack(push, 8)` / `pack(pop)`, guard
    `DOKAN_DRIVER_VERSION` (`0x0000300u`, opaque unsigned epoch compared with
    `!=`), reject `FSCTL_SET_DEBUG_MODE` bits outside `0x7u`, copy the largest
    complete known version prefix in `FSCTL_GET_VOLUME_METRICS` (`72` B),
    encode `EVENT_MOUNT_POINT_INFO.Type` (`48` B) as `0u`/`1u`, and enforce
    the `SerialNumber == 0` no-reply rule in `dokan3.dll`.
  - **`EVENT_START` / `EVENT_DRIVER_INFO` negotiation (#1714, #879, #1401,
    #1638):** Expand `EVENT_START` to `96` B (`SectorSize`,
    `AllocationUnitSize`, `RequiredFeatures`) and `EVENT_DRIVER_INFO` to
    `184` B (`ActiveFeatures`, `DetailStatus`, `Reserved1`). Add the two-tier
    `FSCTL_EVENT_START` failure channel (Tier 1 direct IRP failure for
    undersized/malformed/overlapping framing, invalid
    `VolumeSecurityDescriptor` including missing `SE_DACL_PRESENT` or `NULL`
    DACL, `STATUS_ACCESS_DENIED`, and pre-publication runtime errors; Tier 2
    `STATUS_SUCCESS` + `DOKAN_START_FAILED` + `DetailStatus` +
    `SupportedFeatures` with zeroed device fields for negotiation/semantic
    failures, including empty `MountPoint`, unknown standard `Flags`, non-zero
    unknown tail, `NETWORK` or `CURRENT_SESSION` with `MOUNT_MANAGER`, and
    non-empty `UNCName` on non-network mounts), masking bits `56..63` before
    standard checks and propagating `DetailStatus` via `SetLastError` in
    `dokan3.dll`.
  - **Per-mount geometry, POSIX rename gate, and open-by-ID (#1718, #149,
    #1401, #1638, #1659):** Validate and propagate `SectorSize` (power of two
    in `[512, 32768]`) and `AllocationUnitSize` (power of two in
    `[512, 32 MiB]`, `>= SectorSize`) to disk and network
    `DEVICE_OBJECT::SectorSize`, disk geometry, pre-start size queries, and
    `DokanSetPositionInformation`. Add `DOKAN_EVENT_POSIX_UNLINK_RENAME`
    (`1ULL << 13`), rejecting `FILE_RENAME_POSIX_SEMANTICS` when unset and
    `FILE_DISPOSITION_POSIX_SEMANTICS` unconditionally with
    `STATUS_NOT_SUPPORTED`. Reject `FILE_OPEN_BY_FILE_ID` with
    `STATUS_NOT_IMPLEMENTED` in `DokanDispatchCreate` before path logging or
    dispatch.
  - **Strict-FIFO pull floor (#1720):** On `FSCTL_EVENT_PROCESS_N_PULL`
    (`0x812`), require `OutputBufferLength == 0` or
    `>= EVENT_CONTEXT_MAX_SIZE` (32 KiB) when `DOKAN_EVENT_INFO_NO_PULL` (added
    in #1726) is clear, rejecting shortfalls with `STATUS_BUFFER_TOO_SMALL`
    (`Information == 0`) before applying replies or arming `HasEventWait`, and
    switch `DokanPullEventsLocked` to strict FIFO without queue rotation.
  - **64-bit `SerialNumber` and 128-byte frames (#1721, #1390, #1391, #1401,
    #1461):** Widen `SerialNumber` to `ULONG64`, shrink `EVENT_CONTEXT` from
    `176` to `128` B (`40` B header + `88` B `Operation`, adding `HeaderSize`,
    `Reserved0`, `EventFlags`, narrowing `Flags` to `UCHAR`), and relayout
    `EVENT_INFORMATION` (`136` B, `128` B header: rename `StructSize` to
    `Length`, move `Context` to offset 64, reserve `MetadataOffset` /
    `MetadataBytes` and `Reserved[6]`). Reject duplicate/unsorted batch
    serials and non-zero reserved fields before detaching any IRP, restrict
    `NONBLOCKING` and non-zero `PullEventTimeoutMs` to frame 0 of `0x812`
    (zero on `0x806`/`0x80B`/`0x80C` and trailing frames), and relax
    `FSCTL_GET_ACCESS_TOKEN` output length to `>= 128` B.
  - **Unified offsets, `CREATE_CONTEXT`, and 64-byte batch (#1722, #149, #316,
    #898, #1401, #1571, #1665):** Make every `EVENT_CONTEXT` payload offset
    relative to `EVENT_CONTEXT` (`>= HeaderSize` when present, `0` iff
    absent), expand `CREATE_CONTEXT` to `88` B (`AllocationSize`,
    `SecurityDescriptorLength`, `CreateFlags` with
    `DOKAN_CREATE_FLAG_SD_ASSIGN_FAILED`, `SdAssignStatus`, `Reserved0`),
    handle `SeAssignSecurity` by disposition (skip on `FILE_OPEN` /
    `FILE_OVERWRITE`, fail `FILE_CREATE` at dispatch, reject `FILE_CREATED`
    replies under `SD_ASSIGN_FAILED`), remove implicit padding from all
    sub-contexts (including `ULONGLONG` `LOCK_CONTEXT` ranges, `LOG_CONTEXT`,
    and `STAGED_CONTEXT`), restrict `FileFlags` to the closed 5-bit
    `DOKAN_EVENT_FILE_FLAGS_MASK` (`0x1F0u`), and 64-byte-align
    `DOKAN_IO_BATCH` (`EventContext[0]` at offset 64).
  - **Typed reply arms and strict `BufferLength` (#1724, #1175, #1401, #1403,
    #1424, #1555, #1642, #1643, #1661):** Require
    `BufferLength <= Length - 128` unconditionally (`0` on `0x806`, `0x80B`,
    `0x80C`, `SerialNumber == 0` frames, `IRP_MJ_WRITE`, and
    `IRP_MJ_QUERY_SECURITY` `STATUS_BUFFER_OVERFLOW`). Add typed `Create`,
    `Read`, `Write`, `SetFile`, `Cleanup`, `Security`, `Directory`,
    `ResetTimeout`, and `AccessToken` arms in `EVENT_INFORMATION.Operation`,
    moving write counts to `Operation.Write.BytesWritten` (dropping the
    `0 <= reported < written` append shim) and security overflow sizes to
    `Operation.Security.LengthNeeded` (requiring `> QuerySecurity.Length` and
    `[20, 131220]`), removing `Operation.Read.CurrentByteOffset` and the
    `Operation.Delete.DeletePending` echo (branching on validated request
    delete intent; `DOKAN_SETFILE_REPLY_HAS_SIZES = 1u`), and snapshotting
    reply fields across deferred writes and POSIX renames.
  - **Inline-only `0x21` orphan-create retirement (#1726, #1401, #1461,
    #1639):** Add `DOKAN_EVENT_INFO_CREATE_REPLY` (`2u`, required on every
    `IRP_MJ_CREATE` reply, forbidden elsewhere; `Context == 0` enforced on
    `0x812` for non-create, failed-create, and `SerialNumber == 0` frames),
    `DOKAN_EVENT_INFO_NO_PULL` (`4u`, frame 0 of `0x812` only, mutually
    exclusive with `NONBLOCKING`, bypassing the 32 KiB pull floor), and
    no-reply `DOKAN_IRP_ORPHAN_CREATE` (`0x21`, pinned to `128` B with
    `ORPHAN_CREATE_CONTEXT`). Require `OutputBufferLength >= C * 128` for `C`
    raw-`NT_SUCCESS` create replies (including `Context == 0` and
    `STATUS_PENDING`) and rewrite orphaned creates in place with zero pool
    allocations, retiring them in `dokan3.dll` via `Cleanup` + `CloseFile`
    (retiring `driver_test` `GAP-06`). Forward `FO_FILE_OPEN_CANCELLED` as
    report-only `DOKAN_CLEANUP_FLAG_OPEN_CANCELLED` (`2u`), and document
    non-elevated `DOKAN_EVENT_MOUNT_MANAGER` global-namespace delegation and
    the 3.0.0 directory-entry name caller contract.
- Kernel - Consume `EVENT_INFORMATION.Operation` reply fields in completion
  handlers (#1727, #1381, #1401, #1424, #1642, #1643): validate and apply
  `DOKAN_CREATE_REPLY_HAS_GRANTED_ACCESS` on `MAXIMUM_ALLOWED` opens (checking
  `SeSecurityPrivilege` with `SL_FORCE_ACCESS_CHECK` for newly granted
  `ACCESS_SYSTEM_SECURITY`, reconciling `Fcb->ShareAccess`, and re-checking
  writable user sections and active `SEC_IMAGE` mappings via
  `MmFlushImageSection`), apply `DOKAN_CREATE_REPLY_HAS_SIZES` and
  `DOKAN_SETFILE_REPLY_HAS_SIZES` under `Fcb->SizeLock`, emit
  `DOKAN_CLEANUP_FLAG_HANDLE_DELETE_ON_CLOSE` (`1u`) with provisional
  delete-pending tracking, and apply `Operation.Cleanup.Outcome` while keeping
  outward `IRP_MJ_CLEANUP` at `STATUS_SUCCESS`.
- Kernel - Replace fixed `DOKAN_CONTROL` `WCHAR` arrays (`MountPoint`,
  `UNCName`, `DeviceName`) with owned, NUL-terminated `NonPagedPoolNx`
  `UNICODE_STRING` fields, lifting `FSCTL_EVENT_START` limits to `32754` raw
  mount-point `WCHAR`s (`65508` B) and `32766` `UNCName` `WCHAR`s (`65532` B)
  and global `FSCTL_EVENT_RELEASE` normalization to `32766` normalized `WCHAR`s
  (#1728, #1381, #1394, #1401).
- **Breaking (3.0 API/ABI)** - Kernel / Library / FUSE / Samples / Docs /
  Testing - Make per-open `DOKAN_FILE_INFO.Context` and kernel
  `DokanCCB::UserContext` write-once in `ZwCreateFile` / `IRP_MJ_CREATE`
  without changing `DOKAN_FILE_INFO` or `sys/public.h` struct layouts (#1308,
  #1072, #1398, #1382, #1384):
  - Change `PFillFindData`, all 23 `DOKAN_OPERATIONS` callbacks other than
    `ZwCreateFile`, `DokanResetTimeout`, and `DokanOpenRequestorToken` from
    `PDOKAN_FILE_INFO` to `const DOKAN_FILE_INFO *` (`ZwCreateFile` keeps
    `_Inout_ PDOKAN_FILE_INFO`).
  - Stop writing `EVENT_INFORMATION.Context` back to `ccb->UserContext` in all
    8 non-create kernel completion handlers (`sys/read.c`, `sys/write.c`,
    `sys/directory.c`, `sys/fileinfo.c`, `sys/flush.c`, `sys/security.c`),
    remove `DOKAN_PENDING_RENAME::DeferredUserContext`, and document in
    `sys/public.h` that `EVENT_INFORMATION.Context` is consumed only on
    `IRP_MJ_CREATE` replies.
  - Stop writing `DokanFileInfo.Context` back to `DOKAN_OPEN_INFO::UserContext`
    in `ReleaseDokanOpenInfo` (`dokan/dokan.c`), change `UserContext` from
    `LONG64` to `ULONG64`, replace `CloseUserContext` with `CloseProcessId`,
    and pass a fresh zero-initialized `DOKAN_FILE_INFO` to `CloseFile` on
    `IRP_MJ_CLOSE` so deferred closes do not inherit flags, `ProcessId`, or
    `DokanContext` from the last in-flight request.
  - Update `dokan_mirror`, `dokan_memfs`, `dokan_fuse`, `dokan/dokan.h`, and
    `documentations/mainpage.md`. In `dokan_fuse`, guard `impl_file_handle`
    close/use and defer `delete` from `DeletePending` `cleanup` to `close_file`
    to fix a use-after-free and double-free, and remove the dead
    `IsDirectory = TRUE` write in `get_file_information`.
  - **Migration:** Update non-`ZwCreateFile` callback signatures to
    `const DOKAN_FILE_INFO *` and remove post-create writes to `Context` (such
    as `Context = 0` in `Cleanup`/`CloseFile`). Store mutable per-open state
    (backing `HANDLE`s, streaming `FindFiles` cursors) inside a synchronized
    per-open object freed in `CloseFile`. FFI bindings (such as `dokan-dotnet`)
    must keep a single pinned handle (for example, one `GCHandle` wrapping a
    mutable holder) alive from `ZwCreateFile` until `CloseFile` rather than
    freeing or replacing `Context` in `Cleanup`.
- Kernel - Propagate MUP UNC registration failures and make deregistration
  allocation-free (`sys/network.{h,c}`, `sys/event.c`, `sys/init.c`):
  pre-allocate `Dcb->MupDeregisterWorkItem` before calling
  `FsRtlRegisterUncProvider` (deregistering inline when already in
  `PsInitialSystemProcess` at `PASSIVE_LEVEL` with special kernel APCs enabled,
  otherwise queuing the tracked work item and waiting), record allocation,
  `RunAsSystem` (when the registration routine did not run), and
  `FsRtlRegisterUncProvider` failures in `Dcb->MupRegisterStatus`, return
  `DOKAN_START_FAILED` without adding
  `DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED` (reported as `DOKAN_START_ERROR`
  by `DokanMain` and `DokanCreateFileSystem` when no mount-point failure flag is
  set), and unwind the mount via `DokanEventRelease` with zeroed `DeviceNumber`
  and `MountId` (#1686, #1387, #1413).
- Kernel / Library - Require a privileged caller (`DokanIsCallerPrivileged`:
  `KernelMode`, or an unsandboxed caller that is an elevated administrator or
  has `SeLoadDriverPrivilege` enabled, with at least `SecurityImpersonation`
  when impersonating) for `DOKAN_OPTION_NETWORK`
  (`DOKAN_NETWORK_FILE_SYSTEM`) mounts with a non-empty `UNCName`, even when
  `DOKAN_OPTION_CURRENT_SESSION` is set, because `FsRtlRegisterUncProvider`
  registers a machine-global MUP provider visible across all sessions; otherwise
  `DokanEventStart` returns `STATUS_ACCESS_DENIED` (reported as
  `DOKAN_START_ERROR` by `DokanMain` and `DokanCreateFileSystem`).
  Non-privileged `DOKAN_OPTION_CURRENT_SESSION` network mounts with an empty
  `UNCName` (`L""`) remain allowed; documented in `dokan/dokan.h` and sample
  `/n` and `/c` usage text with no wire-layout or constant change
  (#1677, #1401).
- Kernel / Library - Reject combining `DOKAN_OPTION_NETWORK` with
  `DOKAN_OPTION_MOUNT_MANAGER`: `DokanMain` and `DokanCreateFileSystem` now
  return `DOKAN_MOUNT_POINT_ERROR` before the non-drive-letter branch clears
  `DOKAN_OPTION_NETWORK` (leaving `DokanOptions` unmodified), and
  `DokanEventStart` rejects `DOKAN_NETWORK_FILE_SYSTEM` with
  `DOKAN_EVENT_MOUNT_MANAGER` with `STATUS_INVALID_PARAMETER` while simplifying
  `Dcb->UseMountManager` initialization in `DokanCreateDiskDevice` to
  `UseMountManager && !isNetworkFileSystem`, with no wire-layout or constant
  change (#1675, #1401).
- Kernel / Library - Require a privileged caller (`DokanIsCallerPrivileged`:
  `KernelMode`, or an unsandboxed caller that is an elevated administrator or
  has `SeLoadDriverPrivilege` enabled, with at least `SecurityImpersonation`
  when impersonating) for `DOKAN_OPTION_DISPATCH_DRIVER_LOGS`
  (`DOKAN_EVENT_DISPATCH_DRIVER_LOGS`), matching `DOKAN_EVENT_DEBUG_LOCK` and
  `DOKAN_EVENT_DEBUG_OPLOCKS`; non-privileged callers receive
  `STATUS_ACCESS_DENIED` (reported as `DOKAN_START_ERROR` by `DokanMain` and
  `DokanCreateFileSystem`). Documented in `dokan/dokan.h`, `sys/public.h`, and
  sample `/e` usage text with no wire-layout or constant change (#1675, #1401).
- Kernel / Library / Samples / Testing - Support
  `FILE_RENAME_POSIX_SEMANTICS` (`0x02`) in `FileRenameInformationEx` without
  changing the `sys/public.h` or `dokan/dokan.h` ABI or the `0x000001FF` flag
  mask (#1579): add NTFS-ordered pre-dispatch checks in `dokan3.sys`
  (`sys/fileinfo.c`, `sys/util/fcb.{h,c}`) for POSIX node-replacing renames
  (legacy `DELETE_PENDING` source -> `STATUS_ACCESS_DENIED` before fencing or
  target checks, file/directory type mismatch, `FsRtlOplockBreakH` on live
  target and
  alternate-stream FCBs retried via `PendingRetryIrp`, `FILE_SHARE_DELETE` on
  non-metadata opens, legacy `DELETE_PENDING`, active `ImageSectionObject` via
  `MmFlushImageSection(..., MmFlushForDelete)` -> `STATUS_ACCESS_DENIED`, and
  simple-rename `DataSectionObject` flush without purging mapped views); track
  POSIX-displaced targets and destination alternate-stream FCBs via
  `DokanFCB::PosixUnlinked` (reporting `DeletePending = TRUE` on
  `FileStandardInformation` and `FileAllInformation`, rejecting re-renames with
  `STATUS_ACCESS_DENIED`, valid disposition updates with `STATUS_FILE_DELETED`,
  relative opens, handle-level oplock requests, and new directory watches with
  `STATUS_DELETE_PENDING`, clearing armed directory-change waiters on displaced
  directories and watched directory-index stream aliases such as
  `::$INDEX_ALLOCATION`, suppressing stale `DokanNotifyReportChange` events, and
  omitting `DOKAN_DELETE_ON_CLOSE` on `Cleanup` dispatched after the successful
  `MoveFile` reply); serialize concurrent `IRP_MJ_CREATE` requests (including
  alternate streams) and overlapping POSIX renames on the destination path with
  a bounded per-VCB fence while draining already-admitted creates before
  dispatch (`sys/create.c`, `sys/fscontrol.c`, `sys/init.c`, `sys/util/fcb.c`);
  defer completion of a POSIX node-replacing rename onto `CancelWorkItem` when
  a source, live target, or watched directory-index alias `MainResource` is
  contended so batched and single-threaded `FileStandardInformation` replies
  cannot deadlock;
  retain canceled or timed-out POSIX node-replacing renames in
  `OrphanedPosixRenames` (`sys/event.c`, `sys/notification.c`, `sys/timeout.c`)
  to reconcile late replies by serial number so failed replies leave target FCBs
  intact, only a late `STATUS_SUCCESS` reply or `IrpTimeout` expiry latches
  `RenameOutcomeUnknown` off the pull thread (including on GC-queued destination
  and alternate-stream FCBs), and overlapping POSIX node-replacing renames onto
  a timed-out orphan fail fast with `STATUS_INSUFFICIENT_RESOURCES`;
  document the contract in
  `DOKAN_OPERATIONS::MoveFile` (`dokan/dokan.h`); enable
  `FILE_RENAME_POSIX_SEMANTICS` in `dokan_mirror` (requiring positive
  `FileIdInformation` verification on live handles and falling back to
  zero-access handle info in `MirrorGetFileInformation` for displaced or
  unlinked live handles lacking `FILE_READ_ATTRIBUTES`) and `dokan_memfs`
  (including POSIX directory and
  alternate-stream rules, `NumberOfLinks == 0`, `STATUS_FILE_DELETED` on
  unlinked disposition updates, and `STATUS_INVALID_PARAMETER` on open or
  delete-pending stream-rename targets), keeping
  `FILE_SUPPORTS_POSIX_UNLINK_RENAME` off until
  `FILE_DISPOSITION_POSIX_SEMANTICS` is implemented; remove the four resolved
  POSIX rename entries from `GAP-21` baselines and add `fstest` and
  `driver_test` coverage.

- Library / Samples / Testing - Complete non-POSIX `FileRenameInformationEx`
  flag definitions and sample handling while keeping the `0x000001FF` kernel
  mask unchanged (#1579): add `#ifndef`-guarded `FILE_RENAME_*` constants
  (`0x04`, `0x08`..`0x20`, `0x80`, and `0x100`, plus
  `FILE_RENAME_PRESERVE_AVAILABLE_SPACE` and `FILE_RENAME_FORCE_RESIZE_SR`)
  and update `DOKAN_OPERATIONS::MoveFile` docs
  in `dokan/dokan.h`; add a defense-in-depth `~0x1FF` ->
  `STATUS_NOT_SUPPORTED` check in `DokanSetRenameInformation`
  (`dokan/setfile.c`) without blanket-rejecting `0x1B0` on missing
  `SeManageVolumePrivilege`; move `MirrorMoveFile` to class 65 with an explicit
  allowlist (`0x01 | 0x04 | 0x08 | 0x40`, plus `0x1B0` only under `/p` caller
  impersonation, rejecting `0x02` and non-`/p` `0x1B0` with
  `STATUS_NOT_SUPPORTED`, and falling back to class 10 only when no extended
  flags are set); honor `FILE_RENAME_IGNORE_READONLY_ATTRIBUTE` in
  `dokan_memfs` (requiring `FILE_WRITE_ATTRIBUTES` on a replaced read-only
  target, or `SeRestorePrivilege` with backup intent) while treating `0x04`,
  `0x08`, and `0x1B0` as no-ops; document deferred `dokan_fuse` rename flags
  (#1384); remove resolved `FileRenameInfoExIgnoreReadOnlyTarget` from
  `GAP-21` baselines, add `0x200`, `FILE_WRITE_ATTRIBUTES`, `0x04`, and
  `0x08..0x100` `fstest` coverage (baselining pinned-directory inheritance on
  `memfs` under `GAP-51`), and expand `kValidExFlagCases` in
  `RenameFlagsSuite`.

- Kernel / Testing - Reject directory renames (`FileRenameInformation` and
  `FileRenameInformationEx`) with `STATUS_ACCESS_DENIED` in
  `DokanDispatchSetInformation` (`sys/fileinfo.c`) when any proper descendant
  FCB has an open handle (`UncleanCount > 0`) or an admitted in-flight create
  (`PendingCreateCount > 0`) per `[MS-FSA] 2.1.5.15.12`
  (`DokanHasOpenDescendantFcb` in `sys/util/fcb.{h,c}`, reading a single
  `DokanFCB::HasOpenOrPendingCreate` byte published via `WriteRelease8` under
  `Fcb->MainResource` in `sys/dokan.h`, `sys/create.c`, and `sys/cleanup.c`).
  On rename completion, evict stale GC-queued and remove/detach stale live
  descendant and alternate-stream FCBs (including alternate streams under a
  replaced destination base path) in `DokanDetachConflictingRenameTargetLocked`
  under exclusive `Vcb->Resource` without acquiring each candidate's
  `MainResource` (avoiding pull-thread deadlocks with `NtCreateSection` or
  `CcFlushCache`), gated in `O(1)` by `DokanVCB::StreamFcbCount` and seeking
  contiguous AVL prefix ranges via `RtlEnumerateGenericTableLikeADirectory`
  (with an allocation-free linear OOM fallback) in fixed stack batches outside
  active AVL enumeration while preserving same-key and same-file stream renames
  (#1425, #1544).
- Kernel / Docs / Testing - Make `IRP_MJ_LOCK_CONTROL` oplock breaks
  asynchronous (`DokanCommonLockControl`, `DokanDispatchLock`, and non-paged
  `DokanRetryLockAfterOplockBreak` in `sys/lock.c`) so `Fcb->MainResource` is
  released before waiting for oplock break acknowledgements or handle cleanup
  instead of deadlocking, guard `RetryIrps` (`sys/notification.c`) forced-cancel
  handling via `DokanCancelPendingIrp` so non-`IRP_MJ_CREATE` retry IRPs cannot
  reach `DokanCancelCreateIrp`, unify directory, post-cleanup
  (`FO_CLEANUP_COMPLETE`), and oplock-break pre-checks for
  `DOKAN_OPTION_FILELOCK_USER_MODE` mounts while unlocking `Fcb->MainResource`
  before user-mode dispatch, and decline shared file oplock requests
  (Level 2 / Read / Read-Handle) on `DOKAN_OPTION_FILELOCK_USER_MODE` mounts in
  `DokanGetOplockRequestCount` (`sys/fscontrol.c`) while preserving exclusive
  file oplocks and directory oplocks (#1571, #1353).
- Kernel - Align `SL_OPEN_TARGET_DIRECTORY` on the volume root `L"\\"` in
  `sys/create.c` (`DokanComputeCreateLookupKey`) from `STATUS_ACCESS_DENIED` to
  `STATUS_INVALID_PARAMETER` per `[MS-FSA 2.1.5.1.2]`, and reject create paths
  containing embedded NULs, consecutive backslashes, or relative compositions
  exceeding 65534 bytes (`UINT16_MAX - 1`) with `STATUS_OBJECT_NAME_INVALID`.
- Kernel / Testing - Fix storage and volume device IOCTLs in `sys/device.c`:
  validate output buffer sizes and populate `STORAGE_DESCRIPTOR_HEADER` /
  `STORAGE_DEVICE_DESCRIPTOR` (`BusTypeVirtual`, `RemovableMedia`) in
  `IOCTL_STORAGE_QUERY_PROPERTY` (returning `STATUS_NOT_SUPPORTED` for
  unsupported property IDs and query types), route `IOCTL_VOLUME_BASE` on
  volume handles in `VolumeDeviceControl` (returning `STATUS_INVALID_PARAMETER`
  for non-volume file/directory handles), return `STATUS_BUFFER_TOO_SMALL` and
  populate `Extents[0]` in `IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS`, and reflect
  `IS_DEVICE_READ_ONLY` (`MEDIA_READ_ONLY | MEDIA_WRITE_PROTECTED`) in
  `IOCTL_STORAGE_GET_MEDIA_TYPES_EX`.
- Kernel / Library / Samples / Security - Return least-privilege,
  effective-only `TokenImpersonation` duplicates from `FSCTL_GET_ACCESS_TOKEN`
  (`DokanGetAccessToken` in `sys/access.c`, exposed as
  `DokanOpenRequestorToken`) instead of handles to the opener's live token
  (#1401): require `PASSIVE_LEVEL` and `PsGetCurrentProcess() ==
  IoGetRequestorProcess(Irp)` (excluding `PsInitialSystemProcess`), read output
  length via `GetProvidedOutputSize`, reject cancelled IRPs
  (`STATUS_CANCELLED`) and sandboxed (restricted, write-restricted,
  AppContainer, or below-Medium integrity) or sub-`SecurityImpersonation` caller
  primary/effective tokens (`STATUS_ACCESS_DENIED`), reject openers
  impersonating below `SecurityImpersonation`
  (`STATUS_BAD_IMPERSONATION_LEVEL`), and cap `SecurityDelegation` opener tokens
  to `SecurityImpersonation` (leaving `IO_SECURITY_CONTEXT.SecurityQos` unused
  so `CreateFileW` opens with `FILE_FLAG_OPEN_NO_RECALL`, which shares
  `0x00100000` with `SECURITY_SQOS_PRESENT`, continue to succeed). Grant
  `SecurityImpersonation` (`TOKEN_QUERY | TOKEN_QUERY_SOURCE |
  TOKEN_IMPERSONATE | TOKEN_DUPLICATE | READ_CONTROL`) only when both caller
  primary and effective tokens match the opener token, hold enabled
  `SeImpersonatePrivilege`, or pass a strict same-user, same-logon-session,
  same-session, no-more-privileged check evaluated against a private
  `OBJ_KERNEL_HANDLE` `ZwDuplicateToken` snapshot; otherwise return
  `SecurityIdentification` (`TOKEN_QUERY | TOKEN_QUERY_SOURCE`). Protect each
  duplicate with a `SYSTEM`-owned security descriptor and explicit DACL (empty
  on the identification tier) to block handle-right widening. Accept
  `SecurityIdentification` in `DokanCaptureManageVolumePrivilege`
  (`dokan/create.c`), update `DokanOpenRequestorToken` Doxygen (`dokan/dokan.h`)
  with the trust model and fixed `\param` text, update `dokan_memfs` to copy
  `TokenImpersonation` handles via `DuplicateHandle(..., DUPLICATE_SAME_ACCESS)`
  and convert `TokenPrimary` to `SecurityIdentification`, and check the
  `SE_IMPERSONATE_NAME` enable result in `dokan_mirror` (`mirror.c`).
- Kernel / Security - Restrict `FSCTL_GET_ACCESS_TOKEN` (`DokanGetAccessToken`
  in `sys/access.c`) to open the requestor's access token with
  `TOKEN_QUERY | TOKEN_QUERY_SOURCE | TOKEN_IMPERSONATE | TOKEN_DUPLICATE |
  READ_CONTROL` instead of `GENERIC_ALL`, removing token mutation rights
  (`TOKEN_ADJUST_*`, `TOKEN_ASSIGN_PRIMARY`, `WRITE_DAC`, `WRITE_OWNER`, and
  `DELETE`) from handles returned by `DokanOpenRequestorToken` (#1350, #1401).
- Kernel / Security - Harden legacy global mount symbolic-link ownership,
  mount-point normalization, and mount-list caller authorization: require a
  privileged caller (`DokanIsCallerPrivileged`) for global non-MountManager
  mounts (`STATUS_ACCESS_DENIED` for unprivileged callers; use
  `DOKAN_OPTION_MOUNT_MANAGER` or `DOKAN_OPTION_CURRENT_SESSION`), track
  `IoCreateSymbolicLink` ownership (`MountPointLinkCreated`) and propagate
  creation failure as `DOKAN_START_FAILED |
  DOKAN_DRIVER_INFO_NO_MOUNT_POINT_ASSIGNED`, replace raw
  `IoDeleteSymbolicLink` teardown with same-handle target-verified deletion
  (`DeleteVerifiedSymbolicLink`), share Layer-1 `DokanCoreValidateCountedUtf16LE`
  and `DokanCoreNormalizeMountPoint` (enforcing `<ASCII letter>:\<subpath>`
  without `..` segments across `FSCTL_EVENT_START` and `FSCTL_EVENT_RELEASE` and
  closing odd/zero-length short-branch release validation), and align
  `FSCTL_EVENT_MOUNTPOINT_LIST` with `DokanIsCallerPrivileged` while rejecting
  sandboxed and sub-`SecurityImpersonation` tokens with `STATUS_ACCESS_DENIED`
  (#1401, #1409).
- Kernel / Security - Restrict `IOCTL_MOUNTDEV_LINK_CREATED` and
  `IOCTL_MOUNTDEV_LINK_DELETED` in `DiskDeviceControl` (`sys/device.c`) to
  `KernelMode` callers (user-mode callers now fail with
  `STATUS_ACCESS_DENIED` before `MOUNTDEV_NAME` parsing), validate even-length
  UTF-16 `MOUNTDEV_NAME` framing via `DokanCoreValidateMountDevName`
  (`sys/core/wire_validate.{h,c}`), and bound `PersistentSymbolicLinkName` to
  `<= MAXIMUM_REPARSE_DATA_BUFFER_SIZE` even bytes (#1401, #1409).
- Kernel / Library - Harden Mount Manager directory reparse mount points:
  enforce caller ACLs via `OBJ_FORCE_ACCESS_CHECK` (omitting backup intent for
  non-privileged callers), open directories synchronously
  (`FILE_SYNCHRONOUS_IO_NONALERT`), reject directories that already carry a
  reparse point (including stale junctions; remove with `rmdir` or
  `fsutil reparsepoint delete`), verify target ownership on the same handle
  before `FSCTL_DELETE_REPARSE_POINT` during teardown, validate reparse buffer
  bounds in `sys/core/wire_validate`, and check `DokanQueryAutoMount` /
  `DokanSendAutoMount` failures before publishing volume arrival (#1401, #1409).
- Kernel / Testing - Replace `DeleteDeviceDelayed`, `DokanDeleteDeviceThread`,
  `DeviceDeleteList`, `DEVICE_ENTRY`, `DOE_*`, and `VCB_*`/`DCB_*` teardown
  flags with deterministic refcount-driven VCB/DCB/VPB lifecycle teardown
  (`DOKAN_VCB_CONDITION`, `DOKAN_DCB_CONDITION`, `DOKAN_DCB_MOUNT_STATE`,
  `DokanGlobal->VcbList`/`VcbListLock`, `Vcb->OpenFileCount` Dekker gate with
  CAS `1 -> 0` release across `DokanDispatchRequest`,
  `DokanDispatchCompletion`, and `DokanCancelCreateIrp`, `Vcb->Vpb` and
  `PreStartFileHeader`, lock-free `DokanCheckForDismount` fast path,
  pre-allocated single-shot `Vcb->DismountWorkItem`, and
  `DokanScanForDismountedVcb` sweeps on mount, list, and unload). Trigger local
  disk mounts via `KeExpandKernelStackAndCalloutEx` + `ZwCreateFile` so
  `IopMountVolume` reuses the initial VPB instead of calling `IoVerifyVolume`
  on an unmounted disk (retaining `IoVerifyVolume` only for unnamed dummy
  network disks). Move `MaybeUnmountOldDrive` before GUID derivation outside
  `DokanGlobal->Resource`, heap-allocate `DOKAN_CONTROL` in `DokanEventStart`,
  check `DokanStartEventNotificationThread`, guard `DokanMountVolume` with
  `Dcb->RemoveLock` and `MountAttemptDoneEvent`/`MountCompletedEvent` with
  deferred `VolumeDeviceObject` publication, add `DokanReleaseUnmountedDcb`,
  make `DokanRemoveMountEntryByDeviceName` zero-allocation, extend
  `DokanQueueDeferredRelease` to `HandleMountDevLinkDeleted` and
  `ReleaseTimeoutPendingIrp`, enforce the 3-IOCTL `DcbDismounting` allowlist
  and atomic `Dcb->UseMountManager`, make `CleanDokanLogEntry` purge-only
  (decrementing `VcbLogCacheCount` once in `DokanDeleteDcb`), track
  `ReplacedByRename` FCBs in `Vcb->ReplacedFcbList` for stack-batched
  `DokanPurgeVolumeCachedSections` with `MmForceSectionClosed`, return
  `STATUS_VOLUME_DISMOUNTED` from `FSCTL_IS_VOLUME_MOUNTED` when unmounted,
  reject `FSCTL_LOCK_VOLUME`/`FSCTL_UNLOCK_VOLUME` and new oplock requests on
  dismounting volumes, rewrite non-`STATUS_SUCCESS` success replies and clear
  `FILE_OBJECT` contexts on failed `DokanCompleteCreate`, keep pull/reply loops
  active through `DcbDismounting` until `DokanDrainPullIrpQueue` publishes
  `DcbDeletePending`, assign `Vcb->Vpb` on relative opens whose
  `RelatedFileObject` has `FO_DIRECT_DEVICE_OPEN`, and add `driver_test`
  regression coverage (Fixes #1524).
- Kernel - `FSCTL_MOUNTPOINT_CLEANUP` now rejects sandboxed and
  sub-`SecurityImpersonation` callers, scopes cleanup by logon
  `AuthenticationId` LUID and owner SID, skips symbolic links whose target no
  longer matches the recorded Dokan device (verifying and marking the link
  temporary on one `OBJ_KERNEL_HANDLE` at `PASSIVE_LEVEL`, keeping kernel-mode
  open access so standard users can remove driver-created `IoCreateSymbolicLink`
  links), and re-inserts entries on transient resource-exhaustion failures.
  Failed-delete per-session drive-letter links now live in a bounded,
  deduplicated `SessionMountPointList` under `DOKAN_ENABLE_OPTIONAL_FSCTLS` (256
  global, 64 per logon, oldest-first eviction, drained in
  `CleanupGlobalDiskDevice`) instead of pinning `DeviceDeleteList`, removing
  `InsertDcbToDelete`, `FindDeviceForDeleteBySessionId`, `RemoveSessionDevices`,
  `DCB_MOUNTPOINT_DELETED`, and `DEVICE_ENTRY.{SessionId,MountPoint}` (#1524).
- Breaking / Kernel & Library - Freeze the 3.0.0 architecture-invariant wire ABI
  across `sys/public.h`, `sys/`, and `dokan/`: add `StructSize` and explicit
  fields to `EVENT_START` (variable-length `MountPoint`, `UNCName`, and
  validated self-relative `VolumeSecurityDescriptor`, plus `BaseVolumeGuid` and
  `MinorVersion`/`RequestedFeatures`), `EVENT_DRIVER_INFO`,
  `EVENT_MOUNT_POINT_INFO` (8-byte-aligned packed entries), `EVENT_INFORMATION`
  (128-byte header with 64-byte `ULONG64 Reserved[8]`, `ULONG64`
  `AccessToken.Handle`, `Flags`, and 64-byte-aligned user-mode allocations
  crediting PR #1141), `VOLUME_METRICS`, and `CREATE_CONTEXT.FcbId`; widen
  `DOKAN_EVENT_*` / `DOKAN_OPTION_*` / `MountOptions` to 64-bit with per-mount
  lock/oplock debug flags (privileged callers only) and private
  flag/feature/FSCTL ranges; remove the `minwindef.h` include and RS1 rename
  union guard from `sys/public.h`; normalize mount points via
  `DokanNormalizeMountPoint` and add `DOKAN_DIRECTORY_MOUNTING_BASE_GUID`;
  validate reply frames and trailing slices via `sys/core/wire_validate.{h,c}`
  without stopping batches on missing entries or `STATUS_BUFFER_OVERFLOW`;
  reserve `SerialNumber == 0` and add `DOKAN_EVENT_INFO_NONBLOCKING` so
  `DokanCreateFileSystem` synchronously arms `Vcb->HasEventWait` before invoking
  `Mounted`; pad outbound `EVENT_CONTEXT.Length` (and `WRITE_CONTEXT.RequestLength`)
  up to 8-byte boundaries with zeroed padding while keeping per-operation
  payload length fields exact, validate pulled `EVENT_CONTEXT` batches in
  `dokan3.dll`, and fix inline `DispatchWrite` batch frame selection (#1388,
  #1394, #1488, #661).
- Breaking / Kernel & Library - Move `FSCTL_ACTIVATE_KEEPALIVE` (`0x80F`) and
  relocated `FSCTL_NOTIFY_PATH` (`0x813`, `0x0009204C`, moved from `0x810`) to
  `DokanDiskUserFsRequest` on direct access-0 disk control handles (and network
  redirector control handles), track exact `KeepAliveFileObject` pointer
  identity with a retired sentinel on cleanup, open `KeepaliveHandle` and
  `NotifyHandle` directly on the raw device in `DokanCreateFileSystem`, and
  enforce unified `DokanAuthorizeDiskControlCaller` authorization against an
  immutable `TokenOwner` snapshot captured at `FSCTL_EVENT_START` across all
  disk control FSCTLs (with a cached unsandboxed mount-process/primary-token
  fast path validated by `TOKEN_STATISTICS.ModifiedId`), and reject
  `FSCTL_EVENT_START` from sandboxed or sub-`SecurityImpersonation` callers
  with `STATUS_ACCESS_DENIED` (note: an unsandboxed non-admin process that
  starts a mount while impersonating a different user now fails authorization
  on subsequent non-impersonating control calls because the cached fast path
  strictly requires the primary token to be admin or match the captured
  `TokenOwner`) (#1397, #1401).
- Kernel - Acquire FCB `MainResource` (shared when already held, exclusive
  otherwise) before `PagingIoResource` in `DokanAcquireForCcFlush` (reversed in
  `DokanReleaseForCcFlush`, preserving critical-region nesting), hold
  `MainResource` exclusive across `DataSectionObject` flush, purge, and
  cache-map teardown in `DokanFlushAndPurgeFcb`, and drain lock-free paging I/O
  first (deferring `IRP_MJ_CREATE`/`IRP_MJ_CLEANUP` cancellation to the
  pre-allocated cancel work item) in unmount, timeout, and batched-completion
  loops so flushes cannot deadlock behind FCB-locking cancellations (#1060).
- Breaking / Kernel & Library - Remove redundant `FileName` / `DirectoryName`
  payloads from the 11 handle-scoped `EVENT_CONTEXT.Operation.*` wire structs in
  `sys/public.h` (keeping `CREATE_CONTEXT`, `VOLUME_CONTEXT`, and
  `UNMOUNT_CONTEXT` unchanged), drop the corresponding `MainResource` FCB lock
  acquisitions in kernel handle dispatchers (so paging reads, paging writes, and
  paging set-information IRPs take no `MainResource`), and maintain a per-mount
  shared reference-counted filename table in `dokan/dokan_filename.{h,c}`
  updated atomically on successful renames for sibling handles, open
  descendants, and alternate data streams on file moves (#1060).
- Installer / WiXCA - Build native `x64` and `ARM64` `WiXCA.dll` binaries
  (replacing the shared 32-bit `Win32` custom action DLL), move fresh-install,
  rollback, and uninstall SCM/EventLog (`REG_EXPAND_SZ`)/token-safe
  `ProviderOrder` registration in-process (eliminating the `dokanctl.exe`
  subprocess hop), mark `INSTALLDEVFILES` and `INSTALLDIR` `Secure="yes"`,
  wire `DevFilesCheckbox` into `RtfTheme.xml` / `RtfTheme.wxl` and replace
  `Bundle` `UpdateUrl` with `AboutUrl`, switch system DLL directories to
  standard `System64Folder` / `SystemFolder`, split multi-binary MSI components
  to one PE binary per component with `MajorUpgrade`
  `Schedule="afterInstallInitialize"`, and auto-generate WiX v5 `ProductCode`
  GUIDs per build (#1385).
- Kernel / Build - Extract MUP/UNC/network-redirector logic into
  `sys/network.{h,c}` and add overridable MSBuild feature properties
  `DOKAN_ENABLE_NETWORK_FS` (`0`/`1`, default `1`),
  `DOKAN_ENABLE_OPTIONAL_FSCTLS` (`0`/`1`, default `1`), and
  `DOKAN_TREAT_WARNING_AS_ERROR` (`true`/`false`, default `false`) in
  `sys/sys.vcxproj`. Setting `DOKAN_ENABLE_NETWORK_FS=0` rejects
  `DOKAN_NETWORK_FILE_SYSTEM` mounts with `DOKAN_START_FAILED` and compiles out
  MUP/UNC registration and redirector paths; setting
  `DOKAN_ENABLE_OPTIONAL_FSCTLS=0` causes `FSCTL_SET_DEBUG_MODE`,
  `FSCTL_EVENT_MOUNTPOINT_LIST`, `FSCTL_GET_VERSION`,
  `FSCTL_MOUNTPOINT_CLEANUP`, `FSCTL_RESET_TIMEOUT`, and
  `FSCTL_GET_ACCESS_TOKEN` to return `STATUS_INVALID_DEVICE_REQUEST` (any
  per-session mount point link that could not be deleted at unmount is then not
  cleaned up by the driver) (#1413).
- Kernel / Security - Restrict global debug-mode changes
  (`FSCTL_SET_DEBUG_MODE`, used by `DokanSetDebugMode` and `dokanctl /d`) to
  kernel-mode callers, non-sandboxed elevated administrators, or callers holding
  `SeLoadDriverPrivilege`; unauthorized callers now fail with
  `STATUS_ACCESS_DENIED` / `ERROR_ACCESS_DENIED` (#1401).
- Kernel - Enforce symmetric global-vs-per-session mount collision checks in
  `FindMountEntry` and ignore `DOKAN_EVENT_CURRENT_SESSION` for non-network
  Mount Manager mounts (which are always globally visible) (#1381).
- Kernel / Security - Restrict unmount requests (`FSCTL_EVENT_RELEASE` on both
  the global and volume disk devices, used by `DokanRemoveMountPoint`,
  `DokanUnmount`, and `dokanctl /u`) to kernel-mode callers, non-sandboxed
  elevated administrators, callers holding `SeLoadDriverPrivilege`, or the
  non-sandboxed Medium-or-higher integrity mount owner; unauthorized callers
  now fail with `STATUS_ACCESS_DENIED` / `ERROR_ACCESS_DENIED` (#1401).
- Kernel - Regenerate `sys/util/ntstatus_log.inc` and `sys/util/ioctl.inc` from
  WDK `10.0.28000`, stripping the UTF-8 BOM from `ntstatus_log.inc`, guarding
  all status cases with `#ifdef`, and fixing truncated status names (#1381).
- Breaking / Library - Decouple public `dokan/dokan.h` from internal `dokan/fileinfo.h` and `sys/public.h` headers: expose standalone `DOKAN_UNICODE_STRING` (changing `DOKAN_ACCESS_STATE::ObjectName`/`ObjectType` from `UNICODE_STRING` to layout-identical `DOKAN_UNICODE_STRING`), `DOKAN_BASIC_INFORMATION` (used by `SetFileBasicInformation`), `#ifndef`-guarded NT `FILE_*` and `DOS_*` wildcard constants, and ABI-pinned `DOKAN_ACCESS_STATE`/`DOKAN_IO_SECURITY_CONTEXT`/`DOKAN_MOUNT_POINT_INFO` definitions; rename internal wire structs in `dokan/fileinfo.h` to private `DOKAN_NT_*` types; remove `fileinfo.h` and `public.h` from the WiX SDK installer headers (#1393).
- Breaking / Library - Replace `WIN32_FIND_STREAM_DATA` in `PFillFindStreamData` / `FindStreams` with NT-native `DOKAN_STREAM_DATA` (`StreamSize`, `StreamAllocationSize` with `DOKAN_ALLOCATION_SIZE_ZERO` / auto-alignment via `DokanResolveAllocationSize`, and `LPCWSTR StreamName`) (#1396).
- Breaking / Library - Slim userland ABI structs: remove `VolumeSerialNumber` from `DOKAN_FILE_INFORMATION` (80 -> 72 bytes, zero padding) and cache the volume serial number lazily on `DOKAN_INSTANCE` from `GetVolumeInformation` for `FileIdInformation`; pack `ReparseTag` and change `DOKAN_FIND_DATA::FileName` from `WCHAR[MAX_PATH]` to `LPCWSTR` (592 -> 72 bytes) backed by a pooled `DOKAN_DIR_LIST` descriptor array and contiguous WCHAR string arena (#1398).
- Breaking / Library - Migrate `DOKAN_OPERATIONS` to the unified NT-native Dokan v3.0 userland ABI (`DOKAN_FILE_INFORMATION`, `DOKAN_FIND_DATA`, `DOKAN_ALLOCATION_SIZE_ZERO`, `DOKAN_FIND_*`, `DOKAN_FILE_INFO::CaseSensitive`, `SetFileBasicInformation`, `SetFileDisposition`, `MoveFile(RenameFlags)`, optional `SetValidDataLength`, SAL2 annotations, `FileStandardLinkInformation`/`FileStatInformation`/`FileStatLxInformation`, and `STATUS_MORE_ENTRIES` chunked directory enumeration). `FileValidDataLengthInformation` now routes to `SetValidDataLength` (returning `STATUS_NOT_IMPLEMENTED` when `NULL` instead of forwarding to `SetEndOfFile`) (#444, #899, #1073, #1389).
- CI - Replace AppVeyor with the GitHub Actions `Build and Test` workflow (`build-and-test.yml`, plus `cleanup-pr-caches.yml`): builds, test-signs, and packages Dokan (Win32/x64/ARM64, Cygwin/MSYS2 `dokan_fuse`, `DokanSetup-<version>.exe`, `dokan-<version>.zip`) and test tools (`dokan-fstest-<version>.zip`, `fsx.exe`) in parallel, then installs Dokan with Driver Verifier (`/standard` + `0x02000000` Code integrity / HVCI checks) in cached Windows Server 2016-2025 QEMU/KVM VMs (two shards per OS) to run the NTFS `--strict` gate and `memfs`/`mirror` `fsx`, `dokan_fstest`, and IFSTest suites, with automatic `kd.exe` crash/NMI-hang dump analysis.
- Kernel - Enforce HVCI / NX-pool compliance directly for Windows 10+: use
  `NonPagedPoolNx` and `MdlMappingNoExecute` unconditionally (removing
  `POOL_NX_OPTIN` / `DokanMdlSafePriority`), and migrate
  `DokanIrpEntryLookasideList` to `LOOKASIDE_LIST_EX` with `NonPagedPoolNx` and
  failure-path cleanup.
- Breaking / Major Version - Bump major version from `dokan2` to `dokan3` (`dokan3.sys`, `dokan3.dll`, `dokannp3.dll`, `dokanfuse3.dll`, `DokanLibrary3`, `DOKAN_VERSION`/`DOKAN_MINIMUM_COMPATIBLE_VERSION` = `300`, new `DOKAN_BASE_GUID`, `DCB` identifier tag, and installer GUIDs) to enable side-by-side installation with Dokan 2.x.
- Library - Improve `AddMissingCurrentAndParentFolder` efficiency by inserting `.` and `..` in a single `DokanDirList_PrependDotEntries` operation.
- Build - Migrate solutions, projects, and build scripts to Visual Studio 2026 (`v145` / `$(DefaultPlatformToolset)`) and WDK `10.0.28000` via NuGet (`sys/packages.config`), enabling Spectre mitigation and Control Flow Guard (CFG) for the kernel driver.
- Installer - Migrate WiX v5 bundle signing in `Bootstrapper.wixproj` to native
  `SignOutput` / `SignBundleEngine` / `SignBundle` targets (removing WiX v3
  `insignia.exe`), replace the C# `SetAssemblyVersion` helper with
  `scripts/set_assembly_version.ps1`, and update Chocolatey packaging for
  64-bit Windows 10+.
- CI - Migrate AppVeyor main build to Visual Studio 2026 with WDK NuGet restore, move SonarCloud (SonarScanner CLI 8.5), Doxygen (`1.18.0` with `doxygen-awesome-css`), and `clang-format` checks to GitHub Actions (#1358), refresh HLK IFSTest kits (dropping Windows 8.1 HCK and adding OS-matched multi-MSI support) (#1360), and replace `winfstest` with `dokan_fstest` across AppVeyor, GitHub Actions, and sample test scripts (#1365).
- FUSE / Build - Decouple Cygwin and MSYS2 builds and installer components (`BuildCygwin` / `BuildMsys2`), migrate 64-bit MSYS2 (`x64/Msys2/libdokanfuse3.dll`) from deprecated `MINGW64` (`msvcrt.dll`) to `UCRT64` (`ucrtbase.dll`) while keeping `Win32/Msys2` on `MINGW32` (#1362), and make `fuse.pc` relocatable via `${pcfiledir}`.

### Removed

- **Breaking (3.0 API/ABI)** - Library - Remove `DokanUseStdErr` and
  `DokanDebugMode` from `dokan/dokan.def` and `dokan/dokanc.h`, move
  unexported `DokanMountPointsCleanUp` to internal `dokan/dokani.h`, remove
  `DOKAN_EXCEPTION_*` macros, and remove `DOKAN_FILE_INFO.ProcessingContext`
  (#1730, #1733, #1382, #1395, #1398).
- **Breaking (3.0 Wire ABI)** - Kernel - Remove `DOKAN_SUPPORTED_FEATURES`,
  `DRIVER_FUNC_INSTALL`, `DRIVER_FUNC_REMOVE`, `DOKAN_USED`,
  `DOKAN_DEVICE_MAX`, `UNMOUNT_CONTEXT`, `WRITE_MAX_SIZE`,
  `DOKAN_FILE_DELETED`, `DIRECTORY_CONTEXT.SearchPatternBase`,
  `EVENT_INFORMATION.Operation.Read.CurrentByteOffset`, and
  `EVENT_INFORMATION.Operation.Delete` from `sys/public.h`, and move
  `DOKAN_LOG_MESSAGE` and kernel-internal CCB/FCB flags into `sys/` internal
  headers (#1711, #1721, #1722, #1724, #1381, #1388).
- Breaking / Kernel - Remove the special magic filenames
  `DOKAN_KEEPALIVE_FILE_NAME` and `DOKAN_NOTIFICATION_FILE_NAME`, along with
  `g_KeepAliveFileName`, `g_NotificationFileName`, `IsDokanProcessFiles`,
  `DokanFCB.IsKeepalive`, `DokanCCB.IsKeepaliveActive`, and
  `DokanFCB.BlockUserModeDispatch`, so those names dispatch as regular files
  (#1397).
- Kernel - Remove Windows 7 dynamic `FsRtlCheckLockForOplockRequest` /
  `FsRtlAreThereWaitingFileLocks` lookups (`InitMultiVersionResources`) and
  pre-Win8 `< NTDDI_WIN8` oplock/timestamp guards now that Windows 10+ is the
  minimum supported OS (#1400).
- CI - Remove AppVeyor configuration (`appveyor.yml`).
- Build / Installer - Drop support for Windows 7, Windows 8, and Windows 8.1; minimum supported OS is now Windows 10 (1507) / Windows Server 2016.
- Build / Installer - Drop ARM32 and 32-bit (x86) kernel driver support and remove `Dokan_x86.msi` (32-bit applications on 64-bit Windows remain supported via WOW64 DLLs included in `Dokan_x64.msi`).
- FUSE / Installer - Remove the broken duplicate 64-bit `Win32/Cygwin` FUSE build and its x86 installer entries (32-bit Cygwin was discontinued upstream; 64-bit Cygwin remains supported in `x64/Cygwin`) (#1362).

### Fixed

- Library / Network Provider / FUSE / Samples - Preserve caller-defined
  `WIN32_NO_STATUS` when including `dokan/dokan.h`, emit
  `FILE_NOTIFY_CHANGE_EA` (`0x00000080`) from `DokanNotifyXAttrUpdate`
  (retiring `driver_test` `GAP-13`), change `DokanNtStatusFromWin32`'s
  unmapped fallback from `STATUS_ACCESS_DENIED` to `NTSTATUS_FROM_WIN32` for
  `1..0xFFFF` and `STATUS_UNSUCCESSFUL` above `0xFFFF`, map
  `FILE_OPEN_NO_RECALL` in `DokanMapKernelToUserCreateFileFlags`, and return
  `WAIT_FAILED` (`ERROR_INVALID_HANDLE`) from
  `DokanWaitForFileSystemClosed(NULL, ...)` (#1729, #1382). Claim
  `UnmountedCalled` before releasing the device on startup
  `CreateThreadpoolWork` failure (#1731), fix a 2-byte out-of-bounds
  `CopyMemory` length in `NPGetConnection` (#1732), propagate failing
  `NTSTATUS` and zero the `FILE_FS_VOLUME_INFORMATION` fixed header (including
  padding byte 17) in `DokanFsVolumeInformation` (#1738), open before
  truncating on `FILE_OVERWRITE`/`FILE_OVERWRITE_IF`/`FILE_SUPERSEDE` in
  `dokan_fuse` (#1722), and trim excess `dokan_memfs` stream preallocation on
  final handle close (#1735).
- Kernel - Access `g_Debug` atomically via `InterlockedExchange` and
  `ReadNoFence` (#1711), log counted directory search patterns with `%wZ` in
  `sys/directory.c` (#1722), and harden `DokanAllocateUnicodeString` /
  `DokanDuplicateUnicodeString` (`sys/util/str.c`), reject over-cap
  `IOCTL_MOUNTDEV_LINK_CREATED` names with `STATUS_NAME_TOO_LONG` while
  keeping `MountControl.MountPoint` and `Dcb->MountPoint` in sync, and pack
  `TargetVolumeName` before `SourceVolumeName` in `DokanSendVolumeMountPoint`
  to avoid `STATUS_INTEGER_OVERFLOW` on `32752..32754`-`WCHAR` directory mount
  points (#1728, #1394, #1401).
- Library / Testing - Release the kernel mount and retire remaining
  `DOKAN_IO_BATCH` references on three user-mode out-of-memory teardown paths in
  `dokan/dokan.c` and `dokan/dokan_event_result.c` (no kernel or public ABI
  change; follow-up to #1694; #1382):
  - Move `RetireRemainingBatch` and `HandleMissingIoBatch` into
    `dokan/dokan_event_result.c` as `DokanRetireRemainingBatch` (accepting a
    `NULL` `IoEvent` to drop only unpopped frame references) and
    `DokanHandleMissingIoBatch`, and add `DokanHandleMissingIoEvent`.
  - Call `SendReleaseIRP` before `OnDeviceIoCtlFailed` in
    `DokanHandleMissingIoBatch` (after delivering any pending reply-only
    `EVENT_INFORMATION` and releasing `IoEvent` buffers) and in
    `DokanHandleMissingIoEvent` (after retiring the remaining unpopped
    `DOKAN_IO_BATCH` references without reading `IoBatch` afterward, using
    `DokanInstance`), so parked sibling pull workers wake instead of blocking
    `DeleteDokanInstance` and unpopped batches do not leak.
  - When `PopIoEventBuffer()` fails in `DokanCreateFileSystem`, atomically claim
    `UnmountedCalled` before calling `SendReleaseIRP` and `DeleteDokanInstance`
    so the kernel mount started by `DokanStart` (before keepalive activation) is
    released and any already-queued pull threads wake without invoking
    `DokanNotifyUnmounted` (including `DeleteVolumeMountPoint` on legacy
    directory mounts) before `DokanMount` or `Mounted` ran.
  - Add unit tests covering batch reference retirement and OOM teardown ordering
    in `DokanEventResultSuite`
    (`tests/driver_test/src/suites/dokan_event_result_test.cpp`).
- Library / Docs / Testing - Replace raw `DOKAN_OPEN_INFO` pointers in
  `EVENT_INFORMATION.Context` / `EVENT_CONTEXT.Context` with a per-mount
  sharded `OpenId` handle table in `dokan/dokan_open_table.{h,c}` (64 shards x
  64 buckets, opaque non-zero 64-bit IDs, no kernel or public ABI change)
  (#1308, #1382):
  - Publish each `DOKAN_OPEN_INFO` in `DispatchCreate` (`dokan/create.c`) via
    an allocation-free, infallible intrusive insert only after `ZwCreateFile`
    succeeds and all immutable per-open fields are populated.
  - Atomically acquire a reference under a shared shard `SRWLOCK` on dispatch
    and unlink the entry under an exclusive shard `SRWLOCK` when `IRP_MJ_CLOSE`
    is accepted (`DokanSetupIoEventForProcessing` and `DokanRejectInvalidOpenId`
    in `dokan/dokan_event_result.c`, called from `dokan/dokan.c`), eliminating
    the cancel/timeout-vs-close use-after-free and pooled-address ABA race
    before request admission. Non-close requests for a closed or invalid
    `OpenId` are rejected with `STATUS_INVALID_HANDLE` (or
    `STATUS_INVALID_PARAMETER` for `IRP_MJ_CREATE` with a non-zero `Context`),
    clearing reply `Context` before completion without invoking filesystem
    callbacks, while `Context == 0` volume-handle queries continue to work and
    duplicate or invalid `IRP_MJ_CLOSE` events are ignored.
  - Synchronize `QueueIoEvent` (`CreateThreadpoolWork` and
    `SubmitThreadpoolWork`) against `CloseThreadpoolCleanupGroupMembers` with a
    per-instance `SRWLOCK` and `Stopping` flag in `DOKAN_INSTANCE_THREADINFO`,
    retiring unqueued batch frames with balanced `DOKAN_IO_BATCH` references
    during shutdown (and unwinding startup queueing failures).
  - Drain and recycle any remaining `DOKAN_OPEN_INFO` entries in
    `DeleteDokanInstance` after joining worker threads and before destroying
    `FileNameTable`, without invoking `CloseFile` after unmount (synthetic
    `Cleanup`/`CloseFile` for canceled or timed-out `IRP_MJ_CREATE` remains
    tracked by #1461).
  - Update the `CloseFile` documentation in `dokan/dokan.h` and add unit,
    concurrency, and live-driver regression tests in `DokanOpenTableSuite`
    (`tests/driver_test/src/suites/dokan_open_table_test.cpp`) and
    `DokanEventResultSuite`
    (`tests/driver_test/src/suites/dokan_event_result_test.cpp`).
- Kernel - Replace `%I64x` pointer format specifiers with `%p` in
  `DokanLockWarn` and `DokanLockNotifyResolved` (`sys/dokan.c`), guard `%wZ`
  `DbgPrintEx` calls in `DokanLockWarn` on `PASSIVE_LEVEL`, synchronize
  `DokanResourceDebugInfo` updates and owner/site snapshots under a non-paged
  file-static `KSPIN_LOCK` (`g_DokanLockDebugSpinLock`, with `DECLSPEC_NOINLINE`
  helpers), and remove the racy post-`InterlockedOr`/`InterlockedAnd` `ASSERT`s
  in `DokanSetFlag` and `DokanClearFlag` (`sys/dokan.h`) (#1691).
- Kernel - Cap queued `DOKAN_IRP_LOG_MESSAGE` events per DCB at
  `DOKAN_LOG_MAX_ENTRY_CACHED` (1024, drop-newest) via
  `DokanDCB::QueuedLogEventCount`
  without capping non-log IRP events, synchronize the active logging-volume
  count under `g_DokanLogEntryList.Resource` to remove the sticky
  `g_DokanDriverLogCacheEnabled` flag and drain cached global (`Vcb == NULL`)
  log entries on the `1 -> 0` transition, guard `RequestContext == NULL` in
  `PopDokanLogEntry`, add `IO_ERROR_LOG_PACKET` `C_ASSERT` bounds, and keep
  `DokanGetIoctlStr` non-paged (#1690).
- Kernel - Defer non-paging `IRP_MJ_WRITE` completions needing an EOF or
  pending-overwrite update off the reply thread when `Fcb->MainResource` is
  contended (`DokanFCBTryLockRO`, `DokanTryCompleteWrite`, and
  `DokanFinishDeferredWrite` in `sys/dokan.h` and `sys/write.c`), coalescing
  deferred completions per FCB in FIFO order (`sys/event.c`) on
  `DelayedWorkQueue` under `Dcb->CancelWorkRundown` (with synchronous fallback
  on teardown, rundown, or allocation failure) so EOF,
  `FILE_NOTIFY_CHANGE_SIZE`, modified-flag, `CurrentByteOffset`, and IRP
  completion stay together without stalling section flushes or
  `NtCreateSection` (#1689, #759, #1119).
- Kernel - Validate `IOCTL_REDIR_QUERY_PATH` and `IOCTL_REDIR_QUERY_PATH_EX`
  input buffers before logging or matching the path name (`sys/network.c`),
  checking minimum header size (`FIELD_OFFSET(QUERY_PATH_REQUEST, FilePathName)`
  for legacy requests, returning `STATUS_BUFFER_TOO_SMALL`), `NULL` input
  buffers, `PathNameLength` via `DokanCoreValidateQueryPathRequest`
  (`sys/core/wire_validate.{h,c}`, capped at 65534 even bytes), and
  `QUERY_PATH_REQUEST_EX.PathName` bounds; guard `DokanHandleQueryPathIoctl`
  and `DokanStripUncPrefix` with `DokanIsNetworkFileSystem`, and strip UNC
  prefixes in `DokanBuildCreateFileName` (`sys/create.c`) only when
  `RelatedFileName == NULL` (#1688).
- Kernel - Add status-returning `DokanFlushAndPurgeFcbRange` (`sys/fileinfo.c`,
  `sys/dokan.h`) to propagate `CcFlushCache` writeback errors (and return
  `STATUS_NO_SUCH_DEVICE` when skipping writeback during pending unmount) while
  skipping `CcPurgeCacheSection` on live-volume flush failures so dirty pages
  stay resident; fail `DokanDispatchRead` and `DokanDispatchWrite` early on
  flush error, and update `DokanDispatchFlush` (`sys/flush.c`) to flush
  non-directory data sections (purging on `IRP_MN_FLUSH_AND_PURGE`) before
  `DokanFCBLockRO` and fail invalid or unmounting file-handle CCBs
  (`STATUS_NO_SUCH_DEVICE` when unmount is pending, else
  `STATUS_INVALID_DEVICE_REQUEST`) while keeping `STATUS_SUCCESS` for
  non-volume and `FsContext2 == NULL` opens (#1687).
- Kernel - Validate `IRP_MJ_READ` and `IRP_MJ_WRITE` completion replies via
  `DokanCoreValidateIoReply` (`sys/core/irp_math.{h,c}`): force
  `IoStatus.Information = 0` on `!NT_SUCCESS` replies without touching caller
  buffers, cached `FileSize`, modified flags, or `CurrentByteOffset`; reject
  `NT_SUCCESS` replies with `BufferLength` exceeding the requested length (or
  invalid append combinations) with `STATUS_INVALID_PARAMETER`; compute
  non-append end offsets in-kernel without overflow; reject negative reported
  `FILE_WRITE_TO_END_OF_FILE` end offsets when `written > 0` (keeping
  `0 <= reported < written` succeeding without updating cached `FileSize` or
  `CurrentByteOffset` pending `GAP-45`); zero only the unread tail on short
  successful `IRP_PAGING_IO` reads; and stop `IRP_PAGING_IO` data writes from
  advancing cached `FileSize` or `SizeEpoch` (#1681, #1555).
- Kernel - Drain allowlisted `IRP_MJ_QUERY_INFORMATION` replies that acquire no
  FCB or VCB `ERESOURCE` (`DokanIsLockFreeQueryInfoIrp`, excluding
  `FileAllInformation`) after `PagingList` and before `ForceCancelList` and
  `CompleteList` in `sys/event.c` so batched size queries (such as
  `NtCreateSection` -> `FsRtlGetFileSize`) do not stall behind earlier
  `MainResource`-acquiring replies, suppress cached size publication via
  `DokanSuppressOvertakingSizeQueries` when a promoted
  `FileStandardInformation` or `FileNetworkOpenInformation` reply overtakes an
  earlier `SizeEpoch`-bumping entry on the same FCB, and emit reply-batch
  validation errors via `LogReplyBatchError` after releasing
  `PendingIrp.ListLock` at `PASSIVE_LEVEL` (#1680, #759, #1119).
- Kernel - Resolve and validate `IRP_MJ_READ` and `IRP_MJ_WRITE` byte ranges
  at dispatch via `DokanCoreResolveIoRange` (`sys/core/irp_math.{h,c}`),
  handling `FILE_WRITE_TO_END_OF_FILE` (`-1` on writes, returning
  `STATUS_SUCCESS` with `Information = 0` for paging writes) and synchronous
  non-paging `FILE_USE_FILE_POINTER_POSITION` (`-2`), rejecting invalid
  negative offsets, non-synchronous or paging `-2`, and ranges exceeding
  `INT64_MAX` with `STATUS_INVALID_PARAMETER` (including zero-length offset
  validation), and passing the resolved offset (or `NULL`/`0` for write-to-EOF)
  to section flush/purge without mutating
  `IrpSp->Parameters.{Read,Write}.ByteOffset` (#1678).
- Kernel - Zero-initialize `IO_STATUS_BLOCK` in
  `DokanSendIoContlToMountManager` and read `iosb.Status` only after
  `STATUS_PENDING` (preserving `IoCallDriver`'s status on synchronous
  completion and asserting `PASSIVE_LEVEL` with special kernel APCs enabled),
  zero-initialize `MOUNTMGR_QUERY_AUTO_MOUNT` in `DokanQueryAutoMount`, and
  guard `USHORT` offset-plus-length sums in `DokanSendVolumeMountPoint` and
  `DokanSendVolumeCreatePoint` with `STATUS_INTEGER_OVERFLOW`
  (`sys/util/mountmgr.{h,c}`) (#1676).
- Kernel / Library - Validate `DokanCompleteQueryVolumeInformation` replies per
  class via `DokanCoreValidateQueryVolumeReply` (`sys/core/volume_label.{h,c}`,
  `sys/volume.c`), initializing `IoStatus.Information = 0`, preserving
  `EventInfo->Status` on non-output statuses, then rejecting missing/empty
  caller buffers or replies exceeding the caller buffer length with
  `STATUS_INSUFFICIENT_RESOURCES` and other invalid replies with
  `STATUS_INVALID_PARAMETER`, allowing zero-length `STATUS_BUFFER_OVERFLOW`
  only when the caller buffer is smaller than `sizeof(FILE_FS_*_INFORMATION)`,
  requiring an even `VolumeLabelLength` capped at 65,534 bytes
  (`UINT16_MAX - 1`) on `FileFsVolumeInformation` `STATUS_BUFFER_OVERFLOW`
  replies, and routing cached `Dcb->VolumeLabel` overrides through
  `DokanCorePlanFsVarStringOutput` while zeroing the trailing output slice. In
  `dokan/volume.c`, return `STATUS_BUFFER_OVERFLOW` with the full
  `VolumeLabelLength` and byte-granular prefix copy in
  `DokanFsVolumeInformation`, bound name scans with `wcsnlen`, address
  variable-length reply payloads via `FIELD_OFFSET`, and zero
  `EventInfo->BufferLength` when returning `STATUS_BUFFER_OVERFLOW` for buffers
  smaller than `sizeof(FILE_FS_*_INFORMATION)`, removing the
  `InfoQueriesTest.FileFsVolumeInfoSmallBufferOverflow` xfail from the
  `dokan_memfs` and `dokan_mirror` baselines (#1673, #1495).
- Kernel - Serialize `Fcb->FileName` updates in `DokanRenameFcb` against all
  five runtime `FsRtlNotify*` call sites using a per-volume
  `Vcb->DirNotifyNameLock` `ERESOURCE` (exclusive around the `Fcb->FileName`
  assignment, shared around `FsRtlNotify*` calls, ordered
  `Vcb->Resource` -> `Fcb->MainResource` -> `Vcb->DirNotifyNameLock` ->
  `Vcb->NotifySync`), retiring `driver_test` `GAP-33` (#1672, #1544).
- Kernel - Add `DokanHasSingleMdlSpan` and `DokanMapSingleMdl`
  (`sys/util/irp_buffer_helper.{h,c}`) to reject zero `RequiredLength`,
  chained, and undersized MDLs with `STATUS_INVALID_PARAMETER` (and `NULL` MDLs
  or mapping failures with `STATUS_INSUFFICIENT_RESOURCES`) across
  `IRP_MJ_READ` and `IRP_MJ_WRITE`, restrict `FileObject == NULL` recognizer
  reads to `KernelMode` MDL-backed disk-device requests and zero-fill their
  buffer, remove the `Irp->UserBuffer` fallback in `DokanCompleteRead`, and in
  `DokanDispatchWrite` reject `NULL` MDL-less buffers, probe non-`KernelMode`
  and copy MDL-less buffers under local SEH, and defer large-write
  `EVENT_CONTEXT` staging until copy and header allocation succeed with
  `__finally` cleanup (#1671).
- Kernel - Pass `FILE_DEVICE_SECURE_OPEN` when creating the three global
  control devices (`\Device\Dokan_3`, `\Device\DokanFs3`, and
  `\Device\DokanCdFs3`) in `DokanCreateGlobalDiskDevice` (`sys/init.c`) so the
  I/O Manager applies the device security descriptor to trailing-name and
  relative opens as well as bare opens (keeping per-mount disk and network
  volume devices gated on an explicit `VolumeSecurityDescriptor`), and in
  `DokanDispatchCreate` (`DokanHandleNonVolumeCreate`, `sys/create.c`) reject
  non-empty `FileName` (`STATUS_OBJECT_NAME_INVALID`) and non-`NULL`
  `RelatedFileObject` (`STATUS_INVALID_PARAMETER`) when `Vcb == NULL`, setting
  `IoStatus.Information = FILE_OPENED` on bare opens (#1669, #1401).
- Kernel - Size and zero-initialize pre-start `FileFsVolumeInformation` and
  `FileFsAttributeInformation` responses in `sys/volume.c` from `FIELD_OFFSET`
  via `DokanCorePlanFsVarStringOutput` (`sys/core/volume_label.{h,c}`),
  rejecting buffers smaller than `sizeof(FILE_FS_*_INFORMATION)` with
  `STATUS_BUFFER_TOO_SMALL` and `NULL` `SystemBuffer` (including
  `FileFsDeviceInformation`) with `STATUS_INVALID_PARAMETER`, matching NTFS
  byte-granular `STATUS_BUFFER_OVERFLOW` semantics (full `VolumeLabelLength`
  vs. copied `FileSystemNameLength`), setting `FILE_READ_ONLY_VOLUME` on
  read-only devices, and reporting `MaximumComponentNameLength = 255`
  (#1668, #1401, #1488, #1495).
- Kernel - Pin `Dcb->RemoveLock` across pending-IRP registration,
  `DokanEventNotification`, and trailing logging in `DokanRegisterPendingIrp`
  (`sys/event.c`, returning `STATUS_NO_SUCH_DEVICE` on acquisition failure),
  limit `DOKAN_LOG_END_MJ` (`sys/util/log.h`) to `DDbgPrint` on `DoNotComplete`
  and `STATUS_PENDING` exits so dispatch unwind does not touch `Vcb` or the
  global log cache, and in `DokanDispatchRequest` (`sys/dispatch.c`) log the
  exit line while `OpenFileCount` is held and call `DokanReleaseVcbOpenRef`
  before `DokanCompleteIrpRequest` when releasing the VCB open reference
  (#1667, #1387).
- Kernel / Library / Testing - Fix file-information, directory-cursor,
  create-path, and alternate-stream filename edge cases with no public ABI
  change (#1411, #1629, #1640, #1648):
  - Move `DokanHasOpenDescendantFcb` into `DokanPrepareRenameDispatch`
    (`sys/fileinfo.c`) after rename-input validation and the volume-root guard
    and before `FlushAllCachedFcb`, so invalid `FileRenameInformationEx` flags
    return `STATUS_NOT_SUPPORTED` instead of `STATUS_ACCESS_DENIED` on
    directories with open descendants (#1640).
  - Normalize non-zero `NT_SUCCESS` `FileDispositionInformation(Ex)` replies to
    `STATUS_INVALID_PARAMETER` in `DokanCompleteDispositionInformation`
    (`sys/fileinfo.c`), after the `FO_CLEANUP_COMPLETE` (`STATUS_FILE_CLOSED`)
    and volume-root (`STATUS_CANNOT_DELETE`) guards, preserving
    `DOKAN_FCB_STATE_DELETE_PENDING` and `DOKAN_DELETE_ON_CLOSE`.
  - Exempt `FilePositionInformation` from the `IS_DEVICE_READ_ONLY` gate in
    `DokanDispatchMajorFunction` (`sys/dispatch.c`) so overlapped handles on
    `DOKAN_OPTION_WRITE_PROTECT` mounts can update
    `FileObject->CurrentByteOffset` like synchronous handles.
  - Rewind `DokanCCB::Context` to 0 when a pended `SL_RESTART_SCAN` (without
    `SL_INDEX_SPECIFIED`) `IRP_MN_QUERY_DIRECTORY` is canceled or timed out via
    non-paged `DokanRewindDirectoryCursorOnCanceledRestart` (`sys/directory.c`,
    `sys/dokan.h`, `sys/event.c`, `sys/notification.c`), matching failed
    completions without rewinding on synchronous registration failure (#1411).
  - Require `Length >= 2 * sizeof(WCHAR)` before checking a leading `\\` in
    `DokanDispatchCreate`, and reject empty, odd-length, `NULL`, or unrooted
    names when `RelatedFileName == NULL` (plus unrooted results after
    `DokanStripUncPrefix`) in `DokanBuildCreateFileName` (`sys/create.c`).
  - Trim repeated trailing backslashes in `DokanCoreParentSpan`
    (`sys/core/path_rules.c`) so non-root parent spans never end with `\`.
  - Canonicalize `:$DATA` and `::$DATA` stream aliases in internal
    `dokan/dokan_filename.{h,c}` when `DOKAN_OPTION_ALT_STREAM` is set (reusing
    `DokanCoreTrimDefaultDataStream`), so handles opened through either alias
    share one name slot and post-create callbacks (`ReadFile`, `Cleanup`,
    `CloseFile`, and others) receive the canonical name without the `:$DATA` /
    `::$DATA` suffix while `ZwCreateFile` still receives the raw `fileName`.
    Keep stream-source renames from relocating descendants and restrict
    stream-source or stream-target renames to exact-slot displacement (matching
    `sys/util/fcb.c`), leaving sibling streams and non-`$DATA` stream types
    such as `\d:$I30:$INDEX_ALLOCATION` active.
  - Fix the `[MS-FSA]` `2.1.5.15.10` citation on `DokanCoreValidatePositionInfo`
    (`sys/core/fileinfo_rules.h`) and replace dead `[ms-fsa-rename]` and
    `[ms-fscc-fileinfo]` links in `tests/fstest/CONFORMANCE_GAPS.md`.
  - Add regression tests for the fixes above, plus batched odd-`WCHAR`
    directory `SearchPattern` framing, 0-byte and undersized
    `FSCTL_REQUEST_OPLOCK` buffers (#1629), and `> 65534`-byte relative
    `NtCreateFile` paths in `tests/fstest/` (#1648).
- Kernel - Validate user-mode `FILE_*_DIR_INFORMATION` reply chains via
  `DokanCoreValidateDirEntryChain` (`sys/core/wire_validate.{h,c}`,
  `sys/directory.c`) before copying into caller buffers, rejecting bad offsets,
  alignment, `FileNameLength`, `ShortNameLength`, unsupported classes, and
  zero-length replies while keeping truncated single-entry
  `STATUS_BUFFER_OVERFLOW` replies (#1633, #1401, #1409).
- Kernel - Avoid unlocked `Fcb->FileName` reads in `DOKAN_EVENT_DEBUG_LOCK`
  contention warnings, evict GC-queued conflicting rename targets in
  `DokanDetachConflictingRenameTargetLocked` before locking the source FCB, and
  clear `fileObject->FsContext2` consistently after `DokanFreeCCB` in
  `DokanDispatchClose` (#1626, #1401).
- Kernel - Reject non-directory `IRP_MN_QUERY_DIRECTORY` handles and malformed
  or oversized search patterns before MDL allocation, synchronize one-time
  `DokanCCB::SearchPattern` latching under `Fcb->MainResource`, map completion
  output buffers through `GetOutputBuffer`, and update `DokanCCB::Context` with
  64-bit interlocked operations without `Fcb->MainResource`
  (#1622, #1158, #1411).
- Kernel - Serialize `DokanNotifyChangeDirectory` under `Vcb->Resource` and
  `Fcb->MainResource` against unmount, `FO_CLEANUP_COMPLETE`, and
  delete-pending state, and update post-create `FileObject->Flags`
  (`FO_CLEANUP_COMPLETE`, `FO_FILE_MODIFIED`) atomically via `InterlockedOr`
  (#1620, #1451).
- Kernel - Enforce image and data section checks, checked cache flush/purge
  (`DokanFlushAndPurgeFcbChecked`), in-flight destructive-create serialization
  against section creation and concurrent writes, EOF reconciliation, and
  directory change notifications for `FILE_OVERWRITE`, `FILE_OVERWRITE_IF`, and
  `FILE_SUPERSEDE` (#1619, #1338, #1554).
- Kernel - Harden `DokanCompleteQuerySecurity` (skip MDL mapping on overflow
  and short replies, reject 0-byte, invalid self-relative, and non-zero
  `NT_SUCCESS` replies with `STATUS_INVALID_PARAMETER`, and return
  `STATUS_INSUFFICIENT_RESOURCES` on `NULL` MDL mapping) and validate or
  convert `SECURITY_DESCRIPTOR` inputs (including absolute descriptors via
  `RtlAbsoluteToSelfRelativeSD`) in `DokanDispatchSetSecurity`
  (#1612, #1381, #1401).
- Kernel - Track per-CCB `ShareAccessAdded` ownership and commit
  `IoSetShareAccess` / `IoUpdateShareAccess` only after oplock checks finish
  synchronously, preventing double-counting on oplock-break retry and
  `IoRemoveShareAccess` underflow on canceled parked creates (#1611, #1456).
- Kernel - Preserve bounded FIFO fairness in `DokanPullEventsLocked` by stopping
  when the next queued event does not fit a non-empty batch, unify reply-batch
  framing in `DokanCoreStepReplyBatch`, and add `DokanCorePlanUtf16Append` for
  `AppendVarSizeOutputString` (#1608, #1409, #1573).
- Kernel - Always pass `Fcb->UncleanCount` for exclusive oplock requests
  regardless of `DOKAN_OPTION_FILELOCK_USER_MODE`, make `DokanOplockComplete`
  non-paged and recheck `FsRtlCheckLockForReadAccess` on resumed non-paging
  reads, release byte-range locks before `DokanCheckOplock` in
  `DokanExecuteCleanup`, and reject `IRP_MN_LOCK` once `FO_CLEANUP_COMPLETE` is
  set (#1605).
- Kernel - Count only expired pending IRPs toward pre-keepalive unmount, keep
  `FSCTL_RESET_TIMEOUT` from overriding canceled or async-failed
  `IRP_MJ_CREATE` entries, drain forced cancels and async failures promptly
  after sleep-resume clock jumps, and extract 64-bit sweep classification and
  timer math into `sys/core/irp_math.{h,c}` (#1603, #1409, #1497).
- Kernel - Rewrite user-mode `STATUS_PENDING` replies in
  `DokanDispatchCompletion` instead of stranding detached IRPs, release
  `DOKAN_MDL_ALLOCATED` MDLs symmetrically via `DokanFreeAllocatedMdl`
  (preserving `RequestFlags` across `DokanOplockComplete`), and pass `NULL`
  `WaitBlockArray` in `NotificationThread` to drop its pool allocation and OOM
  exit path (#1602).
- Kernel - Complete `Irp` when `DokanBuildRequestContext` fails, catch expected
  exceptions inside `DokanDispatchRequest` so each IRP completes once in
  `__finally` before releasing the VCB open reference, preserve `ExceptionCode`
  for non-VCB Dokan devices in `DokanExceptionHandler`, and release
  `Fcb->MainResource` in `__finally` if `FsRtlNotifyFullChangeDirectory` raises
  (#1594).
- Kernel / Testing - Work around Windows Filter Manager (`fltMgr.sys` prior to
  `10.0.26100.7019`, including builds `14393`, `17763`, `19041`, `22621`, and
  unpatched `26100.1742`) waiting with `Irp = NULL` on synchronized pending IRPs
  inside a caller critical region, which deadlocked or stalled cancellation of
  `IRP_MJ_CREATE` and `IRP_MJ_SET_INFORMATION` (#1496, #1497, #1498):
  when a top-level, non-paging, synchronous VCB `IRP_MJ_CREATE` or
  `IRP_MJ_SET_INFORMATION` arrives at `PASSIVE_LEVEL` on its originating thread
  with normal kernel APCs disabled and special kernel APCs enabled,
  `DokanBuildRequest` (`sys/dispatch.c`) holds a stack-allocated wait context in
  `DRIVER_CONTEXT_SYNC_WAIT` (slot 0, disjoint from pull IRPs, cleared on entry
  and preserved across `DokanBuildRequestForRetry` in `RetryIrps`), suppresses
  `IoMarkIrpPending` via `DokanMarkIrpPending` (`sys/dispatch.c`) at the two
  pend sites in `sys/event.c`, intercepts completion in
  `DokanCompleteIrpRequest` (`sys/dokan.c`), waits outside Dokan
  locks and `FsRtlEnterFileSystem` via `FsRtlCancellableWaitForSingleObject`
  with `Irp` non-NULL (pre-checking `Irp->Cancel` and calling `IoCancelIrp` on
  `STATUS_CANCELLED` or `STATUS_THREAD_IS_TERMINATING`), and completes the IRP
  once inline with no ABI change. Also complete the IRP on the defensive
  context/VCB error returns in `DokanRetryCreateAfterOplockBreak`
  (`sys/create.c`) and `DokanRegisterAsyncCreateFailure` (`sys/event.c`),
  cancel already-canceled entries in `RetryIrps` (`sys/notification.c`) before
  re-dispatch, and switch `DokanResourceLockWithDebugInfo` (`sys/dokan.c`)
  backoff to non-alertable so polling cannot consume a pending kernel-mode
  alert. Prune resolved `driver_test` `GAP-01`, `GAP-02`, and `GAP-03`
  baselines (and the three build-`26100` runtime `GTEST_SKIP()` guards in
  `CancelSuite`) plus `fstest` `GAP-32` (`dokan_memfs.json` and
  `dokan_mirror.json`), and add `CancelSuite.CancelOverlappedFlagCreateAtGate`,
  `CancelSuite.TerminateThreadWithParkedSetEndOfFile`, and
  `RenameFlagsSuite.OplockParkedSyncHandleRenameCancelPreservesFcbIdentity`.
- Kernel / Testing - Serialize `FileEndOfFileInformation` and
  `FileAllocationInformation` against oplock breaks and mapped sections, and
  guard cached FCB size freshness: validate input buffer lengths, reject
  directories and negative sizes via `DokanCoreValidateSetFileSize` with
  `STATUS_INVALID_PARAMETER`, run non-paging `DokanCheckOplock` first under
  exclusive `Fcb->MainResource` (re-dispatching via `Dcb->PendingRetryIrp`
  through shared non-paged `DokanRetryIrpAfterOplockBreak`, hoisted from
  `sys/lock.c`, so the oplock ACK thread never self-deadlocks upgrading
  `MainResource` from shared to exclusive), call `MmCanFileBeTruncated`
  unconditionally when `DataSectionObject != NULL`, run checked flush/purge on
  both EOF and allocation truncations below cached `FileSize` (keeping purge
  best-effort on extensions, equal-size requests, and unused-preallocation
  trims at or above cached `FileSize` so active mapped views below the new size
  stay allowed, matching NTFS), and fence
  `SyncTypeCreateSection` per IRP via `DOKAN_PENDING_TRUNCATE_COUNTED` while
  releasing `MainResource` before `DokanRegisterPendingIrp`; serialize
  `PendingOverwriteCount` and `OverwriteDoneEvent` `0 -> 1` / `1 -> 0`
  transitions under leaf `Fcb->OverwriteEventLock` via non-paged
  `DECLSPEC_NOINLINE` helpers (releasing on completion, registration failure,
  timeout/unmount, and `DISPATCH_LEVEL` cancellation outside
  `IrpList->ListLock`), and track per-IRP concurrent non-paging write
  high-water marks on `Fcb->PendingTruncateList` (capping sibling pending
  overwrite creates and resizes via hoisted
  `DokanCapPendingOverwriteWriteEnds`) so delayed resize replies do not roll
  cached `FileSize` back over concurrent writes and late overwrite completions
  do not resurrect writes superseded by a resize; add leaf `Fcb->SizeLock` and
  monotonic `SizeEpoch` across extending writes, positive non-paging writes
  completing during a pending overwrite/resize (preserving the lock-free
  covered-write fast path via `DokanReadFcbFileSize` and `MainResource`-free
  paging writes), overwrite/supersede create completions,
  `FileEndOfFileInformation` / `FileAllocationInformation` completions
  (including `IRP_PAGING_IO` extensions, clamping `FileSize` when
  `AllocationSize < FileSize`), and size-changing query publications, skipping
  stale or negative `DokanCompleteQueryInformation` size updates; prune
  resolved `GAP-05`
  `fstest` baselines and `GAP-11`
  `PlaceholderZeroAllocationSizeRejectsMappedAllocationTruncation` from
  `tests/driver_test/baselines/dokan_driver.json`, and add regression tests in
  `FileInfoSuite` (#1554, related #759).
- Kernel / Library / Samples / Testing - Add freestanding C11
  `sys/core/fileinfo_rules.{h,c}` (with `sys/abi_static_asserts.c` WDK/SDK
  checks and `tests/sys_core/fileinfo_rules_test.cpp`) and harden file
  information query, disposition, and position handling: preserve
  I/O-manager-prefilled `AccessInformation`, `ModeInformation`, and
  `AlignmentInformation` in `FileAllInformation` (accepting the
  `FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName)` header length
  in `sys/fileinfo.c` and `dokan/fileinfo.c`, copying only the four FSD-owned
  sub-structures, and resetting `IoStatus.Information` before
  `FillNameInformation`); fail closed with `STATUS_INVALID_PARAMETER` on short
  `NT_SUCCESS` `FileAllInformation`, `FileStandardInformation`, and
  `FileNetworkOpenInformation` replies without overwriting FCB file sizes;
  return `STATUS_BUFFER_TOO_SMALL` on undersized
  `FileNetworkPhysicalNameInformation` headers and populate `FileNameLength`
  before appending the path in `sys/network.c`; reject undefined
  `FileDispositionInformationEx` flag bits with `STATUS_NOT_SUPPORTED` in
  `sys/fileinfo.c` and `dokan/setfile.c` (and delegate
  `FileRenameInformationEx` flag validation to
  `DokanCoreValidateRenameExFlags`); enforce `FILE_DISPOSITION_ON_CLOSE`
  against per-handle `DOKAN_DELETE_ON_CLOSE` state without altering FCB
  delete-pending (forwarding `FILE_DISPOSITION_ON_CLOSE` clears so
  `dokan_mirror` and `dokan_memfs` clear latched `FILE_DELETE_ON_CLOSE` state
  before the kernel clears `DOKAN_DELETE_ON_CLOSE` on completion, and failing
  with `STATUS_FILE_CLOSED` if `FO_CLEANUP_COMPLETE` is already set); refuse
  `NT_SUCCESS` delete disposition replies on the volume root (and its default
  index stream aliases, checking both request delete intent and the replied
  `DeletePending` echo) with `STATUS_CANNOT_DELETE` at completion while
  preserving backend error statuses such as `STATUS_DIRECTORY_NOT_EMPTY`;
  reject negative `FilePositionInformation` offsets and unaligned offsets on
  `FO_NO_INTERMEDIATE_BUFFERING` handles reaching `dokan3.sys` (including
  overlapped UNC handles; synchronous `FO_SYNCHRONOUS_IO` network/UNC
  `FilePositionInformation` on `mirror_unc` remains baselined under `GAP-08`)
  with `STATUS_INVALID_PARAMETER`; prune resolved `fstest` baselines (`GAP-43`
  and resolved `GAP-13` and `GAP-21` entries); and add `FileInfoSuite` in
  `tests/driver_test/` (#1409, #1579).
- Kernel / Testing - Pre-allocate and stage the canonicalized rename
  destination buffer (`DOKAN_PENDING_RENAME` in `DRIVER_CONTEXT_EVENT`) at
  `IRP_MJ_SET_INFORMATION` dispatch before `DokanCheckOplock` and
  `DokanRegisterPendingIrp`, consuming it in `DokanCompleteSetInformation`
  instead of allocating post-commit or trusting user mode's echoed
  `EVENT_INFORMATION.Buffer` (with non-paged `DokanFreePendingRenameContext`
  cleanup across all completion, cancel, oplock-failure, timeout/unmount,
  registration-failure, and dispatch-unwind paths, plus a mirror `IRP_MJ_WRITE`
  guard in `DokanFreePendingWriteEventContext`); normalize non-zero
  `NT_SUCCESS` rename replies to `STATUS_INVALID_PARAMETER` without mutating
  `Vcb->FcbTable` to stay aligned with `dokan/setfile.c`; unconditionally zero
  `Irp->IoStatus.Information` in `DokanCompleteSetInformation`; latch lock-free
  `DokanFCB::RenameOutcomeUnknown` via `WriteRelease8` on rename cancel/timeout
  so `DokanGetFCB`, `DokanScheduleFcbForGarbageCollection`, and
  `DokanIsFcbDetachedOrUnlinked` detach the canceled or timed-out rename's
  source FCB on subsequent opens of the old path instead of reusing it to alias
  `SectionObjectPointers` or collide on `FILE_CREATE` (intervening opens of the
  old path that land before a late `MoveFile` commit install an unmarked
  replacement FCB and are not fenced), and also scan non-`Unlinked`
  `RenameOutcomeUnknown` entries on `Vcb->ReplacedFcbList` in
  `DokanHasOpenDescendantFcb` so an intervening open/close cannot bypass
  open-descendant directory rename rejection before the original handle closes
  (related #1425, #1579);
  fix `IsCachedDescendantFcb` to enforce path component boundaries via
  `DokanCoreHasUncBoundary` (preserving directory-attached `:stream` flushes
  when alternate streams are enabled) and honor `DOKAN_EVENT_CASE_SENSITIVE`
  via `RtlPrefixUnicodeString`; fix `IsInSameDirectory` using
  `DokanCoreParentSpan` and `RtlEqualUnicodeString` with the mount
  case-sensitivity policy (removing `GetParentDirectoryEndingIndex` and its
  malformed `-1 == -1` match); prune resolved `driver_test` `GAP-32` and
  `fstest` `GAP-44` baselines; and add regression tests in `RenameFlagsSuite`
  and `PagingAndFcbLockSuite`.
- Kernel / Testing - Harden `IRP_MJ_SET_INFORMATION` and rename dispatch in
  `sys/fileinfo.c`: remove `ObReferenceObjectByHandle` on
  `FILE_RENAME_INFORMATION.RootDirectory` (and `PopulateRelativeRenamePath`),
  validate `Parameters.SetFile.FileObject` belongs to the mount's device/VPB
  with a valid `CCB` (`STATUS_NOT_SAME_DEVICE` / `STATUS_INVALID_PARAMETER`),
  and snapshot the target parent FCB name under `DokanFCBLockRO` before
  unlocking it and locking the source FCB (eliminating cross-filesystem
  `FsContext2` type confusion, dual-FCB lock deadlocks, and
  `ObDereferenceObject` under `MainResource`); replace duplicate rename
  dry-run sizing with single-pass `DokanCorePlanSimpleRename` /
  `DokanCorePlanTargetRename` / `DokanCoreCalcRenameEventLength` planning
  (fixing UNC fully qualified renames, #1099, trailing-backslash regular-file
  simple renames, qualified/relative stream rename rejection, and volume-root
  rename rejection with `STATUS_ACCESS_DENIED`); validate rename input buffer
  lengths and reject undefined `FileRenameInformationEx` flag bits outside
  `0x000001FF` with `STATUS_NOT_SUPPORTED` (#1579); enforce
  `EVENT_CONTEXT_MAX_SIZE` before `AllocateEventContext` for all
  `SetInformation` classes (incrementing `LargeIRPRegistrationCanceled`), and
  set `Operation.SetFile.BufferLength` on rename events to the serialized
  `DOKAN_RENAME_INFORMATION` size (`FIELD_OFFSET(DOKAN_RENAME_INFORMATION,
  FileName) + FileNameLength`, excluding the trailing NUL in the exact-sized,
  8-byte-aligned frame) instead of the caller's `SetFile.Length`; reject
  volume-root directory rename sources before `FlushAllCachedFcb` so rejected
  root renames do not flush/purge cached descendants; fix
  pass-by-value `UNICODE_STRING` `%wZ` logging in
  `PopulateRenameEventInformations`; remove the now-unused
  `DokanSearchWcharinUnicodeStringWithUlong` helper from `sys/util/str.{h,c}`;
  prune resolved `GAP-03`, `GAP-14` (rename), `GAP-35`, `GAP-43` (rename), and
  `InfoQueriesTest.ReadDirectoryChangesSameDirRenameDifferentParentCase`
  (`GAP-13`, passing via live target-parent FCB casing before
  `IsInSameDirectory` was updated) `fstest` baseline entries, mark
  `RenameMoveTest.RenameOverDataMappedTargetPreservesMappedView` (`GAP-04`)
  `allow_xpass` on `mirror_unc` when a host minifilter pre-faults remote files
  on open; and expand `RenameFlagsSuite` in `driver_test`.
- Kernel / Testing - Extract Layer 1 pure-C11 UTF-16 reverse-search,
  prefix-change, and rename planning helpers into `sys/core/path_rules.{h,c}`
  (`DokanCoreFindLastUtf16Char`, `DokanCorePlanChangePrefix`,
  `DokanCorePlanSimpleRename`, `DokanCorePlanTargetRename`,
  `DokanCoreCalcRenameEventLength`), harden `sys/util/str.{h,c}` (guard `NULL`
  buffers in `DokanFreeUnicodeString`, guard `NULL`/malformed inputs in
  `DokanAllocDuplicateString` and `DokanDuplicateUnicodeString`, make
  `DokanDuplicateUnicodeString` self-copy safe and avoid zero-byte allocations
  when `MaximumLength == 0`, guard `NULL`/overflow/zero-byte allocations,
  malformed `%wZ` mismatch logging, and `RtlUnicodeStringCopy` /
  `RtlUnicodeStringCat` return statuses in `ChangePrefix`, and fix
  `WCHAR`-index vs. byte-length clamping in
  `DokanSearchWcharinUnicodeStringWithUlong`), migrate reverse-backslash
  lookups in `sys/dokan.c` and `sys/event.c` to `DokanCoreFindLastUtf16Char`,
  and expand `tests/sys_core/path_rules_test.cpp` (#1409).
- Kernel / Testing - Extract Layer 1 pure-C11 create policy rules
  (`sys/core/create_rules.{h,c}`: `DokanCoreValidateVolumeOpen`,
  `DokanCoreValidateCreatePolicy`, `DokanCoreEffectiveCreateOptions`,
  `DokanCoreShouldMarkDeleteOnClose`, `DokanCoreNormalizeCreateReply`), volume
  root path classification (`DokanCoreIsVolumeRootPath` in
  `sys/core/path_rules.{h,c}`), and the `IRP_MJ_CREATE` event frame planner
  (`DokanCorePlanCreateEvent` in `sys/core/wire_validate.{h,c}`, pinned via
  `sys/abi_static_asserts.c`): fix `DOKAN_UNICODE_STRING_INTERMEDIATE`
  `MaximumLength` over-reporting `Buffer[]` capacity by 4 bytes, stop masking
  non-missing read-only `FILE_OPEN_IF` errors (`STATUS_NOT_A_DIRECTORY`,
  `STATUS_OBJECT_PATH_NOT_FOUND`, `STATUS_ACCESS_DENIED`) into
  `STATUS_MEDIA_WRITE_PROTECTED`, reject destructive (`STATUS_ACCESS_DENIED`),
  delete-on-close, and target-dir volume opens and non-empty relative creates
  against non-FCB (`FsContext2 == NULL`) handles while preserving direct-device
  relative rename, suppress `DOKAN_DELETE_ON_CLOSE` on volume-root opens (`\`
  and its `$INDEX_ALLOCATION` aliases, keeping root named `$DATA` streams
  deletable; #1459), match pre-start `\System Volume Information`
  case-insensitively (#1488) and return `FILE_OPENED` on accepted pre-start
  opens, remove dead `PointerAlignSize`, and add `tests/sys_core` and
  `driver_test` coverage (#1409, #1459, #1488).
- Kernel / Testing - Count in-flight admitted `IRP_MJ_CREATE` requests
  (`DokanFCB::PendingCreateCount` / `DokanCCB::PendingCreateCounted`) in
  exclusive oplock grant checks (`DokanGetOplockRequestCount` in
  `sys/fscontrol.c`) and concurrent create oplock evaluation
  (`DokanEvaluateCreateOplockState` in `sys/create.c`), hand off to
  `UncleanCount` atomically under exclusive `Fcb->MainResource` in
  `DokanCompleteCreate` (and unwind on failure, cancel, timeout, or synchronous
  registration errors), move `FsRtlCheckOplockEx(...,
  OPLOCK_FLAG_OPLOCK_KEY_CHECK_ONLY, ...)` ahead of share/oplock break
  evaluation, preserve `FsRtlCheckOplock` error statuses (such as
  `STATUS_CANNOT_BREAK_OPLOCK`) and `STATUS_OPLOCK_BREAK_IN_PROGRESS` through
  `DokanCompleteCreate` for `FILE_COMPLETE_IF_OPLOCKED` opens (pruning
  `LocksOplocksTest.OplockCompleteIfOplockedFlag` from the `memfs` and `mirror`
  `fstest` baselines and `OpLocks.CompleteImmediatelyTest` from
  `tests/ifstest/baselines/dokan_common.json`), and add `CancelSuite`
  regression tests (#1456).
- Kernel / Library / Testing - Re-validate oplock-retried `IRP_MJ_CREATE` FCBs
  under `Fcb->MainResource` (`DokanResolveAndLockCreateFcb` /
  `DokanComputeCreateLookupKey` in `sys/create.c`): preserve full target paths
  on `SL_OPEN_TARGET_DIRECTORY` retries (fixing parent double-stripping and
  guarding `FILE_CREATE` collision and `FILE_DELETE_ON_CLOSE` parent transfer),
  unwind and re-resolve stale renamed, displaced (`ReplacedByRename`), or
  unlinked (`Unlinked`) FCBs while preserving `Vcb->Resource ->
  Fcb->MainResource` lock order, publish `DokanFCB::Unlinked` only after
  confirmed user-mode final delete cleanup (`DokanCompleteCleanup` verifying
  `EventInfo->Status == STATUS_SUCCESS` while preserving dispatch error
  statuses in `dokan/dokan_event_result.c` and normalizing outward
  `IRP_MJ_CLEANUP` completion to `STATUS_SUCCESS`) so `DokanGetFCB` detaches
  unlinked FCBs even while cached sections retain references, pre-detach live
  conflicting rename targets under their own `MainResource`
  (`DokanDetachConflictingRenameTargetLocked` in `sys/util/fcb.c` /
  `sys/fileinfo.c`), enforce `STATUS_DELETE_PENDING` ahead of `FILE_CREATE`
  collision checks
  (`CreateOpenTest.CreateNewOnDeletePendingFileReturnsDeletePending`), and add
  `CancelSuite` regression coverage (#1343, #1456).
- Kernel / Testing - Extract Layer 1 pure-C11 path planning, validation,
  `:$DATA` canonicalization, and parent-span helpers into
  `sys/core/path_rules.{h,c}` (`DokanCorePlanRelativeName`,
  `DokanCoreValidateCreatePath`, `DokanCoreTrimDefaultDataStream`,
  `DokanCoreParentSpan`): fix handle-relative mount-root alternate data stream
  FCB keys (`\ + :stream -> \:stream` without trailing embedded NUL, #1472),
  prevent `USHORT` truncation on overlong relative create compositions,
  canonicalize trailing `:$DATA`/`::$DATA` FCB keys across create
  and rename completion while preserving explicit stream syntax for user-mode
  callbacks, eliminate trailing-backslash FCB key duplication in
  `DokanComputeCreateLookupKey`, and add `tests/sys_core/` and `driver_test`
  coverage.
- Kernel - Apply `DOKAN_OPTIONS.VolumeSecurityDescriptor` to the named network
  redirector volume device for `DOKAN_OPTION_NETWORK` mounts before publication
  instead of discarding it on the unnamed placeholder disk device (#1401).
- Kernel / Testing - Preserve staged large-write `DRIVER_CONTEXT_EVENT`
  payloads across recoverable `FSCTL_EVENT_WRITE` failures (freeing only on
  transfer success or inline cancel reclaim), reject chained or undersized
  output MDLs in `CopyPendingWriteEvent` and `GetOutputBuffer`, remove the
  Checked-build `ASSERT((Buffer) != NULL)` in `GET_IRP_GENERIC_BUFFER_EX`,
  reject raw unpinned `UserMode` `METHOD_NEITHER` / `UserBuffer` pointers in
  `GetInputBuffer` and `GetOutputBuffer`, and add
  `EventWritePreservesPayloadOnRecoverableFailure` in `driver_test` (#1401).
- Kernel - Fix `DEVICE_OBJECT`, `ERESOURCE`, per-stream context, and log-cache
  teardown leaks and synchronize `Dcb->Vcb` access ahead of retiring
  `DeleteDeviceDelayed`: add `DokanTryReferenceVcbDevice` (routing
  `DokanUnmount`, `DokanCleanupDiskFileObject`, and `DokanQueueDeferredRelease`
  through it, and holding `Dcb->RemoveLock` directly across `IsMounted`), guard
  `DokanDiskUserFsRequest` with `Dcb->RemoveLock` (mapping
  `STATUS_DELETE_PENDING` to `STATUS_NO_SUCH_DEVICE`, pinning and releasing the
  volume device across `FSCTL_EVENT_RELEASE`), defer `badUsageByCaller` unmount
  via a pre-allocated `Dcb->DeferredReleaseWorkItem` work item, serialize and
  reorder `DokanMountVolume` with `FindMountEntryByName` and fail-before-publish
  cleanup (changing `DokanStartFcbGarbageCollector` to return `NTSTATUS`, adding
  a dedicated `Vcb->FcbGarbageCollectorStopEvent`, and resetting
  `Dcb->KillEvent` in `DokanStartCheckThread` without signaling
  `Dcb->ReleaseEvent`; failed mount attempts are terminal `DcbMountFailed`),
  remove the five unbalanced
  `ObReferenceObject` self-pins, drop the `IopMountVolume`-transferred
  `Vcb->TargetDeviceObject` reference on teardown, call
  `FsRtlTeardownPerStreamContexts(&Vcb->VolumeFileHeader)`, delete
  `Dcb->Resource` and clear `VPB_MOUNTED`, set `VPB_REMOVE_PENDING`, and clear
  `Vpb->DeviceObject` under `IoAcquireVpbSpinLock` before `IoDeleteDevice`,
  clean up `VolumeDeviceObject == NULL` entries and failed
  `DokanSetVolumeSecurity` devices, track `VcbLogCacheCount` with atomic
  `Dcb->LogCacheCounted`, check all `ExInitializeResourceLite` and
  `ObReferenceObjectByHandle` calls (returning `NTSTATUS` from `RunAsSystem`),
  delete global `ERESOURCE`s before `IoDeleteDevice`, make `DokanUnload`
  NULL/extension-safe, add `DokanShutdownLogCache`, reorder `DokanFreeIrpEntry`
  so lookaside free precedes `ExReleaseRundownProtection`, pass an explicit
  `PDRIVER_OBJECT` to `SendDirectoryFsctl` (guarding `RequestContext` and
  `DriverObject == NULL`), and fix `_Out_` SAL on `DokanBuildRequestContext`
  (#1524).
- Kernel - Guard `Dcb->MountPoint`, `Dcb->PersistentSymbolicLinkName`, and
  `Dcb->MountPointDetermined` with `Dcb->Resource` (fixing the
  `IOCTL_MOUNTDEV_LINK_CREATED` use-after-free in #1572), replace the broken
  `RtlIsNtDdiVersionAvailable(0x0A000005)` check with `RtlGetVersion`
  (`< 10.0.17134`) so `FixFileNameForReparseMountPoint` is actually disabled on
  Windows 10 1803 and newer, keep the prior `MountPoint` and return
  `STATUS_INSUFFICIENT_RESOURCES` when `IOCTL_MOUNTDEV_LINK_CREATED` allocation
  fails, pass immutable `Dcb->DiskDeviceName` as the debug lock object name in
  `DokanVCBLockRW` / `DokanVCBLockRO`, forward the snapshotted directory mount
  point to Mount Manager created/deleted notifications, and add `driver_test`
  coverage (#1572).
- Library - Guard `EVENT_INFORMATION` length computation against 32-bit
  wraparound via `DokanCoreCalcEventInfoLength`
  (`sys/core/wire_validate.{h,c}`), replace `CreateDispatchCommon` with
  `DokanPrepareDispatchResult` and `DokanCompleteDispatchError` across all
  `dokan/` dispatchers so wrapping lengths reply with
  `STATUS_INVALID_PARAMETER` and non-default allocation failures reply with
  `STATUS_INSUFFICIENT_RESOURCES` (leaving `IoEvent->EventResult` unset only
  when no default-pool reply buffer is available, without dereferencing `NULL`
  or retrying `PopEventResult()`), clamp the security buffer length passed to
  `GetFileSecurity` / `DefaultGetFileSecurity` to the allocated result buffer,
  reset `PoolAllocated = FALSE` on extra-pool fallback so exact-size aligned
  buffers are not returned to a different-size pool bucket, and add regression
  unit tests (#1470).
- Kernel - Require path component boundaries when matching and stripping UNC
  prefixes in `MatchUncQueryPath` (using `RtlEqualUnicodeString`) and
  `DokanStripUncPrefix` (`sys/network.c`, backed by `sys/core/path_rules.{h,c}`
  helpers `DokanCoreEffectiveUncChars`, `DokanCoreHasUncBoundary`,
  `DokanCoreFindUncServerPrefixChars`, and `DokanCoreUncStripLengthChars`),
  reject odd/oversized query-path lengths, prevent shorter share names (such as
  `\server\docs`) from claiming longer sibling shares (`\server\docs-2`) or
  shorter prefixes (`\server\do`), return `STATUS_BAD_NETWORK_PATH` instead of
  `STATUS_BAD_NETWORK_NAME` for sibling servers (`\server-2\docs`), reject
  all-backslash `UNCName` prefixes from wildcard-matching MUP queries, trim
  trailing backslashes consistently across `MatchUncQueryPath`
  (`LengthAccepted`), `DokanStripUncPrefix` (preserving the leading backslash),
  and `DokanAppendNetworkNamePrefix`, and add `sys_core` and `driver_test`
  regression tests (related #1559, thanks @imakris).
- Kernel - Reject `FSCTL_NOTIFY_PATH` when unmounted or given empty, odd-byte,
  or non-rooted paths, guard `DokanNotifyReportChangeForVcb` against empty/odd
  `FileName` `USHORT` underflow, guard `DokanGetVolumeMetrics` against a NULL
  `VCB`, and validate and `ObReferenceObject`-pin the `IRP_MJ_CREATE` access
  token at `PASSIVE_LEVEL` (briefly detaching the entry with its cancel routine
  cleared and re-inserting it in ascending `SerialNumber` order) in
  `DokanGetAccessToken` (#1397, #1401).
- Library - Route the failed post-rename cached-filename warning in
  `dokan/setfile.c` through `DokanDbgPrint` instead of `DbgPrint`.
- Kernel - Fix the `DokanEventWrite` cancel-routine race (`0xC9`/`0x7` under
  Driver Verifier) and reject non-write, duplicate, or MDL-less
  `FSCTL_EVENT_WRITE` requests with `STATUS_INVALID_PARAMETER` (#1403); inline
  `MainResource` inside `DokanFCB` (dropping `g_DokanEResourceLookasideList`);
  pair `FsRtlInitializeFileLock`/`FsRtlUninitializeFileLock` per FCB; initialize
  `Vcb->Resource` and `Vcb->NotifySync` (before publishing `Dcb->Vcb` with
  release semantics after starting the FCB garbage collector) and delete both in
  `DokanDeleteVcb`; drop the redundant `Dcb->Resource` lock around
  immutable `Dcb->IrpTimeout`; guard `CCB` identifier checks during timeout
  cancellation; fix pool, security-descriptor, object-reference, and
  `FreeDcbNames` teardown bugs across create, read, device, event, init, and
  mountmgr paths.
- Installer / Control - Harden `WiXCA` custom actions (replace raw
  allocations/handles with RAII, add deferred install rollback, and request
  reboot on uninstall only when the driver remains loaded or marked for
  deletion), enforce the 64-bit Windows 10 / Server 2016+ OS and
  native-architecture floor in both `Dokan_x64.msi` and `Dokan_ARM64.msi` plus
  `WiXCA/targetver.h`, switch `dokan_wix` service registry probes from
  `ControlSet001` to `CurrentControlSet`, and ensure `dokanctl /r a` always
  removes the network provider even if driver service deletion fails (#1385,
  #1400).
- Kernel / Library - Replace the `KQUEUE` (`KeRemoveQueueEx`) wait path and
  `PullEventRundown` in `FSCTL_EVENT_PROCESS_N_PULL` with a cancel-safe LIFO
  `IO_CSQ` queue (`Dcb->PullIrpCsq`, sharing `NotifyEvent.ListLock`) and an
  earliest-deadline monotonic `KTIMER`/`KDPC` (`KeQueryUnbiasedInterruptTime()`,
  unarmed when only infinite pullers are parked, completing expired finite
  pullers with `STATUS_SUCCESS` and 0 bytes to preserve `100 ms` idle
  worker-pool contraction). Pended pulls now support standard IRP cancellation
  (`CancelIoEx`, `CancelSynchronousIo`, `TerminateProcess`, and `IRP_MJ_CLEANUP`
  handle close with `STATUS_CANCELLED`), drain with
  `STATUS_NO_SUCH_DEVICE` followed by `KeCancelTimer` and `KeFlushQueuedDpcs`
  during `DokanEventRelease` and failed `InsertMountEntry` cleanup, and return
  `STATUS_BUFFER_TOO_SMALL` with 0 bytes (leaving the events queued, after any
  reply is applied) when `OutputBufferLength >= sizeof(EVENT_CONTEXT)` is too
  small for every queued event. In `dokan3.dll`, route
  `FSCTL_EVENT_PROCESS_N_PULL`, `FSCTL_EVENT_WRITE`, arm probes, and
  access-token pulls through per-call stack `OVERLAPPED` with cached
  `DOKAN_IO_BATCH` manual-reset events (or per-call events when no batch is
  supplied, as in arm probes and access-token pulls) and
  `GetOverlappedResult(..., TRUE)` (superseding `KQUEUE` `MaximumCount`
  throttling) (#1381).
- Kernel - Validate `FILE_FS_LABEL_INFORMATION::VolumeLabelLength` against the
  IRP input buffer bounds, `WCHAR` alignment, `MAXIMUM_VOLUME_LABEL_LENGTH`,
  and embedded NUL characters in `DokanDispatchSetVolumeInformation`, free
  `Dcb->VolumeLabel` on DCB teardown, and synchronize custom `VolumeLabel` /
  `FILE_READ_ONLY_VOLUME` updates directly on the IRP output buffer (returning
  `STATUS_BUFFER_OVERFLOW` on label truncation) in
  `DokanCompleteQueryVolumeInformation` (#1381).
- Kernel - Fix `PAGE_FAULT_IN_NONPAGED_AREA` (`0x50`) use-after-free in
  `DokanCompareFcb` when renaming a displaced FCB (`ReplacedByRename == TRUE`)
  and fix NULL dereference on `RtlInsertElementGenericTableAvl` allocation
  failure in `DokanRenameFcb` (#1381).
- Kernel - Fix IRP cancellation, oplock-retry, teardown, reply-bounds, and
  mount-handoff races: defer `IoMarkIrpPending` until after `Irp->Cancel`
  back-out under `ListLock`, defer `IRP_MJ_CREATE` and `IRP_MJ_CLEANUP`
  cancellation cleanup to pre-allocated `PASSIVE_LEVEL` work items guarded by
  `CancelWorkRundown`, execute local `DokanExecuteCleanup` on synchronous
  `DokanDispatchCleanup` registration/OOM failure, pre-allocate oplock-retry
  fallback cancel entries before `FsRtlOplockBreakH`/`FsRtlCheckOplock`,
  synchronize `DokanCreateIrpCancelRoutine` with `ListLock`, pair batched
  `EVENT_INFORMATION` replies per entry (`irpEntry->EventInfo`), free stashed
  large-write `DRIVER_CONTEXT_EVENT` on synchronous registration and oplock
  failures, validate reply sizes with `TryGetEventInfoSize` (restricting
  fixed-size `STATUS_BUFFER_OVERFLOW` replies to `IRP_MJ_QUERY_SECURITY`), hold
  `RemoveLock` across the `DokanEventStart` post-unlock `IoVerifyVolume`/Mount
  Manager handoff and look up by immutable `DeviceName`, and harden
  `MountPointListLock`, fail-closed `SessionId` resolution, and
  `FindMountEntryByName` bounds checks (#1381).
- Kernel - Avoid VMware App Volumes Agent mount-context deadlocks by rejecting
  pre-`IOCTL_EVENT_WAIT` opens of `\snapvol.cfg` with `STATUS_NO_SUCH_FILE`,
  avoid caching or dispatching volume driver logs during unmount or before
  `HasEventWait`, log `DokanLogError` entries at Error severity
  (`DOKANFS_ERROR_MSG`), drop obsolete `_NO_CRT_STDIO_INLINE`, and add
  build-time override macros for log header, prefix, and initial debug mode
  (#1381).
- Kernel - Fix `DokanResourceLockWithDebugInfo` polling interval (10 ms instead
  of 10 us), derive exclusive lock-debug depth from
  `ExIsResourceAcquiredSharedLite` to self-heal across dynamic
  `DOKAN_DEBUG_LOCK` toggles, remove unused `DokanVCBTryLockRW`, and fix the
  `#ifdef DEBUG_` typo in `DriverEntry` to `#if DBG` (#1381).
- Kernel - Fix unlocked `Fcb->FileName` reads during paging-I/O change
  notifications in `DokanCompleteWrite` and `DokanCompleteSetInformation`
  (racing `DokanRenameFcb`), skip `DokanCheckOplock` on paging
  `IRP_MJ_SET_INFORMATION`, and centralize FCB cache flush/purge calls into
  `DokanFlushAndPurgeFcb` (#1381).
- Kernel - Avoid holding `Vcb->Resource` across Cc/Mm flush and purge calls in
  `FlushAllCachedFcb` by pinning matching cached descendant FCBs under a shared
  VCB lock (`RtlEnumerateGenericTableWithoutSplayingAvl` + `DokanTryPinFcb` /
  `DokanUnpinFcb`, dropping the final FCB reference only while holding
  `Vcb->Resource` exclusively), and acquire `Vcb->Resource` RW for
  `FileRenameInformationEx` in `DokanCompleteSetInformation` (#1381).
- Kernel - Use signed index arithmetic in `GetParentDirectoryEndingIndex` and
  return `-1` when `fileName` or `fileName->Buffer` is `NULL` or
  `fileName->Length < sizeof(WCHAR)` so single-character backslash paths skip
  the reverse scan cleanly.
- Library / Mirror - Validate `DOKAN_OPTIONS::SectorSize` and
  `AllocationUnitSize` independently, accept power-of-two allocation units up
  to 32 MiB, and clamp `AllocationUnitSize` to at least `SectorSize` so
  `SectorsPerAllocationUnit` is always at least 1; default `mirror.exe` `/a`
  and `/k` to the backing root volume's cluster and sector geometry (#1458).
- Kernel / Testing - Defer `FILE_ACTION_REMOVED` from `DokanDispatchCleanup` to
  `DokanExecuteCleanup` (`sys/cleanup.c`), emitting it at most once per FCB
  only after a `STATUS_SUCCESS` final-delete `Cleanup` reply latches
  `FinalDeleteCompleted`, `UncleanCount` reaches `0`, and the FCB is still
  attached to `Vcb->FcbTable` (`ReplacedByRename == FALSE`), before publishing
  `Unlinked` and updating `HasOpenOrPendingCreate` (preventing concurrent
  recreates, rename-over-target displacements, or ancestor directory renames
  from ordering ahead of a stale removal report). Final-delete cleanups torn
  down without a `STATUS_SUCCESS` user-mode reply (unmount, allocation or
  pending-IRP registration failure, cancellation, IRP timeout, or non-success
  reply, including a timed-out `Cleanup` whose user-mode callback later finishes
  deleting) no longer emit `FILE_ACTION_REMOVED`. Prune
  `IssueTrackingSuite.FileActionRemovedDeferredUntilDeleteCleanupReturns` from
  `tests/driver_test/baselines/dokan_driver.json` (updating `GAP-37` in
  `tests/driver_test/KNOWN_ISSUES.md`) and add regression tests in
  `IssueTrackingSuite` (related #1451).
- Kernel - Deliver `DOKAN_DELETE_ON_CLOSE` on the last of several concurrent
  `IRP_MJ_CLEANUP` requests: `DokanDispatchCleanup` now counts cleanups in
  flight under the exclusive FCB lock and compares that count with
  `UncleanCount`, which only drops after user mode replies, so overlapping
  cleanups no longer all see another open handle and drop a pending delete. As a
  result, the `Cleanup` that carries `DokanFileInfo->DeletePending` can now
  reach user mode while the `Cleanup` of another handle on the same file is
  still in progress; that `Cleanup` arrives with `DeletePending` FALSE and must
  tolerate the file already being deleted (#1445).
- Kernel - Fix IRP cancellation race condition in `RegisterPendingIrpMain` and `IRQL_NOT_LESS_OR_EQUAL` BSOD in `DokanIrpCancelRoutine` by deferring `DokanExecuteCleanup` until after releasing the spinlock.
- Library - `DokanStart` - Move large `EVENT_START` struct from stack to heap.
- Library - Fix `DOKAN_OPTION_ALLOW_IPC_BATCHING` flag truncation to zero when cast to `BOOLEAN` in `DokanCreateFileSystem` (#1340).
- Library - Do not wait for the `WM_DEVICECHANGE` broadcast when closing an instance or shutting down, preventing 5-10s unmount stalls caused by hung windows (#1342).
- Kernel - Fix CodeQL and static analysis findings: replace untagged `ExFreePool` calls with tagged `DokanFree`, use `%hs` for narrow IOCTL log strings, fix volume label lock/critical region handling and leak on allocation failure, stack-allocate `EVENT_INFORMATION` in `DokanCancelCreateIrp`, and bound `StartsWith` by prefix length.
- Kernel - Fix MSVC/WDK `10.0.28000` compile errors and warnings and define `NT_INLINE_GET_CURRENT_IRQL` on x64 to preserve Windows 10 compatibility without Windows 11-only kernel imports.
- Kernel - Verify `DriverObject` ownership before inspecting a candidate `DCB` during volume mount (#1357).

## [2.3.1.1000] - 2025-09-28

### Changed
- Kernel - `Cleanup` - Run `CheckOplock` sync on completion.
- Choco - Use `Install-ChocolateyInstallPackage` instead of `Install-ChocolateyPackage`.

### Fixed
- Library - `DokanStart` - Remove memory leak on failure.
- Library - `DokanStart` - Move large `EVENT_DRIVER_INFO` struct from stack to heap.
- Installer - Only check for service present during installation

## [2.3.0.1000] - 2025-04-19

### Changed
- Installer - Fail installation if the driver (service) is already present. This is to catch the case when the driver was installed manually or by another installer (third party).
- Memfs - Update `spdlog` to `v1.15.1`.
- Kernel - Add `Fcb::UncleanCount` to track and unsure `IRP_MJ_CLEANUP` is executed. Fixes rare BSOD during `FsRtlNotify`.

### Fixed
- FUSE - Fix a Y2038 bug by replacing `Int32x32To64` with multiplication.
- Library - Fix memory leak in `DispatchWrite` when pool not used.
- Library - Fix memory leak when `SendWriteRequest` IO fails.
- Library - Fix crash when `DispatchDirectoryInformation` is called with unknown `fileInfoClass`.
- Library - Send `STATUS_INVALID_PARAMETER` to driver for unknown events.
- Kernel - Rename - Set the correct `AccessMode` for the provided handle during `ObReferenceObjectByHandle`.
- Kernel - Prevent `FsRtlNotifyFullChangeDirectory` when `Fcb` is pending deletion.
- Kernel/Library - Properly implement the deletion semantic for `DELETE_ON_CLOSE` and `FileDispositionInformation`. See the documentation [here](https://github.com/dokan-dev/dokany/commit/3a46d4eb90e7b12c8d9400365faa6232c282e596) and [here](https://github.com/dokan-dev/dokany/commit/11d73494df76d69b20199fd5ddfc3f750b85ac87) how to behavior changed and [here](https://github.com/dokan-dev/dokany/commit/e08b83c7ab4f1f6efea3a72a6fa0a3f1514385ad) how it was implemented.
- NetworkProvider - Return proper error during `NPCancelConnection` to allow other providers to handle the request.

## [2.2.1.1000] - 2025-01-18

### Changed
- Kernel - Remove `STATUS_OBJECT_NAME_COLLISION` create check for existing item.

### Fixed
- FUSE - Set open flags during `release`.
- Installer - Uninstall - Detect and report service is pending stop (removal) and reboot is required.

## [2.2.0.1000] - 2024-08-18

### Changed
- Installer - Migrate to WiX 5 and Add ARM64 MSI (bundled in the bootstrapper).
- Library - Keep network drive isolated between users when browsing with UNC path (#1235).
- FUSE - Add option `-b` to enable Dokan ipc batching option.

### Fixed
- Library - Fix missing return value on `DokanNetworkProviderUninstall` failure.
- Memfs - Release instance resources on unmount.
- Kernel - Prevent MountEntry node access when concurrently removed.

## [2.1.0.1000] - 2023-12-22

### Added
- Libary - New dismount callbacks were added `DokanRegisterWaitForFileSystemClosed` & `DokanUnregisterWaitForFileSystemClosed`.
- Dokanctl - New parameters: `/i` and `/r` can now use `a` to install the driver and network provider together.

### Changed
- Installer - Due to the migration of the `INF` to primitive drivers that no longer accepts creating services for `system32/drivers`, `dokanctl` is now used to install the driver service and register `EventLog`.
- Kernel - Migrate `INF` to primitive driver and discard service and `EventLog` section.
- Multiple documentation enhancement.
- Memfs - Replace deprecated `lock_guard` by `scoped_lock`.
- Mirror - Use `OVERLAPPED` for offset write and read.
- Library - Improve failure logging `ResetTimeout` `SendReleaseIRP` `OpenRequestorToken`.
- Library - Fix `MatchFiles` not checking the pattern when `FindFilesWithPattern` returned `STATUS_NOT_IMPLEMENTED`.
- Library - Async call `BroadcastSystemMessage` to avoid possible hangs from receiver apps during un/mount.

### Fixed
- Library - Allow directory listing without open handle (v2 regression).
- Library - `FindFiles` - Add `.` and `..` at the front of the results.
- FUSE - Fix bool wrongly used as bitwise operation.
- FUSE - Fix unsafe uncName buffer usage in dokanOptions.
- FUSE - Fix unsafe nullptr mountpoint free.
- Kernel - Fix log BSOD due to incorrect parameter type passed when forward logs are enabled.
- Kernel - Fix IRP cancellation BSOD.
- Kernel - Remove from `PendingIrp` list the IRP already freed or canceled during `DokanEventWrite`.
- Kernel - Fix deadlock due to `CcPurgeCacheSection` closing another `FileObject` for the `FCB` re-entrantly from cleanup.

## [2.0.6.1000] - 2022-10-02

### Changed
- Library - Improve documentation.

### Fixed
- Kernel - Don't notify deletion on `FileDispositionInformation` completion but on `Cleanup`.

## [2.0.5.1000] - 2022-07-04

### Changed
- FUSE - Allow override default max read size by option.
- Kernel - Remove `UNCName` `CaseInSensitive` prefix during Create.
- Library - Allow `FindFilesWithPattern` to return `STATUS_NOT_IMPLEMENTED` (like on v1).

### Fixed
- Kernel - Add `Vcb` null check before marking the volume as having wait events.
- Library - Use Case sensitive option when listing filtering is done by the library.

## [2.0.4.1000] - 2022-04-30

### Changed
- Kernel - Remove possible `UNCName` prefix in `Filename` during `CreateFile`.
- Library - Doc - Recommend `FindFiles` to be implemented.
- Library - Allow `FindFiles` to be optional by using `FindFilesWithPattern` with wildcard.

### Fixed
- Library - Move `UserContext` under `OpenCount` lock to reduce incorrect value used when calling `Close`.
- Kernel - Clear write change flag when FCB is being reused.
- Kernel - Remove unsupported eject media support (deadlock).
- FUSE - Update library name in module definition.

## [2.0.3.2000] - 2022-02-27

### Fixed
- Installer - Regenerate all `GUID` to fix uninstall and conflict with v1.

## [2.0.3.1000] - 2022-02-06

### Added
- Library - Add 16-128k `IoBatch/EventResult` pool for read and write.

### Changed
- MemFS - Replace `std::mutex` by `std::shared_mutex`.
- Library - Detect and use the best number of pulling threads with a minimum of two (unless single thread mode enabled) and a max of 16. Above 16, the io batch is enabled to use the extra threads to execute the possible extra request pulled.
- Library - Expensive `ZeroMemory` on large Read and Write buffers were removed.
- Library - Use absolute path for `NetworkProvider` registration `ProviderPath`.

### Fixed
- Installer - Change driver `GUID` to avoid installer to uninstall v1 files during the installation.
- Library - Fix incorrect lock hold when manipulating IoBatch.
- Library - Add lock to avoid `Unmounted` callback to be called multiple times (each pulling thread).
- MemFS - Fix double instance free on `CTRL+C`.

## [2.0.2.1000] - 2022-02-06

### Fixed
- Library - Fix `DokanResetTimeout` DokanFileInfo usage.
- Library - Correctly set PullEventTimeoutMs value.
- Kernel - Fix notify queue timeout value and timeout detection.
- Memfs - Fix `SetFileAttributes` behavior.
- Library - Fix incorrect lock used for DokanOpenInfo `OpenCount` increments.

### Changed
- Library - Use multiple main pull thread (4 instead of 1) to avoid deadlock during low activity.

## [2.0.1.2000] - 2022-01-28

### Fixed
- Installer - Set new BundleUpgradeCode for v2.
- Kernel - Lock Fcb during setFileInfo notify report change

## [2.0.1.1000] - 2022-01-23

### Added
- Kernel - Use the Rtl API to store DokanFCB in a Adelson-Velsky/Landis(AVL) table

### Fixed
- Kernel - Fix possible `PullEvents` infinite loop.
- Kernel - Fix crash when v2 and v1 are installed.
- Kernel - Make `RemoveSessionDevices` thread safe.
- Library - Fix `OpenRequestToken` crash when called outside `CreateFile`.
- Kernel - Fix subfolder property when using mount manager.

### Changed
- Installer - Allow installation side to side with 1.x.x.
- Library / Kernel - Enforce UNC usage with network drive option.
- Memfs - Update mount point in memfs after mount in case it changes.
- Library - Silence expected failures during unmount and make `DeleteDokanInstance` safer.
- Memfs - Use the new mount async API.
- Kernel - Release `NotifyEvent` memory on unmount.
- Kernel - Use IRP buffer fct for `GetMountPointList`.
- Kernel - Cleanup `SetInformation` completion and remove `DokanCCB::ERESOURCE`.

## [2.0.0.2000] - 2022-01-01

### Fixed
- Library - Missing new 2.0.0 API export.
- Library - Move `DOKAN_FILE_INFO.ProcessingContext` offset in struct to avoid padding issues.

## [2.0.0.1000] - 2021-12-30

See [here](https://github.com/dokan-dev/dokany/wiki/Update-Dokan-1.1.0-application-to-Dokany-2.0.0) how to migrate an existing > 1.1.0 filesystem to 2.0.0.

### Added
- Kernel / Library - Introduce Thread & Memory pool to process and pull events. This is highly based on #307 but without the async logic. The reason is to avoid using the kernel `NotificationLoop` that was dispatching requests to workers (userland thread) sequentially since wake up workers have a high cost of thread context switch.
The previous logic is nice when you want workers to be async (like #307) but as we have threads (and now even a thread poll) dedicated to pull and process events, there is no issue to make them synchronously wait in kernel for new events and directly take them from the pending request list.
The library will start with a single main thread that pulls events by batch and dispatches them to the thread pool but keeps the last one to be executed (or the only one) to be executed on the same thread. Each thread waken will do the same and pull new events at the same time. If none is returned, the thread goes back to sleep and otherwise does the same as the main thread (dispatch and process...etc). Only the main thread waits indefinitely for new events while others wait 100ms in the kernel before returning back to userland.Batching events, thread and memory pool offers a great flexibility of resources especially on heavy load.Thousands of lines of code were changed in the library (thanks again to @Corillian contribution of full rewrite) but the public API hasn't changed much.After running multiple benchmarks against `memfs`, sequential requests are about 10-35% faster but in the real world with the thread pool the perf are way above. @Corillian full rewrite of `FindFiles` actually improved an astonishing +100-250%...crazy.
- Library - `DokanCreateFileSystem` creates a filesystem like `DokanMain` but is async and will directly return when mount happens. `DokanWaitForFileSystemClosed` will wait until the filesystem is unmount and `DokanIsFileSystemRunning` can be used to check if it is still running. `DokanCloseHandle` will trigger an unmount and wait for it to be completed.
- Library - `DokanInit` and `DokanShutdown` are two new API that need to be called before creating filesystems and when dokan is no longer needed. They allocate internal mandatory dokan resources.  
- Kernel / Library - A Volume Security descriptor can now be assigned to `DOKAN_OPTIONS.VolumeSecurityDescriptor` to personalize the volume security permissions.
- Kernel - `FSCTL_EVENT_PROCESS_N_PULL` replace `IOCTL_EVENT_WAIT` and `IOCTL_EVENT_INFO` to process a possible answer and pull new events.
- Kernel - If Mount manager is enabled and the drive letter provided is busy, the drive will try to release the drive letter if it owns it. This can be useful during fast mount & unmount. If the drive letter is still busy after that, Mount manager is asked to assign a new one for us and will be provided to userland through `EVENT_DRIVER_INFO.ActualDriveLetter`.
- Library - `DOKAN_OPERATIONS.Mounted` now has a `MountPoint` param that will return the actual mount point used (see above on why it can be different).
- Library - `DOKAN_FILE_INFO.ProcessingContext` is a new Dokan reserved field currently used to pass information during a `FindFiles`.

### Changed
- Kernel - Major API has moved to version 2. This version is not compatible with dokan version 1.x.x.
- Kernel - Remove legacy Keepalive logic.
- Kernel - Remove legacy IOCTL.
- Kernel - Enable `DOKAN_EVENT_ENABLE_FCB_GC` by default and the interval can be set from userland (currently not public).
- Memfs - Unmount drive when `Ctrl + C` is used.
- Kernel - Move back `DOKAN_CONTROL` to the private kernel header to avoid sharing kernel variables to userland. Instead, `DOKAN_MOUNT_POINT_INFO` was created for this purpose and taken over in the different userland API that was using `DOKAN_CONTROL`.
- Library - `DOKAN_OPTION_*` values were reordered and reassigned.
- Library - `DOKAN_OPTIONS.ThreadCount` was replaced by `DOKAN_OPTIONS.SingleThread` since the library now uses a thread pool that allocats workers depending on workload and the available resources.
- Library - `PFillFindStreamData` now returns `FALSE` if the buffer is full, otherwise `TRUE`. It also requires to pass the `FindStreamContext` argument received during `FindStreams` instead of the previous `DokanFileInfo`.
- Library - `DokanGetMountPointList` and `DokanReleaseMountPointList` use the new `DOKAN_MOUNT_POINT_INFO` instead of the now private `DOKAN_CONTROL`.
- Library - All `DokanNotify*` functions now require the `DOKAN_HANDLE` created by `DokanCreateFileSystem`.
- Memfs - Pass already processed `stream_names` when adding the node.

### Fixed
- Library - `DOKAN_EVENT_DISPATCH_DRIVER_LOGS` is now usable to retrieve Kernel logs even on release build due to the batching events now enabled by default.

## [1.5.1.1000] - 2021-11-26
### Added
- Mirror - Add an option to personalize the volume name.

### Changed
- Installer - Add Debug drivers in cab for submission (Driver signature).
- Dokanctl - Remove non available unmount by id option.

### Fixed
- Memfs - Invalid create disposition log type.
- FUSE - Use `stbuf` in `readdir` callback.
- Kernel - Fix relative rename with Volume device as `RootDirectory` BSOD.
- Kernel - Return a mount failure and cleanup the devices when the driver fails to set the mount point folder reparse point.
- Kernel - Reset top-level IRP when creating / deleting reparse points.
- Kernel - Delete device on `InsertMountEntry` failure.

## [1.5.0.3000] - 2021-05-31
### Changed
- Installer - Add Win7 KB4474419 requirements (replace previous KB3033929).

### Fixed
- Kernel - Fix break exit type no longer having the wanted effect.

## [1.5.0.2000] - 2021-05-26
### Fixed
- Kernel - Incorrect eventLength usage for read/flush/security event after merge 981575c.

## [1.5.0.1000] - 2021-05-25
### Added
- Kernel - Add AllowIpcBatching option. [Looking for help to implement in the library.](https://github.com/dokan-dev/dokany/issues/981)
- Kernel - Allow kernel driver logs to be dispatched to userland.
- Kernel/Library - Add an option to use FSCTL Event type instead of IOCTL with dwDesiredAccess nullified.
- Kernel - Support Simple / Fully Qualified / Relative rename.

### Changed
- Kernel - Remove legacy -1 status value conversion.
- Kernel - Remove unused QueryDeviceRelations.
- Kernel - Convert `DokanLogInfo` to `DDbgPrint` temporarily in `DokanMountVolume` until we have a better logging solution.
- Kernel - Remove unused PNP IRP.
- Kernel/Library - Removing `DOKAN_EVENT_DISABLE_OPLOCKS` flag.
- Kernel - Centralize Irp Completion & Logging (Begin / End) and wrap request information into a `RequestContext`.
- Mirror - Use `GetDiskFreeSpaceEx` to support larger volume space.
- Kernel - Remove legacy mount service IOCTL code.
- FUSE - Return a valid fuse instance during `fuse_get_context`.
- Mirror - Enable long path support by default.
- Kernel - Fill `FILE_NAME_INFORMATION` in Kernel side during `FILE_ALL_INFORMATION`.
- Kernel - Remove unsupported `FileNetworkPhysicalNameInformation` QueryInformation.

### Fixed
- Library - Fix rename with double `\` for drive network shared.
- FUSE - Reuse `fuse_unmount` during `fuse_exit` to trigger `fuse_loop` to exit after Driver unmount the drive.
- Kernel - Fix a very rare race condition that make library fail to detect unmount.
- Kernel - Release CancelRoutine during Create timeout.
- Kernel - Fix invalid buffer size count when `PREPARE_OUTPUT` is used with types ending with a dynamic size field that are later filled with `AppendVarSizeOutputString`.

## [1.4.1.1000] - 2021-01-14
### Added
- Kernel/Library - Added support for `FileIdExtdDirectoryInformation`. Fixes directory listings under WSL2.
- Kernel/Library - Add `DOKAN_OPTION_CASE_SENSITIVE` mount option.
- Library - Add `DOKAN_OPTION_ENABLE_UNMOUNT_NETWORK_DRIVE` to allow unmounting network drive from explorer.
- FUSE - Add removable drive option and use local drive as default type now.

### Changed
- Library - C++ redistributable dependencies is fully removed for this release.
- Installer - Remove no longer needed dependency to KB2999226 (VC Redist).
- Kernel - Change `DOKAN_CONTROL.VolumeDeviceObject` to `ULONG64` for other compiler than MSVC.
- FUSE - Change default filesystem name to NTFS.

### Fixed
- Library - Reduce desired access rights for loop device handle and keepalive handle. Avoid some antivirus incompatibility.
- Library - No longer wait for apps to answer `BroadcastSystemMessage` during mount.
- Library - Return `STATUS_INVALID_PARAMETER` where appropriate. Fixes directory listings under WSL2.
- FUSE - Incorrect convertion for MountPoint using chinese characters.
- MemFS - Fix out of range read when the offset is bigger than the buffer.
- MemFS - Always remove `FILE_ATTRIBUTE_NORMAL` as we set `FILE_ATTRIBUTE_ARCHIVE` before.
- MemFS - Correctly handle current session option

## [1.4.0.1000] - 2020-01-06
### Added
- MemFS - Add a new FS sample project: dokan_memfs. MemFS is a better example to debug and know the dokan driver/library feature supported and NTFS compliant. The FS pass most of WinFSTest and IFSTest. It looks to be stable enough to be included in the installer. It hasn't been test with real usage but it is expected to run without issue. MemFS is written in c++ and is under MIT license.
- Installer - You can now find two installers with binaries built with and without VC redistributable. If no issue is reported, the next release will only have without the VC redistributable.
- Kernel - Support directory path mount with mount manager. 
- Kernel - Add `DokanAllocZero` that Alloc and ZeroMemory buffer size requested sys - Rename `ExAllocatePool` to `DokanAlloc`.
- Kernel - Add Input IRP Buffer Help macro.
- Kernel - Use `GET_IRP` for `Type3InputBuffer` and start using Output buffer function helpers for IRP.
- FUSE - Add mount manager option.

### Changed
- Kernel - Replace `DOKAN_OPTION_OPTIMIZE_SINGLE_NAME_SEARCH` by `DOKAN_OPTION_ENABLE_FCB_GARBAGE_COLLECTION`. The advantage of the GC approach is that it prevents filter drivers from exponentially slowing down procedures like zip file extraction due to repeatedly rebuilding state that they attach to the FCB header.
- Kernel - Multiple code refactoring.
- Kernel - Move and Improve `FixFileNameForReparseMountPoint`.
- Kernel - `FileNetworkPhysicalNameInformation` now return directly the FileName instead of sending the request to userland.
- Kernel - `FileAllocationInformation` - return `STATUS_USER_MAPPED`_FILE when trying to truncate a memory mapped file.
- Kernel - Do not rethrow exception during `EXCEPTION_EXECUTE_HANDLER`.
- Kernel - During EventRelease directly call `FsRtlNotifyCleanupAll` instead of going through all Fcb & Ccb.
- Kernel - Change `DokanPrintNTStatus` with limited number of `NTSTATUS` values print to use `DokanGetNTSTATUSStr`. `DokanGetNTSTATUSStr` use `ntstatus_log.inc` that has all ntstatus from <ntstatus.h>.
- Library - Add support for compiling with GCC.
- Library - Move `DokanRemoveMountPointEx` to internal header as it is not available to the public API.

### Fixed
- FUSE - Read keep local filename instance.
- Installer - Fix incorrect pdb file copied for driver.
- Library - `DokanNetworkProviderInstall` return earlier if a Reg failure happens and not corrupt the registry.
- Kernel - Catch `FsRtlNotifyFullReportChange` `STATUS_ACCESS_VIOLATION` exception.
- Library - Correct newName format when a stream name is renamed. 

## [1.3.1.1000] - 2019-12-16
### Added
- Kernel - Added support for `FileIdExtdBothDirectoryInformation`, which is required when the target is mapped as a volume into docker containers.

### Changed
- Kernel - Single build target Win7 / enable new features according to OS during runtime. Remove supported XP/Vista code.
- Kernel - Only log to event viewer when debug default log is enabled.
- Library - Clarified documentation of dokan file-change notification functions.
- Build - Run Code Analysis on all builds of debug build configurations within Visual Studio, but not by default from msbuild.
- Mirror - Add `GetDiskFreeSpace` UNC as Root support.

### Fixed
- Library - Incorrect call to `legacyKeepAliveThreadIds` `WaitForObject`.
- Kernel - `FileNameInformation` - Only concat `UNCName` / `DiskDeviceName` for network devices.
- FUSE - Infinite loop when using characters from Unicode supplementary planes ('🔈' for example).
- FUSE - Support `WriteFile` with offset `-1`.
- FUSE - `get_file` - Do not use the current file shared mode.

## [1.3.0.1000] - 2019-07-24
### Added
- Mirror - Use `GetDiskFreeSpace` during `MirrorDokanGetDiskFreeSpace`.
- Kernel - Add most important log msg to Event Viewer.
- Kernel - Add `DOKAN_OPTION_DISABLE_OPLOCKS` dokan option.
- Kernel - Add check that `DeviceControl` are performed on a volume handle and not a file.
- Kernel - Add `DOKAN_OPTION_OPTIMIZE_SINGLE_NAME_SEARCH` dokan option to speedup Win7 file name normalization.
- Library - Add functions to notify Dokan Kernel that files in use fs has changed `DokanNotifyCreate / DokanNotifyDelete / DokanNotifyUpdate / DokanNotifyXAttrUpdate / DokanNotifyRename`.
- SetAssemblyVersion - Now update `DOKAN_MAJOR_API_VERSION`.
- Kernel - Write - Check total event length is not longer than what we can allocate.

### Changed
- Use latest WDK & SDK for Windows 10 version 1903 and toolset v142.
- Installer - Update VCRedistVersion to VS 2019 14.21.27702.
- Mirror - Improve ShowUsage.
- Library - `DokanGetMountPointList` now returns his own buffer that need to be released with `DokanReleaseMountPointList`.
- Kernel - Return proper error status for `DFileSystemControl`.
- Kernel - Fix OpLocks / Remove FCB Retry lock.
- Kernel - Use debug mode option to enable lock or/and oplock kernel log.
- Kernel - Rename `DOKAN_KEEPALIVE_TIMEOUT` to `DOKAN_KEEPALIVE_TIMEOUT_DEFAULT`

### Fixed
- Kernel - Fix long rename BSOD with network option enabled.
- Kernel - Fix root rename with 360 antivirus.
- Library - Use `DbgPrintW` instead of `DbgPrint` when printing wide characters.
- Library - Add error check for `_vscprintf` and `vsprintf_s` in `DokanDbgPrint`, and `_vscwprintf` and `vswprintf_s` in `DokanDbgPrintW`.
- Library - Fix `DokanUnmount` possible oob memory.
- Mirror - Fix possible oob memory during long findfiles path.
- Mirror - Fix possible oob memory during long DeleteDirectory path.
- Kernel - Lock global resources during `DokanGetMountPointList` avoid possible BSOD.
- Kernel - Send correct notify change during `FileRenameInformation` when move to a diff folder.
- Kernel - Move all `Io ShareAccess` under fcb RW lock.
- Dokannp - Add leading `\` to `UNCName` during `NPGetConnection`.

## [1.2.2.1000] - 2019-03-08
### Added
- FUSE - Expose allocation unit size and sector size.
- Kernel - Add new `FileDispositionInformationEx` for Windows 10, version 1709

### Changed
- Library - Increase `DOKAN_MAX_THREAD` from 15 to 63 for better performance.
- Kernel - `FileStreamInformation` now return directly `STATUS_NOT_IMPLEMENTED` if `UseAltStream` is disabled.
- Library - Improve `DokanIsNameInExpression` documentation

### Fixed
- Kernel - Wrong `szMountPoint->length` usage in `DokanGlobalEventRelease`
- Kernel - Fix handle KeepAlive calls before device fully started 

## [1.2.1.2000] - 2018-12-21
### Added
- SetAssemblyVersion - Add update dokan version define

### Fixed
- Library - Bump Dokan version to 121

## [1.2.1.1000] - 2018-12-18
### Changed
- Kernel/Library - Replace keepalive ping event by a single keep alive file handle
- Cert - Runs with admin rights and checks Secureboot is enabled

### Fixed
- Kernel - Fix Buffer Overflow by adding mount length path check 

## [1.2.0.1000] - 2018-08-09
### Added
- Build - Add ARM64

### Changed
- Installer - Remove .NET dependency.
- Build - Remove Windows 10 build for ARM
- Library - Allow usage driver letter `A`
- Documentation - Add `FSName` notice for `NTFS` & `FAT`
- Documentation - Add `GetFileSecurity` return `STATUS_NOT_IMPLEMENTED` remark
- Library - Update `DOKAN_VERSION` to 120 and `DOKAN_MINIMUM_COMPATIBLE_VERSION` to 110
- Kernel - Only set FO_FILE_MODIFIED for no paging io during write complete

### Fixed
- Library - Missing session id in `DOKAN_CONTROL` for user space
- NetworkProvider - UNC paths using only for current session show offline for other session.
- Installer - Dokan Network Provider - Move back `dokannp1.dll` to `system32` folder and `SysWow64`
- Mirror - Initialize `userTokenHandle` correctly
- FUSE -  Return correct status when file is open `FILE_OVERWRITE_IF` or `FILE_OPEN_IF` successfully
- Kernel - PageIO Dead lock
- Library - Get correct name (not uppercase) when repase point mount is used

## [1.1.0.2000] - 2018-01-19
### Fixed
- Installer - Fix Wrong redist download link rename
- Installer - Fix vc++ version number displayed
- Installer - Update message download VC link

## [1.1.0.1000] - 2017-11-28
### Added
- Mirror - Add Impersonate Option for Security Enhancement.
- FUSE - Add read-only option
- Installer - Add VCRedistVersion variable / Now display version needed
- Dokanctl - Add usage option /?
- Kernel / Library - Add New FileRenameInformationEx since Windows 10 RS1

### Changed
- FUSE - cross-compile 32-bit Cygwin DLL from 64-bit
- Library - Merge DokanMapStandardToGenericAccess with DokanMapKernelToUserCreateFileFlags
- Move to VS 2017 / v141 / SDK 10.0.16299.0 / Installer Redist 2017

### Fixed
- Kernel - Fix current session unmount not releasing the device properly
- Mirror - Cannot open a read only file for delete 
- Mirror - Fix SetFileAttributes implementation by not updating when FileAttributes is 0x00
- Installer - Wrong new logo size 
- Kernel - Fixes #616 Only lock when not paging io 

## [1.0.5.1000] - 2017-09-19
### Added
- Kernel - Add `FILE_NOTIFY_CHANGE_SECURITY` during SetSecurity

### Changed
- Kernel - Createfile move `DOKAN_DELETE_ON_CLOSE` set flag after create success
- Kernel - Return access denied for paging file open request

### Fixed
- Kernel - CreateFile return `STATUS_DELETE_PENDING` for a request without share delete during a pending delete
- Mirror - `FindClose` is not being called if `GetLastError` returns anything other `ERROR_NO_MORE_FILES`

## [1.0.4.1000] - 2017-08-31
### Added
- Library - Support `FileIdFullDirectoryInformation`
- CI - IFSTest !
- Kernel - Add `FILE_NOTIFY_CHANGE_LAST_WRITE` in cleanup after write
- Kernel - Notify file size changed after a write beyond old size

### Changed
- Mirror -  Query underlying fs for filesystem flags and AND them with mirror default flags.
			Get filesystem name and maximum component length from underlying fs.
			Change default maximum component length from 256 to 255.
- Library - Doc Add context release info in CreateFile
- Build - PS Sign - Add env variables required in comments
- Mirror - Ensure the Security Descriptor length is set in mirror
- Library - `DokanNetworkProviderUninstall` Make a single call of wcsstr
- Library - `DokanNetworkProviderUninstall` if `DOKAN_NP_NAME` is already removed return `TRUE`
- Mirror - Return `STATUS_INVALID_PARAMETER` error when folder is asked to be created with `FILE_ATTRIBUTE_TEMPORARY`
- Mirror - Always set `FILE_SHARE_READ` for directory to avoid sharing violation for `FindFirstFile`
- Library - When looking parent folder if we have the right to remove a file, cleanup `FILE_NON_DIRECTORY_FILE`
- Library - Set proper information for `FILE_OVERWRITE` (`TRUNCATE_EXISTING`) 
- Mirror - Microsoft doc say `TRUNCATE_EXISTING` need GENERIC_WRITE so we add it

### Fixed
- Installer - Exe not signed
- Mirror - add `FILE_NAMED_STREAMS` to FileSystemFlags
- Kernel - Issue #490 #502 #503 #554 #412
- Library - Fix dokanctl UAC execution level
- FUSE - Warning due to `DWORD` printed as %d
- FUSE - Braces warning and remove commented code
- Kernel - BSOD with verifier enabled
- Kernel - BSOD during searching the backslash
- Kernel - Buffer len check `IOCTL_MOUNTDEV_QUERY_SUGGESTED_LINK_NAME`
- Kernel - Fix wrong error return for invalid relative file creation with leading slash
- Mirror - Return proper error when open a directory with `FILE_NON_DIRECTORY_FILE`
- Mirror - Cannot overwrite a hidden or system file if flag not set return `STATUS_ACCESS_DENIED`
- Mirror - Update FileAttributes with previous when `TRUNCATE_EXISTING` file 

## [1.0.3.1000] - 2017-03-24
### Added
- Installer - WiX: Ship PDB-files for `dokanfuse.dll`.
- Add Windows on ARM support.
- FUSE - Add uncname option
- Mirror - Add optional long path max
- Library - Add `DefaultGetFileSecurity` when `GetFileSecurity` is not handled by user mode

### Changed
- Library - Improve some mount error messages.
- FUSE - Return error when file open as directory with `FILE_NON_DIRECTORY_FILE`.
- Kernel - Clean all global disk device data in `CleanupGlobalDiskDevice`
- Kernel - Update mount point if mount manager did not follow our suggestion.

### Fixed
- Installer - Win10 x86 driver not properly signed for x86 anniversary.
- Kernel - Fix deadlock in `DokanDispatchCleanup`.
- Kernel - Do `MmFlushImageSection` if `ImageSectionObject` is set during cleanup.
- Library - Don't send free'd `DOKAN_OPEN_INFO` pointer to the driver.
- Library - Fix printf param for unsigned int.
- Kernel - Add `DokanFreeMdl` for read operation in `DokanCompleteRead`.
- Kernel - Fix crash issue cause by canceling the copy operation.
- FUSE - Replace wrong error type returned
- Library - Change rename fixed buffer to dynamic alloc
- Library - Rename return directly if `MoveFile` is not implemented
- Library - Low buffer handling correction on `QueryDirectory`
- Library - Fix wrong buffer size provided to the kernel in `DokanGetMountPointList`
- Kernel - Fix `dokanGlobal` wrongly zeroed and clean resource in `DokanUnload`
- Kernel - Add missing `IoDeleteDevice` when `IoCreateSymbolicLink` fail
- FUSE - Check for non-empty directories on delete #270.
- Library - Use `NT_SUCCESS` in `CreateFile`

## [1.0.2.1000] - 2017-01-20
### Added
- FUSE - Add libfuse-compatible pkg-config
- Mirror - Add `DOKAN_OPTION_FILELOCK_USER_MODE` option with `/f`

### Changed
- FUSE - Use pkg-config for building mirror
- Kernel - Many improvement allocation stack and heap
- Kernel - Enable `PAGED_CODE` for `DokanCheckShareAccess`
- Mirror - Return empty SACL if mirror doesn't have SeSecurityPrivilege
- Library - Use `DeleteMountPoint` for removing reparse point instead of `DeleteVolumeMountPoint`
- Library - Remove Redundant control flow jump 

### Fixed
- Driver - Less wide locking
- Kernel - Align security descriptor to 4-byte boundary in `DokanDispatchSetSecurity`
- Library - Fix dokan context leak when CreateFile fail 
- Kernel - Fix BSOD. When drive is started using n option and procmon is attached the rename of files in the root folder is not possible
- Kernel - Relative path rename
- Library - Write Set correctly the userland NtStatus

## [1.0.1.1000] - 2016-11-04
### Added
- Library - `DokanMapStandardToGenericAccess` - Convert `IRP_MJ_CREATE` DesiredAccess to generic rights.

### Changed
- Driver - Use atomic operations for FCB and CCB flags instead of locks.
- Update Windows SDK to 10.0.14393
- Library - Call now `DeleteFile` and `DeleteDirectory` with `DeleteOnClose` set at a delete request OR canceled.
- Driver -  Double check that the returned security descriptor is valid before returning success on QuerySecurity.
- Installer - Enable dev tools by default.
- Driver - Return `STATUS_FILE_LOCKED_WITH_ONLY_READERS` during `PreAcquireForSectionSynchronization` when locked only with readers.
- Mirror - Open handle when `GetFileInformation` requested after cleanup.
- Kernel - Remove FCB `Resource` and `MainResource`. Use FCB Header `Resource` instead allocated with LookasideList.

### Fixed
- Driver - `CcPurgeCacheSection` could cause deadlock when FCB was locked in the same time.
- Driver - Deadlock on related FCB.
- FUSE - Race condition in Dokan FUSE.
- Driver - BSOD issue related to filesystem mount on Windows 10 build 14936.
- Driver - Unlock FCB during `FsRtlOplockBreakH` to let other request Lock FCB.
- FUSE - Set correctly Authenticated Users rights (Explorer menu context).
- Mirror - Reject when trying to open a file as a directory.
- Driver - Return correct status for `FSCTL_FILESYSTEM_GET_STATISTICS` - Can now net share on Windows Server 2012 R2

## [1.0.0.5000] - 2016-09-20
### Added
- MAJOR version to binary name
- Resource information to library with full dokan version
- Installer - Move to WiX toolset
- Library - DokanOption to mount the drive on current session only 
- FUSE - Export utils fonctions
- FUSE - `daemon_timeout=<milisec>`, background and network option parameter as options. 
- Library - Notify drive arrival/removal
- Driver - `dokan.inf` to solution - `.cab` file is now build and embedded with installer
- FUSE Cygwin / Msys2 binaries in installer (optional)
- FUSE Cygwin mirror as example
- Driver - log for unknown `IOCTL_STORAGE_QUERY_PROPERTY`
- Mirror - Use control handler function to gracefully close on Ctrl+C
- FUSE - handle `SetAllocationSize`
- Installer - Environement variable to dokan path: `DokanLibrary1` / `DokanLibrary1_LibraryPath_x64` / `DokanLibrary1_LibraryPath_x86`
- Dokan NP - Totally new Dokan network provider
- Driver - Oplock implementation
- Logo Dokan in VSIX
- Library - Parameters on `DokanGetMountPointList` to only retrieve instances with UNC
- Mirror - `MirrorDokanGetDiskFreeSpace` as example
- Driver - Handle `FileFsLabelInformation` (Rename label device name)
- Library - Handle `GetFileSecurity` callbacks for directories.
- Library - Default `QueryVolumeInformation` file system name
- Use WinFSTest as test suits
- Library - Auto add current and parent folder in `FindFiles` request when missing
- Installer - `Install development files` option at installations time
- Installer - NET 4.0 in bundles
- Library - `DokanNtStatusFromWin32` helper
- Library - `FileDispositionInformation` check attribute `FILE_ATTRIBUTE_READONLY`
- Driver - `SL_OPEN_TARGET_DIRECTORY` is now handle directly by the driver
- A website with the [documentation](https://dokan-dev.github.io/dokany-doc/html/).
- Support PagingIO
- FUSE - Use FUSE-compatible dir-hierarchy

### Changed
- Installer - Update redistributable link to VS Update 2
- Installer - Add `dokan.dll` to install folder
- Installer - Move `dokanfuse.dll` to install folder
- Installer - Destination folder have now the dokan version in the name
- Sign binary and installer with SHA1 & SHA2 
- Library - Call FindFiles if FindFilesWithPattern returns `STATUS_NOT_IMPLEMENTED`
- Library - Disable network device when mount point folder is specified. 
- Dokanctl - Register `dokannp dll` from Dokan Library install instead of sys32.
- FUSE - use `_WIN32` in FUSE wrapper instead of `WIN32` define
- Driver - `WriteFile` directly return `STATUS_SUCCESS` when there is nothing to write
- Library - When a delete fail, we now request parent folder if we can delete child
- Library - `DokanRemoveMountPointEx` has now a Safe option (force during remove if safe)
- Dokanctl - No longer need admin permission for listing mount point, show usage and print version
- Mirror - Update show usage
- Driver - Use LookasideLists for DokanCCB and DokanFCB
- FUSE - Improve and fix debug logs
- FUSE - Add cmake-install target
- FUSE - Make utils.h usable under C

### Fixed
- Driver - Support hibernation mode 
- Driver- BSOD during unmounts -> Restore `DokanStopCheckThread`
- Mirror - Use `NTFS` as default file system name 
- Driver - Application using `SocketConnection` in dokan device 
- Library - `QueryServiceStatus` return value check
- FUSE - Fix directory deleting if opendir is not hooked
- Driver - Start failure on Win7 x86
- Mirror - Fix all issues reported by WinFSTest
- Driver - BSOD: network drive fileObject has no Vpb
- Library - Null-terminate string in unmount
- Library - Capitalization of `windows.h` include & `CMakeLists` file name
- FUSE - mount that was calling destroy ops
- Driver - `DokanGetFCB` was not case sensitive
- FUSE - Force getattr since Windows use readdir information compared to libfuse behavior
- FUSE - Call statfs with the root directory /
- FUSE - Wrong opt default value
- Driver - Save `DOKAN_DELETE_ON_CLOSE` in CCB and restore CCB flag during cleanup
- Mirror - Replace main return -1 by `EXIT_FAILURE`
- Mirror - Low and high param inversions for Un/LockFile
- Installer - Correctly check KB3033929 is installed on Win7
- Driver - Notify correctly when a file is removed with `FILE_FLAG_DELETE_ON_CLOSE`

### Removed
- Dokanctl - unused /f option during unmount
- Library - `SetLastError(ERROR_ALREADY_EXISTS);` in CreateFile logic by directly return `STATUS_OBJECT_NAME_COLLISION`

## [0.8.0] - 2015-12-10
### Added
- Installer - Embed VC++ redistributable in DokanInstall_X.X.X_redist.exe
- Alternative Streams enumeration support #48
- `IOCTL_DISK_GET_DRIVE_GEOMETRY_EX` and `IOCTL_STORAGE_GET_MEDIA_TYPES_EX` disk device `IOCTL` https://github.com/dokan-dev/dokany/commit/08b09a3910dbac0e902a81ad9e9ae1a06d4a6d90
- The timeout per device has been implemented. The DokanOptions has a new property Timeout (Milliseconds) #55 
- Installer - include PDB files
- Coverity
- FUSE - readonly flag https://github.com/dokan-dev/dokany/pull/90
- Write protect device option https://github.com/dokan-dev/dokany/pull/105
- Mounted DokanOperation is now called when device is mounted
- Library - Logs in DispatchQueryInformation and DokanPrintNTStatus

### Changed
- Installer - Move dokan include and lib files
- Driver - Central error handling #56
- Library - Return type Dokan API to NTSTATUS #65
- Installer - Move install-pdb to the main installer as an option
- Move to WDK 10 & Visual Studio 2015
- Move to clang-format code style LLVM
- `CreateFile` is moved to CreateFileW https://github.com/dokan-dev/dokany/pull/91
- Library - `CreateDirectory` & `OpenDirectory` have been merged with CreateFileW
- FUSE - Use struct stat from cygwin as struct `FUSE_STAT` for better compatibility https://github.com/dokan-dev/dokany/pull/88
- Dokanctl - Driver path is now resolved from %SystemRoot% https://github.com/dokan-dev/dokany/pull/104
- FUSE - Library is now a dynamic library (was static)
- Dokanctl - update showusage
- Library - Unmount has been renamed as Unmounted and are now called when device is unmounted #117
- Mirror - Ensure to have `SE_SECURITY_NAME` privilege and fix `GetFileSecurity` 
- FUSE - get_disk_free_space() return error changed #114

### Fixed
- Library - Use _malloca() for debug strings to avoid buffer overflows https://github.com/dokan-dev/dokany/pull/84
- Driver - `CreateFile` with empty FileName
- Driver - BSOD in security #55 
- Prevent thread termination if not enough resources #55
- Mirror - cannot delete empty directory #54
- Installer - Clean the register after uninstall
- Installer - Remove the driver after reboot
- Installer - Move dokan include and lib files  1f94c875bc90c339b1f7bb2e57dcbac514e0a6bc
- Library - `DokanMain` Deadlock with Network device #81 
- Library -  `DokanUnmount `failing to unmount a drive https://github.com/dokan-dev/dokany/pull/79
- Driver - Remove potential memory leak in `DokanCreateDiskDevice` on allocation failure https://github.com/dokan-dev/dokany/pull/108
- Miror - Wrong success when `CreateFile` was called to open directory for delete
- Library - `CreateFile` now correctly set last-error code to `ERROR_ALREADY_EXISTS` when open success with `CREATE_ALWAYS` and `OPEN_ALWAYS` (see mirror)

### Removed
- Library - Keep Alive option - Enabled as default
- Driver - Deadcode in `IRP_MJ_SHUTDOWN`


## [0.7.4] - 2015-08-21
### Added
- Fuse include to installer #37 

### Changed
- Doc updated #41 & Fix grammar #38 

### Fixed
- #26
- MoveFileEx #39

## [0.7.2] - 2015-05-12
### Added
- AppVeyor CI build

### Changed
- Code style standardization

### Fixed
- `DokanUnmount` driver letter name (#14)
- Bad Pool BSOD on DokanGetFCB function (#11 / https://code.google.com/p/dokan/issues/detail?id=229)
- DbgPrint message on `CreateDisposition` function (#13)

## [0.7.1] - 2015-02-04
### Fixed
- Dokan.lib exported functions name
- Missing `KeEnterCriticalRegion` function call in sys/fileinfo.c

### Removed
- Japan readme


## [0.7.0] - 2015-01-30
### Added
- Extended drive letters usage range from D - Z to B - Z (https://github.com/BenjaminKim/dokanx/pull/13)

### Changed
- Moved to WDK8.1 with Visual Studio 2013 support
- Improved DotNet wrapper with nullable datetime

### Fixed
- Fixed dokan_mirror offset processing on large files (https://github.com/BenjaminKim/dokanx/pull/18)
- Build warnings
- Dokan installer

### Removed
- PAGED_CODE declarations

## [0.6.0] - 2014-12-10
Latest Dokan version from Hiroki Asakawa.
 [http://dokan-dev.net/en]( http://web.archive.org/web/20150419082954/http://dokan-dev.net/en/)


[Unreleased]: https://github.com/dokan-dev/dokany/compare/v2.3.1.1000...HEAD
[2.3.1.1000]: https://github.com/dokan-dev/dokany/compare/v2.3.0.1000...v2.3.1.1000
[2.3.0.1000]: https://github.com/dokan-dev/dokany/compare/v2.2.1.1000...v2.3.0.1000
[2.2.1.1000]: https://github.com/dokan-dev/dokany/compare/v2.2.0.1000...v2.2.1.1000
[2.2.0.1000]: https://github.com/dokan-dev/dokany/compare/v2.1.0.1000...v2.2.0.1000
[2.1.0.1000]: https://github.com/dokan-dev/dokany/compare/v2.0.6.1000...v2.1.0.1000
[2.0.6.1000]: https://github.com/dokan-dev/dokany/compare/v2.0.5.1000...v2.0.6.1000
[2.0.5.1000]: https://github.com/dokan-dev/dokany/compare/v2.0.4.1000...v2.0.5.1000
[2.0.4.1000]: https://github.com/dokan-dev/dokany/compare/v2.0.3.2000...v2.0.4.1000
[2.0.3.2000]: https://github.com/dokan-dev/dokany/compare/v2.0.3.1000...v2.0.3.2000
[2.0.3.1000]: https://github.com/dokan-dev/dokany/compare/v2.0.2.1000...v2.0.3.1000
[2.0.2.1000]: https://github.com/dokan-dev/dokany/compare/v2.0.1.2000...v2.0.2.1000
[2.0.1.2000]: https://github.com/dokan-dev/dokany/compare/v2.0.1.1000...v2.0.1.2000
[2.0.1.1000]: https://github.com/dokan-dev/dokany/compare/v2.0.0.2000...v2.0.1.1000
[2.0.0.2000]: https://github.com/dokan-dev/dokany/compare/v2.0.0.1000...v2.0.0.2000
[2.0.0.1000]: https://github.com/dokan-dev/dokany/compare/v1.5.1.1000...v2.0.0.1000
[1.5.1.1000]: https://github.com/dokan-dev/dokany/compare/v1.5.0.3000...v1.5.1.1000
[1.5.0.3000]: https://github.com/dokan-dev/dokany/compare/v1.5.0.2000...v1.5.0.3000
[1.5.0.2000]: https://github.com/dokan-dev/dokany/compare/v1.5.0.1000...v1.5.0.2000
[1.5.0.1000]: https://github.com/dokan-dev/dokany/compare/v1.4.1.1000...v1.5.0.1000
[1.4.1.1000]: https://github.com/dokan-dev/dokany/compare/v1.4.0.1000...v1.4.1.1000
[1.4.0.1000]: https://github.com/dokan-dev/dokany/compare/v1.3.1.1000...v1.4.0.1000
[1.3.1.1000]: https://github.com/dokan-dev/dokany/compare/v1.3.0.1000...v1.3.1.1000
[1.3.0.1000]: https://github.com/dokan-dev/dokany/compare/v1.2.2.1000...v1.3.0.1000
[1.2.2.1000]: https://github.com/dokan-dev/dokany/compare/v1.2.1.2000...v1.2.2.1000
[1.2.1.2000]: https://github.com/dokan-dev/dokany/compare/v1.2.1.1000...v1.2.1.2000
[1.2.1.1000]: https://github.com/dokan-dev/dokany/compare/v1.2.0.1000...v1.2.1.1000
[1.2.0.1000]: https://github.com/dokan-dev/dokany/compare/v1.1.0.2000...v1.2.0.1000
[1.1.0.2000]: https://github.com/dokan-dev/dokany/compare/v1.1.0...v1.1.0.2000
[1.1.0.1000]: https://github.com/dokan-dev/dokany/compare/v1.0.5...v1.1.0
[1.0.5.1000]: https://github.com/dokan-dev/dokany/compare/v1.0.4...v1.0.5
[1.0.4.1000]: https://github.com/dokan-dev/dokany/compare/v1.0.3...v1.0.4
[1.0.3.1000]: https://github.com/dokan-dev/dokany/compare/v1.0.2...v1.0.3
[1.0.2.1000]: https://github.com/dokan-dev/dokany/compare/v1.0.1...v1.0.2
[1.0.1.1000]: https://github.com/dokan-dev/dokany/compare/v1.0.0...v1.0.1
[1.0.0.5000]: https://github.com/dokan-dev/dokany/compare/v0.8.0...v1.0.0
[0.8.0]: https://github.com/dokan-dev/dokany/compare/v0.7.4...v0.8.0
[0.7.4]: https://github.com/dokan-dev/dokany/compare/0.7.2...v0.7.4
[0.7.2]: https://github.com/dokan-dev/dokany/compare/0.7.1...0.7.2
[0.7.1]: https://github.com/dokan-dev/dokany/compare/0.7.0...0.7.1
[0.7.0]: https://github.com/dokan-dev/dokany/compare/0.6.0...0.7.0
[0.6.0]: https://github.com/dokan-dev/dokany/tree/0.6.0
