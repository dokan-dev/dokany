# Dokan Mirror Sample (`dokan_mirror`)

`mirror.exe` is the reference C user-mode filesystem sample for Dokan. It
mounts an existing local folder, drive root, or UNC share at a drive letter,
NTFS directory mount point, or network UNC share by forwarding Windows
filesystem requests to the backing NTFS volume through native NT APIs.

It is structured as a practical learning reference for engineers building custom
Dokan filesystems (databases, cloud object stores, encrypted vaults, or
archives) as well as passthrough mirrors.

## Architecture: Dokan Contracts vs. Storage Backend

The sample is split into two acyclic layers so you can tell at a glance what
every Dokan filesystem must implement versus what is specific to mirroring NTFS:

### 1. Dokan Entry Point & Callback Contracts (Study & Adapt)

| File | Responsibility |
| :--- | :--- |
| `mirror.h` / `mirror.c` | `wmain`, CLI option parsing, `DOKAN_OPTIONS` setup, `CtrlHandler` unmount hook, process privilege setup (`SE_SECURITY_NAME`, `SE_MANAGE_VOLUME_NAME`, and `SE_IMPERSONATE_NAME` under `/p`), diagnostic logging, and `DokanInit` / `DokanMain` / `DokanShutdown`. |
| `mirror_operations.h` / `mirror_operations.c` | All `DOKAN_OPERATIONS` callbacks, `MirrorInitOperations`, and backend lifecycle hooks (`MirrorInitBackend` / `MirrorShutdownBackend`). Every callback documents the Windows / Dokan contract it satisfies. |

If you are building a non-NTFS backend (such as a cloud store or database),
start with `mirror.c` and `mirror_operations.c` and replace the storage calls
with your own backend.

### 2. NTFS Backend Plumbing (Replace for Non-NTFS Backends)

| File | Responsibility |
| :--- | :--- |
| `mirror_io.h` / `mirror_io.c` | `MIRROR_HANDLE_CONTEXT`, startup-opened backing root handle for `/p` `MoveFile` (`MirrorInitIo` / `MirrorShutdownIo`), `SRWLOCK` handle lifetime synchronization, async-safe directory query wrapper (`MirrorQueryDirectoryFile`), async-safe `OVERLAPPED` I/O completion, caller-impersonated transient handle opens, `NoBuffering` bounce buffers, and read-only directory emptiness probing. |
| `mirror_security.h` / `mirror_security.c` | Scoped fail-closed caller impersonation (`MIRROR_IMPERSONATION`), `OBJECT_ATTRIBUTES` flags (`OBJ_IGNORE_IMPERSONATED_DEVICEMAP`), verbatim NT opens with `SecurityIdentification` QoS, `FileIdInformation` / `FileAccessInformation` queries, and scoped `SE_BACKUP_NAME` reads for execute-only `SEC_IMAGE` paging. |
| `mirror_path.h` / `mirror_path.c` | `/r` root canonicalization (`\??\...` / `\??\UNC\...`), stack-first `MIRROR_NT_PATH` (`UNICODE_STRING`) builder with heap fallback up to 32,766 UTF-16 code units, `MIRROR_NAME_BUFFER` counted-name scratch buffer, ADS `:stream` suffix splitting, and volume-root resolution. |
| `mirror_nt.h` | Standalone `[MS-FSCC]` / WDK wire structs (`C_ASSERT`-checked for 32-bit and 64-bit), `ntdll.lib` prototypes (plus `MirrorNtQueryInformationFile` / `MirrorNtSetInformationFile`), and `#ifndef`-guarded WDK constants so the sample builds with only `<dokan/dokan.h>` + `<winternl.h>`. |

Include hierarchy (strictly acyclic):

```text
<dokan/dokan.h>
  ├── mirror.h
  ├── mirror_operations.h
  └── mirror_nt.h (<winternl.h> + [MS-FSCC]/WDK wire structs)
        ├── mirror_path.h
        ├── mirror_security.h  (mirror_security.c -> mirror.h, mirror_path.h)
        └── mirror_io.h        (includes mirror_security.h; mirror_io.c -> mirror.h)

mirror.c            -> mirror.h, mirror_operations.h, mirror_path.h
mirror_operations.c -> mirror_operations.h, mirror.h, mirror_io.h, mirror_path.h
```

