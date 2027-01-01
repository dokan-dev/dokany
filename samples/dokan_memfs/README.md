# Dokan In-Memory Sample (`dokan_memfs`)

`memfs.exe` is the reference C++17 user-mode filesystem sample for Dokan. It
mounts a volatile, in-memory NTFS-like volume at a drive letter, NTFS directory
mount point, or network UNC share without relying on any backing disk volume.

Unlike `dokan_mirror` (which forwards calls to a backing NTFS folder),
`dokan_memfs` implements its own directory tree, per-stream byte buffers,
NTFS `$UpCase` lookup, share-access enforcement, and handle lifecycle directly
in memory. It is structured as a practical reference for engineers building
synthetic Dokan filesystems (databases, cloud object stores, encrypted vaults,
or archives).

## Architecture: Dokan Entry Point vs. In-Memory Store

The sample is split into two strictly acyclic layers so you can distinguish
Dokan integration plumbing from the in-memory storage engine:

### 1. Dokan Entry Point & Callback Contracts (Study & Adapt)

<!-- markdownlint-disable MD013 -->

| File | Responsibility |
| :--- | :--- |
| `main.cpp` | `wmain`, CLI option parsing into `memfs_config` (`/l`, `/b`, `/m`, `/n`, `/c`, `/t`, `/d`, `/i`, `/x`, `/e`), synchronized `Ctrl+C` unmount hook, and deterministic stack RAII `DokanInit` / `DokanShutdown` lifetime. |
| `memfs.h` / `memfs.cpp` | `memfs_config` value options and `memfs` mount owner: builds stack-local `DOKAN_OPTIONS` and `DOKAN_OPERATIONS` (deep-copied by `DokanCreateFileSystem`), keeps `fs_filenodes` alive until `DokanCloseHandle`, synchronizes active mount-point tracking, and invokes `DokanCreateFileSystem` / `DokanWaitForFileSystemClosed` / `DokanRemoveMountPoint`. |
| `memfs_operations.h` / `memfs_operations.cpp` | Thin `DOKAN_OPERATIONS` adapter dispatching every callback via `DOKAN_FILE_INFO::Context` (`open_handle*`) with zero direct storage locking. |

<!-- markdownlint-enable MD013 -->

### 2. In-Memory Store & NTFS Semantics (Replace for Custom Backends)

<!-- markdownlint-disable MD013 -->

