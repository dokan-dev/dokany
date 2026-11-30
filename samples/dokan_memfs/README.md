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

| File | Responsibility |
| :--- | :--- |
| `main.cpp` | `wmain`, CLI option parsing into `memfs_config` (`/l`, `/b`, `/m`, `/n`, `/c`, `/t`, `/d`, `/i`, `/x`, `/e`), synchronized `Ctrl+C` unmount hook, and deterministic stack RAII `DokanInit` / `DokanShutdown` lifetime. |
| `memfs.h` / `memfs.cpp` | `memfs_config` value options and `memfs` mount owner: retains immutable `DOKAN_OPTIONS` for the mount lifetime until `DokanCloseHandle`, synchronizes active mount-point tracking, and invokes `DokanCreateFileSystem` / `DokanWaitForFileSystemClosed` / `DokanRemoveMountPoint`. |
| `memfs_operations.h` / `memfs_operations.cpp` | Thin `DOKAN_OPERATIONS` adapter dispatching every callback via `DOKAN_FILE_INFO::Context` (`open_handle*`) with zero direct storage locking. |

### 2. In-Memory Store & NTFS Semantics (Replace for Custom Backends)

| File | Responsibility |
| :--- | :--- |
| `memfs_helper.h` / `memfs_helper.cpp` | Strict NT path and stream parser (`::$DATA`, `:name:$DATA`, `::$INDEX_ALLOCATION`, `:$I30:$INDEX_ALLOCATION`, internal NTFS attribute rejection), component validation (`<= 255` UTF-16 code units), and 1:1 `$UpCase` folding via dynamically resolved `ntdll!RtlUpcaseUnicodeChar` (no `ntdll.lib` dependency). |
| `memfs_security.h` / `memfs_security.cpp` | Self-relative `security_descriptor` query/update wrapper (backed by internal RAII Win32 handle/heap/SDDL guards) and root security descriptor initialization from `TokenUser` and `TokenPrimaryGroup`. |
| `filenode.h` / `filenode.cpp` | Unified `filenode` (MFT-level metadata, timestamps, security descriptor, flat `children` map, streams map), `file_stream` (per-stream byte vector, independent `AllocationSize`, monotonic `ValidDataLength`, `share_access_table`), shared attribute normalization helpers, and `open_handle` handle context. |
| `filenodes.h` / `filenodes.cpp` | `fs_filenodes` directory tree topology: flat `children` map keyed by `$UpCase(name)` on default case-insensitive mounts or exact `name` on `/b` case-sensitive mounts, tree-lock-free fast-path cleanup, disposition flags, and directory/stream enumeration snapshots. |
| `filenodes_create.cpp` | `fs_filenodes::open_or_create` path resolution, create/open disposition and read-only enforcement, share-access acquisition, and new file/directory/ADS creation. |
| `filenodes_move.cpp` | `fs_filenodes::move`, node moves (preserving alternate streams and `FileIndex`), and named-stream renames. |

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
memfs_operations.cpp -> memfs_operations.h, memfs.h, filenodes.h, filenode.h, memfs_helper.h
main.cpp             -> memfs.h
```

## Concurrency & Lock Hierarchy

All mutations and queries obey a single strict global lock order to prevent
deadlocks and lock inversions:

```text
1. fs_filenodes::tree_mutex_   (namespace topology & flat parent->children maps)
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
  (`IRP_MJ_CLEANUP`) releases share reservations and unlinks delete-pending
  objects when the last user handle closes, while keeping `Context` alive until
  `memfs_closefile` (`IRP_MJ_CLOSE`). Post-cleanup `PagingIo` reads and writes
  (such as active memory-mapped views after rename replacement) therefore keep
  accessing the original unlinked `file_stream`, and `PagingIo` writes clamp to
  current `EndOfFile` without extending the stream.
- **Create Dispositions & `STATUS_OBJECT_NAME_COLLISION`:**
  For `FILE_OPEN_IF`, `FILE_OVERWRITE_IF`, and `FILE_SUPERSEDE`, returning
  `STATUS_OBJECT_NAME_COLLISION` with a valid `Context` tells Dokan that an
  existing object was opened (completing with `FILE_OPENED` /
  `FILE_OVERWRITTEN` / `FILE_SUPERSEDED`). Share-mode validation synthesizes
  `DELETE` for `FILE_SUPERSEDE` and `FILE_WRITE_DATA` for `FILE_OVERWRITE*`
  without recording transient synthesized rights in the share table per
  `[MS-FSA]` 2.1.5.1.2.2.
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
  (`0 <= VDL <= EOF`) independently of `data.size()`. `GetFileInformation`,
  `FindFiles`, and `FindStreams` encode `AllocationSize == 0` with
  `EndOfFile > 0` as `DOKAN_ALLOCATION_SIZE_ZERO` so `dokan3.dll` does not
  auto-align `EndOfFile`.
- **Directory Enumeration (`FindFiles`) & Security Sizing (`GetFileSecurity`):**
  With `FindFilesWithPattern = nullptr`, `memfs_findfiles` snapshots `.`, `..`
  (on non-root directories), and all children in one pass and aborts with
  `STATUS_NO_MEMORY` if `FillFindData` returns non-zero. `memfs_getfilesecurity`
  returns `STATUS_NOT_IMPLEMENTED` when a node has no explicit descriptor (so
  Dokan synthesizes a default descriptor) and `STATUS_BUFFER_OVERFLOW` with
  `*LengthNeeded` when the caller buffer is too small.
- **Public SDK Header Surface:**
  The sample sources compile strictly against the public `<dokan/dokan.h>`
  header, standard Win32/C++17 headers, and `spdlog`, without internal headers
  (`dokan/fileinfo.h`, `sys/public.h`), `<winternl.h>`, or `ntdll.lib`.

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