## Core Windows & Dokan Contracts Demonstrated

- **`Create` → `Cleanup` → `Close` Handle Lifetime & `PagingIo`:**
  `Cleanup` (`IRP_MJ_CLEANUP`) runs when the last user handle closes and must
  release backing share locks immediately (`NtClose(ctx->Handle)` under
  exclusive `SRWLOCK`). However, `DokanFileInfo->Context` must stay allocated
  until `CloseFile` (`IRP_MJ_CLOSE`), because the Windows Memory Manager can
  still issue `PagingIo` reads/writes after `Cleanup`. All active callbacks
  borrow `ctx->Handle` under a shared `SRWLOCK` and release it before opening
  any transient fallback handle.
- **Create Dispositions, `DOKAN_CREATE_RESULT`, & `FILE_DELETE_ON_CLOSE`:**
  `MirrorCreateFile` returns `STATUS_SUCCESS` on every successful open or create
  and populates `DOKAN_CREATE_RESULT.Information` with
  `DOKAN_CREATE_RESULT_HAS_INFORMATION` (`FILE_OPENED`, `FILE_CREATED`,
  `FILE_OVERWRITTEN`, or `FILE_SUPERSEDED`), `GrantedAccess` with
  `DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS` on `MAXIMUM_ALLOWED` opens (queried
  via `FileAccessInformation`, failing closed if the query fails), and raw
  non-negative `EndOfFile` / `AllocationSize` with
  `DOKAN_CREATE_RESULT_HAS_SIZES` for non-directory opens. Positive
  `Params->AllocationSize` values are forwarded to `NtCreateFile` (negative
  values fail `STATUS_INVALID_PARAMETER`). When
  `DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED` is set, `FILE_OPEN_IF` and
  `FILE_OVERWRITE_IF` downgrade to `FILE_OPEN` and `FILE_OVERWRITE` (mapping
  `STATUS_OBJECT_NAME_NOT_FOUND` to `Params->SdAssignStatus`), and
  `FILE_SUPERSEDE` probes existence first under the opener's token so existing
  targets still succeed with `FILE_SUPERSEDED` while missing targets fail with
  `Params->SdAssignStatus` (best-effort deleting a file created across a
  concurrent unlink race). `MirrorCreateFile` rejects
  `FILE_DELETE_ON_CLOSE` on the mount root (`L"\\"`, including root directory
  `$INDEX_ALLOCATION` aliases) upfront, pre-allocates `MIRROR_HANDLE_CONTEXT`
  so OOM cannot close an opened handle (and best-effort clears
  `FILE_DELETE_ON_CLOSE` or deletes a newly created file if the
  `MAXIMUM_ALLOWED` `FileAccessInformation` query fails), and forwards
  `FILE_DELETE_ON_CLOSE` directly to backing NTFS `NtCreateFile` so NTFS
  enforces read-only, overwrite, supersede, and zero-orphan creation rules
  atomically and executes delete-on-close when `MirrorCleanup` closes
  `ctx->Handle`. `MirrorSetFileDisposition` forwards
  `FILE_DISPOSITION_ON_CLOSE` (without falling back to legacy
  `FileDispositionInformation`) so clearing `FILE_DELETE_ON_CLOSE` via
  `FileDispositionInformationEx` cancels it on the backing NTFS handle as well.
  When `MirrorCleanup` (or the no-prior-`Cleanup` fallback in `MirrorCloseFile`)
  observes `DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED` with `DeletePending == FALSE`
  and `DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE` clear on a handle opened
  with `FILE_DELETE_ON_CLOSE`, it makes a best-effort
  `MirrorSetDispositionOnHandle(handle, FILE_DISPOSITION_ON_CLOSE)` call before
  `NtClose` to clear only that handle's delete-on-close state while preserving
  any delete-pending state set by another handle (and leaving it armed when
  `DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE` is set, matching `dokan3.sys`'s
  report-only `FO_FILE_OPEN_CANCELLED` handling). Clearing the latch does not
  roll back creation of a newly created object (such as an orphaned
  `FILE_CREATE` or `FILE_OPEN_IF` create), leaving it in place like an orphaned
  create without `FILE_DELETE_ON_CLOSE`. **Windows Server 2016
  limitation:** `FILE_DISPOSITION_ON_CLOSE` requires Windows 10 1809 / Windows
  Server 2019 or later, so on Windows Server 2016 backing NTFS an
  already-opened `FILE_DELETE_ON_CLOSE` handle still deletes the file on
  `NtClose`. On delete-relevant cleanups (`DeletePending != 0` or
  `DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE`, skipping `CHILD_PROBE`),
  `MirrorCleanup` probes the backing path after `NtClose` (verifying
  `ctx->FileIdentity` when the object still opens) to report
  `DOKAN_MUTATION_RESULT.Outcome` (`REMOVED`, `ACCEPTED_PENDING`, `DECLINED`
  such as a non-empty directory, or `UNKNOWN` when identity/access cannot be
  confirmed or a final delete sees `STATUS_DELETE_PENDING` from another
  still-open backing handle); normal closes skip the probe.