| File | Responsibility |
| :--- | :--- |
| `memfs_helper.h` / `memfs_helper.cpp` | Strict NT path and stream parser (`::$DATA`, `:name:$DATA`, `::$INDEX_ALLOCATION`, `:$I30:$INDEX_ALLOCATION`, internal NTFS attribute rejection), component validation (`<= 255` UTF-16 code units), and 1:1 `$UpCase` folding via dynamically resolved `ntdll!RtlUpcaseUnicodeChar` (no `ntdll.lib` dependency). |
| `memfs_security.h` / `memfs_security.cpp` | Move-only `scoped_handle`, impersonation-token handle helper (`DuplicateHandle` for `TokenImpersonation`, `DuplicateTokenEx` for `TokenPrimary`), privilege checks, `security_descriptor` backed by `CreatePrivateObjectSecurityEx` / `GetPrivateObjectSecurity` / `SetPrivateObjectSecurityEx` / `DestroyPrivateObjectSecurity`, `AccessCheck` evaluation, owner-assignability validation, and root descriptor initialization. |
| `filenode.h` / `filenode.cpp` | Unified `filenode` (MFT-level metadata, four independent timestamps including `ChangeTime`, persistent security descriptor, flat `children` map, streams map), `file_stream` (per-stream byte vector, independent `AllocationSize`, monotonic `ValidDataLength`, `share_access_table`), shared attribute normalization helpers, and `open_handle` handle context (retaining `opener_token` snapshot, `granted_access`, backup-intent flag, and per-handle timestamp freeze mask). |
| `filenodes.h` / `filenodes.cpp` | `fs_filenodes` directory tree topology: flat `children` map keyed by `$UpCase(name)` on default case-insensitive mounts or exact `name` on `/b` case-sensitive mounts, `FILE_TRAVERSE` ancestor checking, startup registry policy readers, bounded metadata tunneling cache under `tree_mutex_`, tree-lock-free fast-path cleanup, disposition flags, and directory/stream enumeration snapshots. |
| `filenodes_create.cpp` | `fs_filenodes::open_or_create` path resolution, `AccessCheck` and privilege enforcement, child security descriptor inheritance, create/open disposition and read-only enforcement, share-access acquisition, and new file/directory/ADS creation. |
| `filenodes_move.cpp` | `fs_filenodes::move`: `DELETE` / `FILE_ADD_*` / `FILE_DELETE_CHILD` access enforcement plus node rename and stream rename state machines (see [Rename Semantics](#rename-semantics-movefile)). |

<!-- markdownlint-enable MD013 -->

Include hierarchy (strictly acyclic):

```text
<dokan/dokan.h>
  |-- memfs_operations.h  (depends ONLY on <dokan/dokan.h>)
  |-- memfs_helper.h
  |-- memfs_security.h
  +-- filenode.h          (includes memfs_helper.h, memfs_security.h)
        +-- filenodes.h   (includes filenode.h, memfs_helper.h)
              +-- memfs.h (includes filenodes.h)

filenodes.cpp        -> filenodes.h, memfs_security.h
filenodes_create.cpp -> filenodes.h
filenodes_move.cpp   -> filenodes.h
memfs.cpp            -> memfs.h, memfs_operations.h
memfs_operations.cpp -> memfs_operations.h, memfs.h, filenodes.h, filenode.h, memfs_helper.h, memfs_security.h
main.cpp             -> memfs.h
```

## Concurrency & Lock Hierarchy

All mutations and queries obey a single strict global lock order to prevent
deadlocks and lock inversions:

```text
1. fs_filenodes::tree_mutex_   (topology, children maps, tunnel cache)
2. filenode::node_mutex        (file attributes, timestamps, security, streams map)
3. file_stream::stream_mutex   (stream bytes, AllocationSize, VDL, share table)
```

Callers never acquire an earlier lock while holding a later lock and never lock
any mutex recursively. Post-create read/write/size/metadata callbacks and
ordinary non-delete cleanups operate directly on the pinned `open_handle`
(`node` and `stream` `std::shared_ptr`s) without touching `tree_mutex_`.

## Core Windows & Dokan Contracts Demonstrated

- **`Create` -> `Cleanup` -> `Close` Handle Lifetime & `PagingIo`:**
  `memfs_createfile` pins the target `filenode` and `file_stream` inside an
  `open_handle` stored in `DOKAN_FILE_INFO::Context`. `memfs_cleanup`
  (`IRP_MJ_CLEANUP`) releases share reservations, unlinks delete-pending
  objects when the last user handle closes, and reports the deletion disposition
  in `DOKAN_MUTATION_RESULT.Outcome` (`DOKAN_CLEANUP_OUTCOME_REMOVED`,
  `DOKAN_CLEANUP_OUTCOME_DECLINED` for a non-empty directory or root,
  `DOKAN_CLEANUP_OUTCOME_ACCEPTED_PENDING` for a non-final
  `DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE` cleanup, or
  `DOKAN_CLEANUP_OUTCOME_UNKNOWN` when a concurrent sibling cleanup or open
  alternate stream still defers unlinking), while keeping `Context` alive until
  `memfs_closefile` (`IRP_MJ_CLOSE`). Post-cleanup `PagingIo` reads and writes
  (such as active memory-mapped views after rename replacement) therefore keep
  accessing the original unlinked `file_stream`, and `PagingIo` writes clamp to
  current `EndOfFile` without extending the stream. When
  `DOKAN_FILE_INFO_FLAG_OPEN_CANCELLED` is set with `DeletePending == FALSE` and
  `DOKAN_FILE_INFO_FLAG_HANDLE_DELETE_ON_CLOSE` clear, `memfs_cleanup` (and the
  `memfs_closefile` fallback) clears only that handle's latched
  `FILE_DELETE_ON_CLOSE` flag while preserving any delete-pending state set by
  another handle; it does not roll back creation of a newly created object (such
  as an orphaned `FILE_CREATE` or `FILE_OPEN_IF` create), leaving it in place
  like an orphaned create without `FILE_DELETE_ON_CLOSE`.
- **Create Dispositions, `DOKAN_CREATE_RESULT`, & `SdAssignStatus`:**
  `memfs_createfile` returns `STATUS_SUCCESS` on every successful open or create
  and populates `DOKAN_CREATE_RESULT.Information` with
  `DOKAN_CREATE_RESULT_HAS_INFORMATION` (`FILE_OPENED`, `FILE_CREATED`,
  `FILE_OVERWRITTEN`, or `FILE_SUPERSEDED`), `GrantedAccess` with
  `DOKAN_CREATE_RESULT_HAS_GRANTED_ACCESS` on `MAXIMUM_ALLOWED` opens (stripping
  `FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_DELETE_CHILD` on existing
  `FILE_ATTRIBUTE_READONLY` files, including `FILE_SUPERSEDE`, and passing
  resolved `granted_access` into share-mode checks), and raw non-negative
  `EndOfFile` / `AllocationSize` with `DOKAN_CREATE_RESULT_HAS_SIZES` for
  non-directory opens. Initial `Params->AllocationSize` is rounded up to
  `AllocationUnitSize` on new files, new named streams, overwrites, and
  supersedes (negative values fail `STATUS_INVALID_PARAMETER`; directories and
  existing `FILE_OPEN` / `FILE_OPEN_IF` opens ignore it). When
  `DOKAN_CREATE_PARAM_SD_ASSIGN_FAILED` is set, existing objects (including
  `FILE_SUPERSEDE`) still open and retain their existing security descriptor,
  while creating a new file, directory, or named stream fails with
  `Params->SdAssignStatus` without inserting an orphan. Access and share-mode
  validation synthesizes `DELETE` for `FILE_SUPERSEDE` and `FILE_WRITE_DATA` for
  `FILE_OVERWRITE*` without recording transient synthesized rights in the share
  table per `[MS-FSA]` 2.1.5.1.2.1-2.1.5.1.2.2; as a result, `FILE_OVERWRITE*`
  always fails `STATUS_ACCESS_DENIED` on `FILE_ATTRIBUTE_READONLY` files,
  whereas `FILE_SUPERSEDE` succeeds unless data-write access or
  `FILE_DELETE_ON_CLOSE` is also requested.
- **NTFS `$UpCase` Lookup & Case Sensitivity (`/b` & `SL_CASE_SENSITIVE`):**
  Default mounts perform case-preserving, case-insensitive lookup using 1:1
  UTF-16 folding via dynamically resolved `RtlUpcaseUnicodeChar` (matching the
  OS `$UpCase` table without linking `ntdll.lib`). Requests with
  `DokanFileInfo->CaseSensitive` (`SL_CASE_SENSITIVE`) or mounts started with
  `/b` (`DOKAN_OPTION_CASE_SENSITIVE`) enforce exact-case matching on path
  components, while stream names remain NTFS `$UpCase` case-insensitive.
- **Alternate Data Streams (`:stream:$DATA`):**
  Regular files always own a default `::$DATA` stream alongside any named
  `:name:$DATA` streams on the same `filenode`; directories own only named
  streams plus an internal share-tracking stream that is excluded from
  `FindStreams`. `FindStreams` returns `STATUS_SUCCESS` with zero entries for
  directories without named streams, and base-file moves preserve all alternate
  streams.
- **Independent `AllocationSize`, `EndOfFile`, and `ValidDataLength`:**
  Each `file_stream` tracks `AllocationSize` and monotonic `ValidDataLength`
  (`0 <= VDL <= EOF`) independently of `data.size()`. Closing the final open
  handle on a data stream trims any excess `AllocationSize` (from create-time
  `Params->AllocationSize` or `SetAllocationSize`) back to
  `AllocationUnitSize`-aligned `EndOfFile` per `[MS-FSA]` 2.1.5.5 without
  shrinking `data` or modifying timestamps. `GetFileInformation`,
  `FindFiles`, and `FindStreams` encode `AllocationSize == 0` with
  `EndOfFile > 0` as `DOKAN_ALLOCATION_SIZE_ZERO` so `dokan3.dll` does not
  auto-align `EndOfFile`. By contrast, `memfs_writefile` (via
  `DOKAN_WRITE_RESULT` on non-empty non-paging writes, including
  `DOKAN_WRITE_RESULT_HAS_END_OFFSET`, `DOKAN_WRITE_RESULT_HAS_SIZES`,
  `DOKAN_WRITE_RESULT_GROWTH_KNOWN`, and `DOKAN_WRITE_RESULT_EOF_EXTENDED`) and
  `memfs_setallocationsize` (via `DOKAN_MUTATION_RESULT_HAS_SIZES`) report raw
  non-negative `EndOfFile` and `AllocationSize` captured atomically under
  `stream_mutex` (never `DOKAN_ALLOCATION_SIZE_ZERO`).
- **Directory Enumeration (`FindFiles`) & Persistent Security (`FILE_PERSISTENT_ACLS`):**
  With `FindFilesWithPattern = nullptr`, `memfs_findfiles` snapshots `.`, `..`
  (on non-root directories), and all children in one pass and stops with
  `FillFindData`'s `NTSTATUS` if it returns anything other than
  `STATUS_SUCCESS`.
  `memfs_getvolumeinformation` advertises `FILE_PERSISTENT_ACLS`, every
  `filenode` owns a persistent self-relative security descriptor shared across
  all of its alternate data streams, `memfs_getfilesecurity` queries it
  directly via `GetPrivateObjectSecurity` (returning `STATUS_BUFFER_OVERFLOW`
  with `*LengthNeeded` when the buffer is too small), and
  `memfs_getfileinformation` populates `DOKAN_FILE_INFORMATION::EffectiveAccess`
  via `AccessCheck(..., MAXIMUM_ALLOWED, ...)` with
  `DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS` set (preserving literal `0`).
- **Public SDK Header Surface:**
  The sample sources compile strictly against the public `<dokan/dokan.h>`
  header, standard Win32/C++17 headers, and `spdlog`, without internal headers
  (`dokan/fileinfo.h`, `sys/public.h`), `<winternl.h>`, or `ntdll.lib`.

## Rename Semantics (`MoveFile`)

`fs_filenodes::move` follows the legacy and POSIX rename rules of `[MS-FSA]`
2.1.5.15.12 and `[MS-FSCC]` 2.4.43. A target with stream syntax (`:new`,
`::$DATA`, or a full path
such as `\dir\file:new`, which is how `dokan3.sys` expands stream-only targets)
renames a stream of the open file; any other target moves the whole `filenode`,
keeping its `FileIndex` and alternate streams. Path lookups honor `/b` and the
`SL_CASE_SENSITIVE` flag of the open: `DokanFileInfo->CaseSensitive` is only
populated during `ZwCreateFile`, so `open_handle` captures it at open time.
`FILE_RENAME_IGNORE_READONLY_ATTRIBUTE` allows replacing a read-only target
when paired with `FILE_RENAME_REPLACE_IF_EXISTS` and the opener holds
`FILE_WRITE_ATTRIBUTES` on the target (or `SeRestorePrivilege` with backup
intent). `memfs::start` opts into `DOKAN_OPTION_POSIX_UNLINK_RENAME`, so
`FILE_RENAME_POSIX_SEMANTICS` paired with
`FILE_RENAME_REPLACE_IF_EXISTS` allows replacing an open regular file (by a
file) or an open or closed empty directory (by a directory) when every active
non-metadata open across its streams grants `FILE_SHARE_DELETE`; the displaced
`filenode` is marked `unlinked` (reporting `NumberOfLinks == 0`, rejecting
`SetFileDisposition` with `STATUS_FILE_DELETED`, and staying readable/writable
until its last handle closes). `FILE_SUPPORTS_POSIX_UNLINK_RENAME` stays off
until `FILE_DISPOSITION_POSIX_SEMANTICS` is also supported. Pin-state (`0x04`)
and storage-reserve (`0x08`, `0x1B0`) flags are treated as no-ops because
`memfs` has neither pin-state inheritance nor storage reserves. Path and stream
syntax errors
(`STATUS_OBJECT_NAME_INVALID`, or
`STATUS_ACCESS_DENIED` for internal NTFS attribute types) are rejected first;
the remaining checks apply in table order. Note that `dokan3.sys` also rejects
any directory rename with an open descendant handle or admitted in-flight create
(`STATUS_ACCESS_DENIED`) before dispatching to `memfs`, ahead of the table
below (including exact same-name directory renames).

Node renames:

<!-- markdownlint-disable MD013 -->

| Condition | NTSTATUS | Rationale |
| :--- | :--- | :--- |
| The handle is open on a named stream | `STATUS_INVALID_PARAMETER` | A named-stream open can only rename streams. |
| The source is delete-pending or unlinked, or the target is the volume root | `STATUS_ACCESS_DENIED` | |
| A parent directory of the target does not exist | `STATUS_OBJECT_PATH_NOT_FOUND` | |
| A directory is renamed into itself | `STATUS_INVALID_PARAMETER` | `[MS-FSA]` 2.1.5.15.12. |
| A directory is moved beneath one of its descendants | `STATUS_ACCESS_DENIED` | Keeps the tree acyclic. Through Dokan the target parent is an open descendant, which is how NTFS arrives at the same status. |
| A case-sensitive open targets a name that differs from an existing sibling only in case (case-insensitive mount) | `STATUS_OBJECT_NAME_COLLISION` | The `$UpCase`-keyed children map can hold only one of the two names. |
| The target parent directory is delete-pending (or lacks `FILE_ADD_*` for a moving entry) | `STATUS_DELETE_PENDING` / `STATUS_ACCESS_DENIED` | Prevents moving an entry into a directory queued for deletion or without add permission (see [Security Descriptors, ACL Inheritance & `AccessCheck`](#security-descriptors-acl-inheritance--accesscheck)). |
| The target is the source itself | `STATUS_SUCCESS` | Same name: no-op, even without `FILE_RENAME_REPLACE_IF_EXISTS`. Case-only change: the stored name is updated in place, unless the source is a directory with open descendants (`STATUS_ACCESS_DENIED`). |
| The source is a directory with open descendants | `STATUS_ACCESS_DENIED` | Opens of the directory itself are allowed. |
| The target exists and `FILE_RENAME_REPLACE_IF_EXISTS` is clear | `STATUS_OBJECT_NAME_COLLISION` | |
| Non-POSIX: the target is a directory, open, delete-pending, or read-only without `FILE_RENAME_IGNORE_READONLY_ATTRIBUTE` | `STATUS_ACCESS_DENIED` | Only a closed regular file can be replaced, by a file or a directory. |
| POSIX: file/directory type mismatch between source and target | `STATUS_FILE_IS_A_DIRECTORY` / `STATUS_NOT_A_DIRECTORY` | A file cannot replace a directory, and a directory cannot replace a file. |
| POSIX: any non-metadata open on the target (including named streams) lacks `FILE_SHARE_DELETE` | `STATUS_SHARING_VIOLATION` | Pure metadata-only opens (such as `FILE_READ_ATTRIBUTES` with share `0`) do not block replacement. |
| POSIX: the target directory is non-empty | `STATUS_DIRECTORY_NOT_EMPTY` | Only an empty directory can be replaced by a directory. |
| POSIX: the target is read-only and `FILE_RENAME_IGNORE_READONLY_ATTRIBUTE` is clear | `STATUS_ACCESS_DENIED` | Checked before `delete_pending` in `memfs` (through `dokan3.sys`, a live delete-pending target is rejected pre-dispatch with `STATUS_DELETE_PENDING`). |
| POSIX: the target node is legacy delete-pending | `STATUS_DELETE_PENDING` | A delete-pending named stream does not block replacing the base file. |
| Caller lacks `DELETE` (and parent `FILE_DELETE_CHILD`), or lacks `FILE_WRITE_ATTRIBUTES` on a read-only target | `STATUS_ACCESS_DENIED` | Bypassed by `SeRestorePrivilege` with backup intent. |

<!-- markdownlint-enable MD013 -->

Stream renames:

<!-- markdownlint-disable MD013 -->

| Condition | NTSTATUS | Rationale |
| :--- | :--- | :--- |
| The handle is open on a directory itself, or the target is `::$DATA` on a directory or an `$INDEX_ALLOCATION` stream | `STATUS_INVALID_PARAMETER` | A directory has no unnamed data stream (`[MS-FSA]` 2.1.5.15.12.1). |
| A full target path names another file or no file | `STATUS_INVALID_PARAMETER` | A stream rename stays within its file. |
| The file is unlinked, or the file or source stream is delete-pending | `STATUS_ACCESS_DENIED` | |
| The target is the source stream, in any case | `STATUS_SUCCESS` | No-op that keeps the stored stream name. |
| The target exists and `FILE_RENAME_REPLACE_IF_EXISTS` is clear | `STATUS_OBJECT_NAME_COLLISION` | |
| The target stream is open, delete-pending, or not empty | `STATUS_INVALID_PARAMETER` | Only a closed, empty stream can be replaced, including with `FILE_RENAME_POSIX_SEMANTICS`. |

<!-- markdownlint-enable MD013 -->

A stream rename moves the `file_stream` object itself to its new key in
`filenode::streams`, just as `[MS-FSA]` 2.1.5.15.12.1 (Algorithm for Performing
Stream Rename) updates `Open.Stream` to the renamed stream. Every open of the
stream, with its share reservations, delete disposition, and memory-mapped
views, therefore follows the rename. Renaming `::$DATA` to a named stream leaves
a new empty `::$DATA` stream behind, and renaming a named stream onto an empty
`::$DATA` stream makes it the file's unnamed stream.

## Timestamps, Per-Handle Freeze & Metadata Tunneling

Each `filenode` stores four independent 64-bit 100-nanosecond UTC timestamps
(`CreationTime`, `LastAccessTime`, `LastWriteTime`, `ChangeTime`), reported in
both `DOKAN_FILE_INFORMATION` (`GetFileInformation`) and `DOKAN_FIND_DATA`
(`FindFiles`). Each `open_handle` tracks an independent per-handle freeze mask
(`frozen_times_mask`), and `fs_filenodes` reads host policy values once at mount
startup from `HKLM\SYSTEM\CurrentControlSet\Control\FileSystem`
(`NtfsDisableLastAccessUpdate`, `MaximumTunnelEntryAgeInSeconds`, and
`MaximumTunnelEntries`). If `NtfsDisableLastAccessUpdate` is absent or
unreadable, last-access updates default to disabled; otherwise bit 0 set
disables updates across both legacy (`0`/`1`) and Windows 10 1803+
(`0x80000000`..`0x80000003`) encodings.

`SetFileBasicInformation` timestamp sentinels (`[MS-FSA]` 2.1.5.15.2):

| Value | Timestamp Effect | Handle Freeze Bit | Notes |
| :--- | :--- | :--- | :--- |
| `< -2` | Rejected (`STATUS_INVALID_PARAMETER`) | Unchanged | Pre-validated atomically before mutating attributes or timestamps (alongside `FILE_ATTRIBUTE_TEMPORARY` on directories). |
| `0` | Unchanged | Unchanged | `FileAttributes == 0` likewise leaves attributes unchanged. |
| `-1` | Unchanged | Set (frozen) | Suppresses automatic updates for that field on this handle only. |
| `-2` | Unchanged | Cleared (unfrozen) | Resumes automatic updates on this handle without immediately advancing the timestamp. |
| `> 0` | Stored verbatim (100ns) | Set (frozen) | Applies uniformly to all four fields, including `ChangeTime`. |

When `FileAttributes != 0` or any non-`ChangeTime` field is `> 0`, and
`ChangeTime <= 0` with `ChangeTime` unfrozen after processing all sentinels,
`ChangeTime` advances to the current time (sentinel-only `-1`/`-2` or all-zero
calls do not advance `ChangeTime`).

Automatic timestamp and `FILE_ATTRIBUTE_ARCHIVE` updates (`[MS-FSA]` 2.1.4.17;
freeze bits never suppress `FILE_ATTRIBUTE_ARCHIVE`; directories never auto-set
`ARCHIVE`; setting `ARCHIVE` on a regular file clears `FILE_ATTRIBUTE_NORMAL`;
"policy-gated `LastAccessTime`" updates only when `NtfsDisableLastAccessUpdate`
is present with bit 0 clear):

| Operation | Node Timestamps | Parent Directory | `FILE_ATTRIBUTE_ARCHIVE` |
| :--- | :--- | :--- | :--- |
| `WriteFile` (non-`PagingIo`, `> 0` bytes, default or named ADS) | `LastWriteTime`, `ChangeTime`, policy-gated `LastAccessTime` (if unfrozen) | Unchanged | Set on regular files |
| `SetEndOfFile` / `SetAllocationSize` (non-`PagingIo`, size/alloc changed) | `LastWriteTime`, `ChangeTime`, policy-gated `LastAccessTime` (if unfrozen) | Unchanged | Set on regular files |
| Overwrite / supersede (`FILE_OVERWRITE` / `FILE_OVERWRITE_IF` / `FILE_SUPERSEDE`, default or named ADS) | `LastWriteTime`, `ChangeTime`, policy-gated `LastAccessTime`; `CreationTime` preserved | Unchanged | Merged on default stream; set on regular-file named ADS |
| Named ADS create or delete unlink on existing node | `LastWriteTime`, `ChangeTime`, policy-gated `LastAccessTime` (honoring freeze on cleanup) | Unchanged | Set on regular files |
| `ReadFile` (non-`PagingIo`, `> 0` bytes) | Policy-gated `LastAccessTime` (if unfrozen) | Unchanged | Unchanged |
| `SetValidDataLength` (`[MS-FSA]` 2.1.5.15.15) | Unchanged | Unchanged | Unchanged |
| `FlushFileBuffers` / `PagingIo` / 0-byte I/O / metadata opens | Unchanged | Unchanged | Unchanged |
| `SetFileSecurity` (on success) | `ChangeTime` (if unfrozen) | Unchanged | Unchanged |
| Child create or delete unlink | New node stamped on create (`CreationTime` may be tunneled for regular files) | `LastWriteTime`, `ChangeTime` | Unchanged on parent |
| Node rename / move (non-no-op; case-only, same-parent, or cross-parent) | `ChangeTime` (if unfrozen); `LastWriteTime` preserved | Source and distinct destination parents: `LastWriteTime`, `ChangeTime` | Set on regular files (unchanged on directories) |
| Stream rename (non-no-op) | `ChangeTime` (if unfrozen); `LastWriteTime` preserved | Unchanged | Unchanged |

Bounded metadata tunneling cache (regular files only; inside `fs_filenodes`,
protected by `tree_mutex_`, keyed by `(parent->file_index, child_key(name))`,
monotonic `GetTickCount64()` expiry with defaults `15` s and `1024` entries
capped at `65536`; disabled if either registry value is `0`):

| Event | Tunnel Cache Action | `CreationTime` Effect |
| :--- | :--- | :--- |
| Regular-file delete unlink from `parent->children` | Record `(parent_index, child_key(name), node->times.creation)` | Saved for rapid recreation within age window |
| Regular-file rename-out (`move_node`, `dst_node != src`) | Record `(old_parent_index, old_key, src_orig_creation)` | Preserves source's original `CreationTime` for safe-save recreation at the vacated name |
| New regular-file create (`create_new_node_locked`, after validation succeeds) | Consume one-shot entry for `(parent_index, key)` if unexpired | Overrides new file's `CreationTime`; keeps `LastAccessTime`/`LastWriteTime`/`ChangeTime` at now |
| Regular-file non-replacing rename-in (`move_node`, `dst_node == nullptr`) | Consume one-shot entry for `(dst_parent_index, dst_key)` before recording `old_key` | Applies tunneled `CreationTime` to `src` unless handle froze `CreationTime` |
| Directory create or non-replacing rename-in | Erase any stale entry for `(parent_index, key)` | Directories never consume tunneled `CreationTime` (nor populate on delete/rename-out) |
| Replacing rename (`move_node`, `dst_node != nullptr`) | No destination lookup (occupied target has no live entry) | Keeps `src`'s own `CreationTime`; never records replaced `dst_node` |
| Case-only or self rename (`dst_node == src`) | No tunnel record or consume | Preserves `src`'s `CreationTime` |

## Security Descriptors, ACL Inheritance & `AccessCheck`

Every `filenode` owns a persistent self-relative Win32 `SECURITY_DESCRIPTOR`
managed by the Private Object Security API (`CreatePrivateObjectSecurityEx`,
`GetPrivateObjectSecurity`, `SetPrivateObjectSecurityEx`, and
`DestroyPrivateObjectSecurity`) using the standard file/directory
`GENERIC_MAPPING` (`FILE_GENERIC_READ`, `FILE_GENERIC_WRITE`,
`FILE_GENERIC_EXECUTE`, `FILE_ALL_ACCESS`). Alternate data streams share the
owning `filenode`'s descriptor.

- **Requestor Token Discipline:** `memfs_createfile` calls
  `DokanOpenRequestorToken` before acquiring any store lock and fails closed
  with `STATUS_ACCESS_DENIED` if the token cannot be opened. The returned
  effective-only `TokenImpersonation` snapshot handle is owned by
  `open_handle::opener_token` (RAII `scoped_handle`, closed in `~open_handle` /
  `CloseFile` and on every error path). Before calling Win32 security APIs
  (`AccessCheck`, `CreatePrivateObjectSecurityEx`, `SetPrivateObjectSecurityEx`,
  `PrivilegeCheck`), `duplicate_to_impersonation_token` copies
  `TokenImpersonation` handles (at `SecurityIdentification` or higher) via
  `DuplicateHandle(..., DUPLICATE_SAME_ACCESS)` outside store locks, so
  identification-tier tokens without `TOKEN_DUPLICATE` work on unprivileged
  mounts; `TokenPrimary` handles (such as the process token used for root
  initialization) are duplicated to `SecurityIdentification` with `TOKEN_QUERY`
  via `DuplicateTokenEx`. Because
  `DokanOpenRequestorToken` returns an open-time snapshot and is available only
  during `ZwCreateFile`, later-operation checks (`MoveFile`, `SetFileSecurity`,
  `GetFileInformation`) evaluate that open-time snapshot rather than a later
  caller's subject context or post-open `AdjustTokenPrivileges` changes.
- **Root Descriptor & Child Inheritance:** The volume root `\` is initialized
  at startup from a duplicated process impersonation token with the protected
  NTFS data-volume-root DACL (`BA: FA`, `SY: FA`, `AU: 0x1301bf`,
  `BU: 0x1200a9`) and `SE_DACL_AUTO_INHERITED`. New children inherit from
  their parent via `CreatePrivateObjectSecurityEx` with
  `SEF_AVOID_PRIVILEGE_CHECK`, adding `SEF_DACL_AUTO_INHERIT` and
  `SEF_SACL_AUTO_INHERIT` whenever the creator omits an explicit ACL (or
  requests auto-inheritance) so explicit non-auto-inherited descriptors such as
  `D:P(...)` preserve their exact control flags (and omitting
  `SEF_DEFAULT_OWNER_FROM_PARENT` and `SEF_DEFAULT_GROUP_FROM_PARENT` so
  children default owner/group from the creator token and expand `CREATOR
  OWNER` / `CREATOR GROUP` ACEs). Intra-volume moves preserve the source node's
  security descriptor without re-inheriting the destination directory's DACL.

Access enforcement rules (`[MS-FSA]` 2.1.5.1, 2.1.5.14, 2.1.5.15.12, 2.1.5.17):

<!-- markdownlint-disable MD013 -->

| Operation / Condition | Rule | Status on Failure |
| :--- | :--- | :--- |
| Ancestor directory walk (`CreateFile`, `MoveFile`) | Checks `FILE_TRAVERSE` on each ancestor directory unless `SeChangeNotifyPrivilege` (or `SeBackupPrivilege` / `SeRestorePrivilege` with `FILE_OPEN_FOR_BACKUP_INTENT`) is enabled. | `STATUS_ACCESS_DENIED` |
| New child creation (`CreateFile`) | Requires `FILE_ADD_FILE` (file) or `FILE_ADD_SUBDIRECTORY` (directory) on the parent directory unless bypassed by `SeRestorePrivilege` + `FILE_OPEN_FOR_BACKUP_INTENT`. Creator SDs with audit/alarm SACL ACEs require `SeSecurityPrivilege` (`STATUS_PRIVILEGE_NOT_HELD`), and mandatory labels exceeding the caller's integrity level require `SeRelabelPrivilege` (`STATUS_INVALID_LABEL`). | `STATUS_ACCESS_DENIED` / `STATUS_PRIVILEGE_NOT_HELD` / `STATUS_INVALID_LABEL` |
| Existing open (`CreateFile`) | Bypasses DACL evaluation only when `DesiredAccess == 0` (never for `SYNCHRONIZE`-only opens). Evaluates mapped `DesiredAccess` plus synthesized disposition rights (`DELETE` for `FILE_SUPERSEDE`, `FILE_WRITE_DATA` for `FILE_OVERWRITE*` and new ADS creation) via `AccessCheck` (handling NULL vs. empty DACLs, explicit deny vs. inherited allow, owner implicit `READ_CONTROL \| WRITE_DAC`, Low IL `NO_WRITE_UP`, and `FILE_EXECUTE`-only image mapping). | `STATUS_ACCESS_DENIED` |
| Parent Grants & Privilege Overrides (`CreateFile`) | Parent `FILE_DELETE_CHILD` satisfies `DELETE` and parent `FILE_LIST_DIRECTORY` satisfies `FILE_READ_ATTRIBUTES` even when the child's DACL denies them (`[MS-FSA]` 2.1.5.1.2.1). `FILE_OPEN_FOR_BACKUP_INTENT` applies `SeBackupPrivilege` (read/traverse rights) and `SeRestorePrivilege` (`FILE_GENERIC_WRITE \| WRITE_DAC \| WRITE_OWNER \| DELETE`); `SeTakeOwnershipPrivilege` grants `WRITE_OWNER`; `ACCESS_SYSTEM_SECURITY` requires enabled `SeSecurityPrivilege`. | `STATUS_ACCESS_DENIED` / `STATUS_PRIVILEGE_NOT_HELD` |
| Delete Disposition (`SetFileDisposition`) | Handle must hold `DELETE` in `granted_access`. | `STATUS_ACCESS_DENIED` |
| Node / Stream Rename (`MoveFile`) | Source handle must hold `DELETE`. Non-in-place node moves require `FILE_ADD_FILE` / `FILE_ADD_SUBDIRECTORY` on destination parent, and replacing an existing file requires `DELETE` on the target or `FILE_DELETE_CHILD` on the destination parent; replacing a read-only target with `FILE_RENAME_IGNORE_READONLY_ATTRIBUTE` also requires `FILE_WRITE_ATTRIBUTES` on the target (each bypassed by `SeRestorePrivilege` + backup intent). Stream renames do not re-traverse ancestor directories (`[MS-FSA]` 2.1.5.15.12.1). | `STATUS_ACCESS_DENIED` |
| `GetFileSecurity` / `SetFileSecurity` | Enforces handle `granted_access` (`READ_CONTROL` for owner/group/DACL/label/attribute/scope queries; `WRITE_DAC` for DACL/attribute/scope updates; `WRITE_OWNER` for owner/group/label updates; `ACCESS_SYSTEM_SECURITY` for SACL). `OWNER_SECURITY_INFORMATION` additionally requires the new owner SID to match `TokenUser`, an enabled `SE_GROUP_OWNER` group in `TokenGroups`, or enabled `SeRestorePrivilege`; `LABEL_SECURITY_INFORMATION` enforces `SeRelabelPrivilege` for labels above the caller's integrity level. | `STATUS_ACCESS_DENIED` / `STATUS_INVALID_OWNER` / `STATUS_INVALID_LABEL` |
| `GetFileInformation` | Populates `DOKAN_FILE_INFORMATION::EffectiveAccess` via `AccessCheck(..., MAXIMUM_ALLOWED, ...)` against a duplicated handle to `open_handle::opener_token` and sets `DOKAN_FILE_INFO_HAS_EFFECTIVE_ACCESS` so `dokan3.dll` preserves literal `0` on deny-all DACLs instead of defaulting to `FILE_ALL_ACCESS`. | *(reported in `FileStat*`)* |

<!-- markdownlint-enable MD013 -->

## Building & Running

Initialize the `spdlog` submodule and build `dokan_memfs.vcxproj` inside the
repository (Win32, x64, or ARM64):

```powershell
# Initialize the spdlog submodule once
git submodule update --init samples/dokan_memfs/spdlog

# Build the full solution
msbuild dokan.sln /p:Configuration=Release /p:Platform=x64

# Or build just dokan_memfs (and its dokan.vcxproj dependency)
msbuild samples\dokan_memfs\dokan_memfs.vcxproj /p:Configuration=Release /p:Platform=x64
```

Mount an in-memory volume on a drive letter, an empty NTFS directory, or a UNC
share:

```powershell
# Mount as local drive M:\ (case-insensitive, case-preserving by default)
memfs.exe /l M:

# Mount as a case-sensitive volume on drive P:\
memfs.exe /l P: /b

# Mount into an empty NTFS folder
memfs.exe /l C:\mount\dokan

# Mount as a network drive with UNC name \\myfs\myfs1 and debug output
memfs.exe /l M: /n \myfs\myfs1 /d
```

Press `Ctrl+C` in the console or run `dokanctl /u M:` to unmount.