- **`FILE_NO_INTERMEDIATE_BUFFERING` & Paging EOF Clamping:**
  Because Dokan IPC buffers may not satisfy backing volume address alignment,
  `MirrorReadFile` and `MirrorWriteFile` allocate an aligned bounce buffer only
  when `NoBuffering` is active and the buffer address is unaligned—always
  passing the caller's exact `BufferLength` so unaligned lengths still fail
  with `STATUS_INVALID_PARAMETER`. Paging writes clamp to current `EndOfFile`
  and fall back to a transient buffered handle if clamping yields a
  non-sector-aligned length.
- **Independent `AllocationSize` (`DOKAN_ALLOCATION_SIZE_ZERO`) & Volume
  Geometry:**
  When `/a` (`AllocationUnitSize`) or `/k` (`SectorSize`) is omitted, `mirror.c`
  queries the backing root volume's cluster and sector sizes via
  `GetDiskFreeSpaceW` (falling back to Dokan's defaults if querying fails or
  returns a value outside Dokan's accepted power-of-two bounds) so
  `FileFsSizeInformation` and `FileFsFullSizeInformation` match the
  backing filesystem's allocation granularity. `GetFileInformation`,
  `FindFiles`, and `FindStreams` report NTFS's real `AllocationSize`, encoding
  `AllocationSize == 0` with `EndOfFile > 0` (resident or sparse files) as
  `DOKAN_ALLOCATION_SIZE_ZERO` so `dokan3.dll` does not auto-align `EndOfFile`.
  By contrast, `MirrorWriteFile` (via `DOKAN_WRITE_RESULT`) and
  `MirrorSetAllocationSize` (via `DOKAN_MUTATION_RESULT_HAS_SIZES`) report raw
  non-negative `EndOfFile` and `AllocationSize` (never
  `DOKAN_ALLOCATION_SIZE_ZERO`), falling back to a `FileIdInformation`-verified
  transient attribute handle only when direct `FileStandardInformation` returns
  `STATUS_ACCESS_DENIED`. For mandatory append
  `DOKAN_WRITE_RESULT_HAS_END_OFFSET`, `MirrorCreateFile` requests
  `SYNCHRONIZE` with `FILE_SYNCHRONOUS_IO_NONALERT` on writable non-directory
  backing handles (retrying without `SYNCHRONIZE` on `STATUS_ACCESS_DENIED` if
  the backing DACL denies it), and `MirrorWriteFile` pairs synchronous
  non-paging appends with `FilePositionInformation` under exclusive
  `HandleLock`. On a `SYNCHRONIZE`-denied async handle, `MirrorWriteFile` falls
  back to post-write `FileStandardInformation.EndOfFile` (clamping to
  `BytesWritten` if a concurrent truncation shrank EOF below the committed
  write, since async handles do not advance `CurrentByteOffset`; if a concurrent
  append interleaved, that fallback offset is best-effort, and if post-write
  queries themselves fail, `MirrorWriteFile` returns the query error after the
  backing write has already completed). `MirrorWriteFile` sets
  `GROWTH_KNOWN | EOF_EXTENDED` on appends and on positional writes extending
  past the sampled pre-write EOF (leaving `GROWTH_KNOWN` clear otherwise so a
  concurrent truncate-and-regrow falls back to `dokan3.sys`'s cached `FileSize`
  comparison instead of suppressing `FILE_NOTIFY_CHANGE_SIZE`).
- **Directory Enumeration (`FindFiles`):**
  With `FindFilesWithPattern = NULL`, `MirrorFindFiles` enumerates every entry
  in one call (skipping `.` and `..` on `L"\\"` and its `$INDEX_ALLOCATION`
  aliases) and stops immediately, returning `FillFindData`'s `NTSTATUS`, if
  `FillFindData` returns anything other than `STATUS_SUCCESS` (such as
  `STATUS_BUFFER_OVERFLOW` or an `NT_ERROR` status).
- **Mount-Root Delete Protection:**
  `SetFileDisposition` on `L"\\"` (and its `$INDEX_ALLOCATION` aliases) never
  marks the backing root directory delete-pending; it probes emptiness
  read-only via a dedicated transient handle (`FileNamesInformation`) so active
  caller enumeration cursors are never reset, returning
  `STATUS_DIRECTORY_NOT_EMPTY` or `STATUS_CANNOT_DELETE`.
- **Alternate Data Streams (`:stream`):**
  `MirrorBuildNtPath` tracks whether the canonicalized `/r` root is a backing
  volume/share root (`X:\`, `\\?\Volume{GUID}\`,
  `\\?\GLOBALROOT\Device\<device>\`, `\\server\share`) or a backing
  subdirectory so mount-root streams (`\:ads`, `\::$INDEX_ALLOCATION`,
  `\:$I30:$INDEX_ALLOCATION`, or root-relative `:ads`) omit the `\` before `:`
  on subdirectory-backed mounts (`\??\C:\data:ads`) while preserving it on
  volume/share roots (`\??\C:\:ads`), matching NTFS path grammar. `FindStreams`
  returns `STATUS_SUCCESS` with zero entries for directories without named
  streams, and stops to return `FillFindStreamData`'s `NTSTATUS` whenever it
  returns anything other than `STATUS_SUCCESS` (such as `STATUS_BUFFER_OVERFLOW`
  when the output buffer is full, or an `NT_ERROR` status). `MoveFile` detects
  same-base-file stream renames and passes only the `:stream` suffix to NTFS
  `FileRenameInformationEx` (or legacy `FileRenameInformation` fallback).
- **Extended Rename Flags (`FileRenameInformationEx`):**
  `mirror.c` opts into `DOKAN_OPTION_POSIX_UNLINK_RENAME`, and `MirrorMoveFile`
  issues `FileRenameInformationEx` (class 65) with an explicit
  forwarded mask (`FILE_RENAME_REPLACE_IF_EXISTS`,
  `FILE_RENAME_POSIX_SEMANTICS`,
  `FILE_RENAME_SUPPRESS_PIN_STATE_INHERITANCE`,
  `FILE_RENAME_SUPPRESS_STORAGE_RESERVE_INHERITANCE`, and
  `FILE_RENAME_IGNORE_READONLY_ATTRIBUTE`). It falls back to legacy
  `FileRenameInformation` (class 10) only when no extended flags are set, so
  backing filesystems without POSIX rename (such as FAT32 and exFAT) reject
  `FILE_RENAME_POSIX_SEMANTICS` instead of silently dropping it.
  `MirrorGetVolumeInformation` keeps `FILE_SUPPORTS_POSIX_UNLINK_RENAME` off
  until `FILE_DISPOSITION_POSIX_SEMANTICS` is also supported. Because
  `mirror.c` enables `SE_MANAGE_VOLUME_NAME` on the process token for
  `FileValidDataLengthInformation`, storage-reserve resize flags (`0x1B0`) are
  forwarded only under `/p` (where both `ctx->Handle` and the rename call run
  under `ctx->OpenerToken`) and rejected with `STATUS_NOT_SUPPORTED` otherwise.
- **User-Mode Byte-Range Locking (`/f`):**
  When `DOKAN_OPTION_FILELOCK_USER_MODE` is enabled, `MirrorLockFile` and
  `MirrorUnlockFile` forward directly to `NtLockFile` and `NtUnlockFile` so
  full unsigned 64-bit `ByteOffset`/`Length` ranges (including `>= 2^63`), the
  NT lock `Key`, and `DOKAN_LOCK_EXCLUSIVE` (shared vs. exclusive) are
  preserved; `DOKAN_LOCK_FAIL_IMMEDIATELY` is accepted and unknown `LockFlags`
  bits return `STATUS_INVALID_PARAMETER`. Because Dokan 3.0.0 callbacks are
  synchronous without cancel notifications (`#1386`), `MirrorLockHandle` always
  passes `FailImmediately = TRUE` on all worker configurations (even when
  `DOKAN_LOCK_FAIL_IMMEDIATELY` is clear), returning `STATUS_LOCK_NOT_GRANTED`
  on contention instead of blocking. Waiting inside `NtLockFile` under shared
  `ctx->HandleLock` would otherwise risk phantom backing locks after caller
  cancellation or `DOKAN_OPTIONS.Timeout` (late replies have no rollback),
  `MirrorCleanup` deadlocks or unmount hangs on exclusive `ctx->HandleLock`,
  same-handle `NtUnlockFile` deadlocks behind the kernel synchronous
  `FILE_OBJECT` lock on synchronous backing handles (including Win32
  `FILE_FLAG_OVERLAPPED` opens with `SYNCHRONIZE` or write access), and
  pull-thread exhaustion. Blocking `/f` waits in `dokan_mirror` are deferred to
  `#1386`. In 3.0.0, `ReadFile`/`WriteFile` do not yet receive
  the caller's lock `Key` (`#1571`) and issue Win32 I/O with implicit key `0`,
  and `IRP_MN_UNLOCK_ALL` / `IRP_MN_UNLOCK_ALL_BY_KEY` return
  `STATUS_NOT_IMPLEMENTED`.
- **Security Descriptor Sizing (`GetFileSecurity`):**
  `NtQuerySecurityObject`'s `STATUS_BUFFER_TOO_SMALL` is mapped to
  `STATUS_BUFFER_OVERFLOW` with `*LengthNeeded` populated so Dokan forwards the
  required buffer size to the caller.
- **Fail-Closed Caller Impersonation (`/p`):**
  Because `DokanOpenRequestorToken` is valid only during `IRP_MJ_CREATE`,
  `MirrorCreateFile` captures the effective-only requestor token snapshot in
  `ctx->OpenerToken` (kept immutable until `MirrorCloseFile`), the backing
  `VolumeSerialNumber` + 128-bit `FileId` (`FileIdInformation`, class 59), and
  real NTFS-granted rights (`FileAccessInformation`, class 8, used to classify
  `ctx->ExecuteOnly`). Without `SeImpersonatePrivilege`, opens from other users,
  other logon or terminal sessions, or higher-privilege callers receive
  `SecurityIdentification` tokens and fail closed with `STATUS_ACCESS_DENIED`.
  `MirrorCreateFile`, `MirrorSetFileSecurity`, `MirrorMoveFile`,
  `MirrorGetFileInformation` (`FileStatInformation.EffectiveAccess`, setting
  `DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS` so literal `0` is preserved), and all
  transient opens wrap backing operations in scoped `MirrorBeginImpersonation` /
  `MirrorEndImpersonation`, failing closed with `STATUS_ACCESS_DENIED` on any
  token error and terminating the process if both `SetThreadToken(NULL, NULL)`
  and `RevertToSelf` fail:
  - *Device-map isolation & QoS:* Creates and transient opens under `/p` set
    `OBJ_IGNORE_IMPERSONATED_DEVICEMAP` so `\??\<root>` always resolves in the
    global/process device map. Under `/p`, `MirrorInitBackend` opens and caches
    a backing root directory handle before `DokanInit` (failing startup if the
    backing root cannot be opened) and `MoveFile` supplies it in
    `FILE_RENAME_INFORMATION.RootDirectory` with a root-relative target path so
    neither opens nor renames depend on a caller's per-LUID DosDevices map. The
    cached handle pins the startup backing root directory object for the mount
    lifetime (if the backing root or a root junction is recreated or retargeted
    while mounted, renames keep resolving against the startup directory object
    until remounted). Process-token opens cap QoS to `SecurityIdentification`.
  - *`PagingIo` & `SE_BACKUP_NAME` scoping:* Transient paging reads, writes, and
    EOF clamps open strictly under `ctx->OpenerToken` (never the elevated mirror
    process token under `/p`), with writes and EOF clamps verifying recorded
    `FileIdInformation` (`STATUS_FILE_DELETED` on mismatch to block stale dirty
    writes onto rename-replaced targets). Scoped `SE_BACKUP_NAME` reads are
    strictly limited to execute-only `SEC_IMAGE` paging reads denied on the
    plain open and require an exact `FileIdInformation` match after reverting
    the thread token (backends without class 59 cannot use backup reads).
    Because `PagingIo` under `/p` impersonates the opener of the `FILE_OBJECT`
    owning the section's control area, cross-principal mapped writes where a
    read-only opener created the section first and post-open DACL revocation of
    the opener's rights will fail to flush after cleanup.
  - *Handle-opener identity & `GetFileSecurity`:* `SetFileSecurity`, `MoveFile`,
    and `GetFileInformation` impersonate the handle opener (`ctx->OpenerToken`).
    When `GetFileInformation` runs on a live handle opened without
    `FILE_READ_ATTRIBUTES`, it attempts a caller-impersonated transient
    attribute open (`MirrorOpenAttrHandleInScope`) first to preserve full
    metadata and `/p` DACL enforcement; if that path-based reopen cannot be
    positively matched by `FileIdInformation` (missing or mismatched after POSIX
    rename displacement), fails with `STATUS_DELETE_PENDING`,
    `STATUS_OBJECT_NAME_NOT_FOUND`, `STATUS_OBJECT_PATH_NOT_FOUND`, or
    `STATUS_NOT_A_DIRECTORY`, or fails with `STATUS_ACCESS_DENIED` while the
    live handle is already unlinked or delete-pending, it falls back to
    zero-access queries (`FileStandardInformation` + `FileInternalInformation`)
    directly on the live handle so zero-access information classes continue to
    succeed without relaxing DACLs on live unreplaced files.
    `GetFileSecurity` fallbacks remain caller-impersonated (requesting only the
    `READ_CONTROL` / `ACCESS_SYSTEM_SECURITY` bits needed by
    `SecurityInformation`), preventing unprivileged DACL bypass while trading
    off kernel `ObGetObjectSecurity` SACL reads when the opener lacks
    `SeSecurityPrivilege`.
- **Verbatim NT Paths (`\??\...` / `\??\UNC\...`):**
  Bypassing Win32 path normalization preserves extended paths beyond
  `MAX_PATH`, 255-character components and stream names, trailing dots/spaces,
  and literal filenames matching legacy DOS device names (`NUL`, `CON`, `AUX`).

## Building & Running

Build `dokan_mirror.vcxproj` as part of `dokan.sln` (Win32, x64, or ARM64), or
standalone from an installed Dokan SDK (`sample\mirror\dokan_mirror.vcxproj`):

```powershell
# In-repository build
msbuild dokan.sln /p:Configuration=Release /p:Platform=x64

# Standalone SDK build (from sample\mirror\)
msbuild dokan_mirror.vcxproj /p:Configuration=Release /p:Platform=x64
```

Mount a directory on a drive letter, an empty NTFS directory, or a UNC share:

```powershell
# Mount C:\data as drive M:\
mirror.exe /r C:\data /l M:

# Mount C:\data on an empty NTFS folder with Mount Manager registration
mirror.exe /r C:\data /l C:\mount\dokan /o

# Mount C:\data as a network drive with UNC name \\myfs\dokan and stderr debug logs
mirror.exe /r C:\data /l M: /n \myfs\dokan /d /s
```

Press `Ctrl+C` in the console or run `dokanctl /u M:` to unmount.
