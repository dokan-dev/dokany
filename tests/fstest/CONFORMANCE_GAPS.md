<!-- markdownlint-disable MD043 -->

# Dokan NTFS Conformance Gaps

This catalog documents every tracked NTFS conformance failure recorded in
[`baselines/dokan_memfs.json`](baselines/dokan_memfs.json) and
[`baselines/dokan_mirror.json`](baselines/dokan_mirror.json), grouped below into
root-cause clusters (`GAP-03`-`GAP-50`). The baseline JSON manifests are the
single source of truth via each entry's `"gap"` field; every cluster's
**Covered Tests** list below is generated from the manifests via
`python tests/fstest/scripts/check_conformance_docs.py --sync` and verified
in CI by
[`scripts/check_conformance_docs.py`](scripts/check_conformance_docs.py).

Every cluster pairs a verified Microsoft specification reference (`[MS-FSA]`,
`[MS-FSCC]`, or Win32/WDK documentation on Microsoft Learn) with the observed
behavior in `dokan3.sys` (`sys/`), `dokan3.dll` (`dokan/`), `memfs.exe`
(`samples/dokan_memfs/`), or `mirror.exe` (`samples/dokan_mirror/`). See
[`baselines/schema.md`](baselines/schema.md) for manifest semantics
(`gap`, `skip_crash`, `allow_xpass`, `os_min_build`, `os_max_build`).

---

## Top Critical Bugs

Three high-impact defects stand out because they break all UNC renames or
corrupt mapped-file and image-delete invariants:

1. **[GAP-03](#gap-03-unc-prefix-not-stripped-in-fully-qualified-renames) —
   Broken renames on UNC mounts (`Semantic Bug`):**
   `PopulateRenameEventInformations` in `sys/fileinfo.c` copies
   `targetFileObject->FileName` verbatim without stripping `Dcb->UNCName`,
   failing `MoveFileExW`, `ReplaceFileW`, and absolute-path
   `FileRenameInformation` tests on `mirror_unc`.
2. **[GAP-04](#gap-04-path-keyed-fcb-aliasing-on-mapped-rename) —
   Path-keyed FCB aliasing on rename over data-mapped files (`Semantic Bug`):**
   `DokanCompareFcb` and `DokanRenameFcb` in `sys/util/fcb.c` key
   `Vcb->FcbTable` strictly by path name; when a data-mapped file is replaced
   by rename, subsequent paging reads on the old section fault bytes from the
   replacement file at that path.
3. **[GAP-05](#gap-05-deleting-image-mapped-and-user-mapped-files) —
   Deleting `SEC_IMAGE`-mapped files despite `STATUS_CANNOT_DELETE`
   (`Semantic Bug`):** `DokanCompleteSetInformation` in `sys/fileinfo.c` calls
   `MmFlushImageSection(..., MmFlushForDelete)` only *after* user-mode
   `SetFileDisposition` already marked the file for deletion (failing to roll
   back backing disposition on `mirror`), and `dokan3.sys` retains
   `DOKAN_FCB_STATE_DELETE_PENDING` on cached post-unmap `SEC_IMAGE` FCBs
   (`memfs`).

---

## Executive Summary

Some tests fail for distinct root causes on different targets (for example,
`RenameMoveTest.RenameOverDataMappedTargetPreservesMappedView` is tracked under
`GAP-04` on local `mirror` and hits the UNC rename bug in `GAP-03` on
`mirror_unc`). Exact per-target counts and modifiers live in the JSON manifests
under `baselines/`.

<!-- markdownlint-disable MD013 -->

| Cluster | Title | Affected Targets | Severity |
| :--- | :--- | :--- | :--- |
| [GAP-03](#gap-03-unc-prefix-not-stripped-in-fully-qualified-renames) | UNC Prefix Not Stripped in Fully Qualified Renames | `mirror_unc` | Semantic Bug |
| [GAP-04](#gap-04-path-keyed-fcb-aliasing-on-mapped-rename) | Path-Keyed FCB Aliasing on Mapped Rename | `mirror` (local) | Semantic Bug |
| [GAP-05](#gap-05-deleting-image-mapped-and-user-mapped-files) | Deleting Image-Mapped and User-Mapped Files | `memfs`, `mirror` | Semantic Bug |
| [GAP-06](#gap-06-maximum-allowed-granted-access-not-narrowed) | `MAXIMUM_ALLOWED` Granted Access Not Narrowed | `memfs`, `mirror` | Semantic Bug |
| [GAP-07](#gap-07-missing-write-path-byte-range-lock-enforcement) | Missing Write-Path Byte-Range Lock Enforcement | `memfs`, `mirror` | Semantic Bug |
| [GAP-08](#gap-08-mapped-view-coherence-and-no-buffering-alignment) | Mapped-View Coherence and `NO_BUFFERING` Alignment | `memfs`, `mirror`, `mirror_unc` | Semantic Bug |
| [GAP-09](#gap-09-initial-allocationsize-and-directory-read-write-status) | Initial `AllocationSize` and Directory Read-Write Status | `memfs`, `mirror` | Semantic Bug |
| [GAP-11](#gap-11-oplock-breaks-batch-ordering-and-complete-if-oplocked) | Oplock Breaks, Batch Ordering, and `FILE_COMPLETE_IF_OPLOCKED` | `memfs`, `mirror` | Semantic Bug |
| [GAP-12](#gap-12-directory-enumeration-classes-wildcards-and-ex-flags) | Directory Enumeration Classes, Wildcards, and Ex Flags | `memfs`, `mirror` | Semantic Bug |
| [GAP-13](#gap-13-file-info-queries-change-notify-and-mount-manager) | File Info Queries, Change Notify, and Mount Manager | `memfs`, `mirror`, `mirror_unc` | Semantic Bug |
| [GAP-14](#gap-14-trailing-backslash-on-regular-files) | Trailing Backslash on Regular Files | `memfs`, `mirror` | Semantic Bug |
| [GAP-21](#gap-21-posix-delete-rename-and-extended-disposition-flags) | POSIX Delete/Rename and Extended Disposition Flags | `memfs`, `mirror` | Unimplemented NTFS Feature |
| [GAP-22](#gap-22-reparse-points-symbolic-links-and-junctions) | Reparse Points, Symbolic Links, and Junctions | `memfs`, `mirror` | Unimplemented NTFS Feature |
| [GAP-23](#gap-23-hard-links-filelinkinformation-and-enumeration) | Hard Links (`FileLinkInformation`) and Enumeration | `memfs`, `mirror` | Unimplemented NTFS Feature |
| [GAP-24](#gap-24-sparse-files-and-zero-data-deallocation) | Sparse Files and `FSCTL_SET_ZERO_DATA` Deallocation | `memfs`, `mirror` | Unimplemented NTFS Feature |
| [GAP-25](#gap-25-ntfs-file-compression) | NTFS File Compression (`FSCTL_SET_COMPRESSION`) | `memfs`, `mirror` | Unimplemented NTFS Feature |
| [GAP-26](#gap-26-extended-attributes-query-and-set) | Extended Attributes (`IRP_MJ_QUERY_EA` / `SET_EA`) | `memfs`, `mirror` | Unimplemented NTFS Feature |
| [GAP-27](#gap-27-open-by-file-id-and-ntfs-object-ids) | Open-by-File-ID and NTFS Object IDs | `memfs`, `mirror` | Unimplemented NTFS Feature |
| [GAP-28](#gap-28-modern-info-classes-and-volume-feature-flags) | Modern Info Classes and Volume Feature Flags | `memfs`, `mirror` | Unimplemented NTFS Feature |
| [GAP-31](#gap-31-volume-label-validation-and-filefsvolumeinformation-truncation) | Volume Label Validation and `FileFsVolumeInformation` Truncation | `memfs`, `mirror` | Semantic Bug |
| [GAP-32](#gap-32-guest-hang-canceling-oplock-break-wait-create-irp-on-build-26100) | Guest Hang Canceling Oplock-Break-Wait Create IRP on Build 26100 | `memfs`, `mirror` | Crash / Handle Leak |
| [GAP-33](#gap-33-handle-relative-mount-root-ads-fcb-key-and-stream-rename) | Handle-Relative Mount-Root ADS FCB Key and Stream Rename | `memfs`, `mirror` | Semantic Bug |
| [GAP-34](#gap-34-data-stream-type-suffix-not-canonicalized-in-fcb-keys) | `:$DATA` Stream-Type Suffix Not Canonicalized in FCB Keys | `memfs`, `mirror` | Semantic Bug |
| [GAP-35](#gap-35-qualified-and-relative-same-file-stream-rename-targets-accepted) | Qualified and Relative Same-File Stream Rename Targets Accepted | `memfs`, `mirror` | Semantic Bug |
| [GAP-36](#gap-36-memfs-reports-directory-flag-on-directory-named-data-streams) | `memfs` Reports Directory Flag on Directory Named `$DATA` Streams | `memfs` | Semantic Bug |
| [GAP-37](#gap-37-base-file-deletepending-not-visible-on-open-named-data-streams) | Base-File `DeletePending` Not Visible on Open Named `$DATA` Streams | `memfs`, `mirror` | Semantic Bug |
| [GAP-38](#gap-38-file_create-short-circuit-on-open-dirs-and-delete-pending-files) | `FILE_CREATE` Short-Circuit on Open Dirs and Delete-Pending Files | `memfs`, `mirror` | Semantic Bug |
| [GAP-39](#gap-39-memfs-maximum_allowed-ignores-share-mode-enforcement) | `memfs` `MAXIMUM_ALLOWED` Ignores Share-Mode Enforcement | `memfs` | Semantic Bug |
| [GAP-40](#gap-40-embedded-nul-truncated-in-counted-nt-filenames) | Embedded NUL Truncated in Counted NT Filenames | `memfs`, `mirror` | Semantic Bug |
| [GAP-41](#gap-41-verbatim-repeated-backslashes-accepted-on-create) | Verbatim Repeated Backslashes Accepted on Create | `memfs`, `mirror` | Semantic Bug |
| [GAP-42](#gap-42-non-empty-directory-delete-on-close-marks-sibling-handles-pending) | Non-Empty Directory Delete-on-Close Marks Sibling Handles Pending | `memfs`, `mirror` | Semantic Bug |
| [GAP-43](#gap-43-undefined-dispositionex-and-renameex-flag-bits-not-rejected) | Undefined DispositionEx and RenameEx Flag Bits Not Rejected | `memfs`, `mirror` | Semantic Bug |
| [GAP-44](#gap-44-mixed-case-subtree-rename-skips-dirty-unmapped-descendant-flush) | Mixed-Case Subtree Rename Skips Dirty Unmapped Descendant Flush | `memfs`, `mirror` | Semantic Bug |
| [GAP-45](#gap-45-synchronous-append-writes-corrupt-currentbyteoffset) | Synchronous Append Writes Corrupt `CurrentByteOffset` | `memfs`, `mirror` | Semantic Bug |
| [GAP-46](#gap-46-memfs-does-not-trim-excess-preallocation-on-close) | `memfs` Does Not Trim Excess Preallocation on Close | `memfs` | Semantic Bug |
| [GAP-47](#gap-47-filefsvolumeinformation-hardcodes-zero-volumecreationtime) | `FileFsVolumeInformation` Hardcodes Zero `VolumeCreationTime` | `memfs`, `mirror` | Semantic Bug |
| [GAP-48](#gap-48-creator-security-descriptor-assignment-errors-silently-dropped) | Creator Security Descriptor Assignment Errors Silently Dropped | `memfs`, `mirror` | Semantic Bug |
| [GAP-49](#gap-49-setsecurity-reuses-handle-open-token-instead-of-caller-token) | `SetSecurity` Reuses Handle-Open Token Instead of Caller Token | `memfs`, `mirror` | Semantic Bug |
| [GAP-50](#gap-50-memfs-non-i30-index_allocation-status) | `memfs` Non-`$I30` `$INDEX_ALLOCATION` Status | `memfs` | Semantic Bug |

<!-- markdownlint-enable MD013 -->

---

## Known Skipped Coverage (Not Baselined)

Some conformance tests skip before asserting because the probed volume reports
an unsupported feature rather than failing an assertion. These skipped domains
are intentionally absent from `baselines/dokan_*.json` and tracked here instead:

- **8.3 Short Names (`REQUIRE_SHORT_NAMES_ENABLED()`):** In `dokan/directory.c`,
  `DokanWriteDirectoryEntry` leaves `ShortNameLength` zero-initialized for
  `FileBothDirectoryInformation`, `FileIdBothDirectoryInformation`, and
  `FileIdExtdBothDirectoryInformation` (as `DOKAN_FIND_DATA` does not carry an
  8.3 short-name field even when backing NTFS volumes have 8.3 names enabled),
  and `DispatchSetInformation` (`dokan/setfile.c`) does not handle
  `FileShortNameInformation`. As a result, `ProbeShortNamesEnabled` observes
  `short_name_length == 0` and the six 8.3 tests
  (`DirEnumTest.FindFirstFileMatches8dot3ShortNameWildcard`,
  `InfoQueriesTest.NtQueryFileAlternateNameInformation`,
  `InfoQueriesTest.NtQueryFileNormalizedNameExpandsShortName`,
  `NamingPathsTest.SetFileShortNameExplicit`,
  `NamingPathsTest.ShortName8dot3CollisionSequence`, and
  `NamingPathsTest.ShortName8dot3GenerationAndLookup`) skip on both `memfs` and
  `mirror`. 8.3 short-name generation and lookup are a permanent non-goal for
  Dokan ([#301](https://github.com/dokan-dev/dokany/issues/301)), so
  `REQUIRE_SHORT_NAMES_ENABLED()` remains the intentional gate and these six
  tests stay skipped rather than baselined as gaps.

---

## Root-Cause Clusters

### GAP-03: UNC Prefix Not Stripped in Fully Qualified Renames

- **Severity:** Semantic Bug
- **Affected Targets:** `mirror_unc`
- **Tracking Issue:**
  [#1099](https://github.com/dokan-dev/dokany/issues/1099)

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.15.12 (`FileRenameInformation`)][ms-fsa-rename] and
[`FILE_RENAME_INFORMATION`][wdk-rename-info], fully qualified intra-volume
renames (`RootDirectory == NULL`) must resolve the target path relative to
the mounted share or volume root identically across local drive letters and
network UNC shares.

**Observed Dokan Behavior:**
While `DokanDispatchCreate` in `sys/create.c` strips
`RequestContext->Dcb->UNCName` from incoming create paths via
`RtlPrefixUnicodeString`, `PopulateRenameEventInformations` in `sys/fileinfo.c`
copies `targetFileObject->FileName` verbatim into `DOKAN_RENAME_INFORMATION`
without stripping `Dcb->UNCName`. User-mode `MirrorMoveFile`
(`samples/dokan_mirror/mirror_operations.c`) then prepends `gRootNtVerbatim`
(via `MirrorBuildNtPath` in `samples/dokan_mirror/mirror_path.c`) to a path
still starting with `\myfs\dokan\...`, causing every `MoveFileExW`,
`ReplaceFileW`, and absolute-path `FileRenameInformation` call on UNC mounts
to fail with `ERROR_PATH_NOT_FOUND` / `STATUS_OBJECT_PATH_NOT_FOUND`.

**Covered Tests:**

<!-- markdownlint-disable MD013 -->

- `CreateOpenTest.ReOpenFileUpgradesAccessAfterRename` (`mirror_unc`)
- `CreateOpenTest.ReadOnlyDirectoryAllowsChildRename` (`mirror_unc`)
- `InfoQueriesTest.FileId128BitStableAcrossRename` (`mirror_unc`)
- `InfoQueriesTest.FileIndexStableAcrossRename` (`mirror_unc`)
- `InfoQueriesTest.GetFinalPathNameByHandleWVolumeNameNone` (`mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesCaseOnlyRename` (`mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesCaseOnlyRenameWrongSourceCase`
  (`mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesCrossDirRenameReplaceExistingTarget`
  (`mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesCrossDirectoryDirMove` (`mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesCrossDirectoryMove` (`mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesCrossDirectoryMoveDualNonRecursiveWatchers`
  (`mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesDirNameRenamed` (`mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesNonAsciiUnicodeRename` (`mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesRenameOldAndNewName` (`mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesRenameReplaceExistingTarget`
  (`mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesSameDirRenameDifferentParentCase`
  (`mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesSubtreeRenameInChildDir` (`mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesWatchedDirectoryMovedAcrossParents`
  (`mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesWatchedDirectoryRenamed` (`mirror_unc`)
- `LocksOplocksTest.OplockRhBrokenByMoveFileEx` (`mirror_unc`)
- `LocksOplocksTest.OplockRhBrokenByRenameWithShareDelete` (`mirror_unc`)
- `NamingPathsTest.ExtendedLengthLongPathRenameOverMaxPath` (`mirror_unc`)
- `RenameMoveTest.CaseOnlyRenameFileAndDirectory` (`mirror_unc`)
- `RenameMoveTest.ConcurrentFileRenameInfoExAndCreateStress` (`mirror_unc`)
- `RenameMoveTest.ConcurrentRenameAndEnumerateStress` (`mirror_unc`)
- `RenameMoveTest.FileRenameInfoExInvalidFlagsRejected` (`mirror_unc`)
- `RenameMoveTest.FileRenameInfoExNonPosixBasicAndReplace` (`mirror_unc`)
- `RenameMoveTest.FileRenameInfoExReplaceReadOnlyWithoutIgnoreFails`
  (`mirror_unc`)
- `RenameMoveTest.FileRenameInfoReplaceMappedTargetNonPosixFails` (`mirror_unc`)
- `RenameMoveTest.FileRenameInfoReplaceOpenTargetNonPosixFails` (`mirror_unc`)
- `RenameMoveTest.MoveDirectoryReplaceFailsAndAfterRemoveSucceeds`
  (`mirror_unc`)
- `RenameMoveTest.MoveFileAcrossSubdirectories` (`mirror_unc`)
- `RenameMoveTest.MoveFileBasicReplaceAndReadOnlyTarget` (`mirror_unc`)
- `RenameMoveTest.MoveNonEmptyDirectorySubtreeAcrossParents` (`mirror_unc`)
- `RenameMoveTest.RenameDeletePendingFileFails` (`mirror_unc`)
- `RenameMoveTest.RenameDirectoryIntoOwnSubtreeFails` (`mirror_unc`)
- `RenameMoveTest.RenameDirectoryOverExistingFileSemantics` (`mirror_unc`)
- `RenameMoveTest.RenameDirectoryWhileDirectoryHandleOpen` (`mirror_unc`)
- `RenameMoveTest.RenameDirectoryWithOpenDescendantFails` (`mirror_unc`)
- `RenameMoveTest.RenameFileOverExistingDirectoryFails` (`mirror_unc`)
- `RenameMoveTest.RenameOntoDeletePendingTargetFailsAccessDenied` (`mirror_unc`)
- `RenameMoveTest.RenameOverDataMappedTargetPreservesMappedView` (`mirror_unc`)
- `RenameMoveTest.RenameOverDataMappedTargetSucceeds` (`mirror_unc`)
- `RenameMoveTest.RenamePreservesAlternateDataStreams` (`mirror_unc`)
- `RenameMoveTest.RenamePreservesFileCreationAndLastWriteTimes` (`mirror_unc`)
- `RenameMoveTest.RenamePreservesFileIndexAndData` (`mirror_unc`)
- `RenameMoveTest.RenameReadOnlySourceSucceedsAndKeepsReadOnly` (`mirror_unc`)
- `RenameMoveTest.RenameSameNameNoOp` (`mirror_unc`)
- `RenameMoveTest.RenameSubtreeWithDirtyCachedAndUnmappedSections`
  (`mirror_unc`)
- `RenameMoveTest.RenameSubtreeWithMixedCaseDirtyUnmappedSection` (`mirror_unc`)
- `RenameMoveTest.RenameUpdatesBothParentDirLastWriteTimes` (`mirror_unc`)
- `RenameMoveTest.RenameUpdatesFileChangeTime` (`mirror_unc`)
- `RenameMoveTest.RenameWhileOpenWithShareDelete` (`mirror_unc`)
- `RenameMoveTest.RenameWhileOpenWithoutShareDeleteFails` (`mirror_unc`)
- `RenameMoveTest.ReplaceFileWAtomicSwapPreservesCreationTimeAndBackup`
  (`mirror_unc`)
- `SecurityAclTest.SecurityDescriptorPreservedAcrossIntraVolumeRename`
  (`mirror_unc`)
- `StreamsTest.StreamRenameToNonStreamTargetFailsInvalidParameter`
  (`mirror_unc`)
- `TimestampsAttrsTest.RenameUpdatesChangeTimeNotLastWriteTime` (`mirror_unc`)

<!-- markdownlint-enable MD013 -->

### GAP-04: Path-Keyed FCB Aliasing on Mapped Rename

- **Severity:** Semantic Bug
- **Affected Targets:** `mirror` without `mirror_unc`
- **Tracking Issue:**
  [#1425](https://github.com/dokan-dev/dokany/issues/1425)

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.15.12 (`FileRenameInformation`)][ms-fsa-rename] and
[Reading and Writing From a File View][win32-file-view], replacing a file
target via `MoveFileExW(MOVEFILE_REPLACE_EXISTING)` while an active data
section remains mapped (after its user handle was closed) must preserve the
original file's backing data in the existing mapped view rather than aliasing
the replacement file's contents.

**Observed Dokan Behavior:**
`DokanCompareFcb` and `DokanRenameFcb` in `sys/util/fcb.c` index
`Vcb->FcbTable` strictly by path string (`Fcb->FileName`). When a rename
replaces an existing mapped target, `DokanRenameFcb` marks the displaced FCB
`ReplacedByRename = TRUE` but leaves its `Fcb->FileName` unchanged. When
paging I/O (`DokanDispatchRead` in `sys/read.c`) later faults non-resident
pages for the old section, `dokan3.sys` dispatches that path name to user
mode; `MirrorReadFile` re-opens the path after `MirrorCleanup` closed its
backing handle and reads from the newly renamed replacement file instead of
the unlinked original object. (`memfs` now resolves all post-create I/O via
handle-pinned `open_handle` references in `samples/dokan_memfs/filenode.h`
until `CloseFile`, preserving displaced mapped views cleanly.)

**Covered Tests:**

- `RenameMoveTest.RenameOverDataMappedTargetPreservesMappedView`
  (`mirror` without `mirror_unc`)

### GAP-05: Deleting Image-Mapped and User-Mapped Files

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`
- **Tracking Issues:**
  [#1338](https://github.com/dokan-dev/dokany/issues/1338),
  [#1343](https://github.com/dokan-dev/dokany/issues/1343),
  [#1554](https://github.com/dokan-dev/dokany/issues/1554)

**NTFS Specification (Microsoft proof):**
Per [`MmFlushImageSection`][wdk-mmflushimage],
[MS-FSA 2.1.5.1.2 (Open of an Existing File)][ms-fsa-open-existing], and
[MS-FSA 2.1.5.15.3 (`FileDispositionInformation`)][ms-fsa-disp], attempting to
mark a file mapped as an executable image (`SEC_IMAGE`) for deletion must fail
with `STATUS_CANNOT_DELETE` and leave the file intact after unmap, opening a
`SEC_IMAGE`-mapped file for write access (`GENERIC_WRITE`) must fail with
`STATUS_SHARING_VIOLATION` (`ERROR_SHARING_VIOLATION`), and opening a
data-mapped file with `DELETE` access is allowed while legacy
`FileDispositionInformation` rejects deletion while mapped, and shrinking
`EndOfFile` or `AllocationSize` below a section size extended by
`CreateFileMappingW` fails with `STATUS_USER_MAPPED_FILE`.

**Observed Dokan Behavior:**
In `sys/fileinfo.c:938-948`, `DokanCompleteSetInformation` invokes
`MmFlushImageSection(&fcb->SectionObjectPointers, MmFlushForDelete)` only
*after* `DokanSetDispositionInformation` (`dokan/setfile.c`) has already
invoked user-mode `MirrorSetFileDisposition`
(`samples/dokan_mirror/mirror_operations.c:1097`) or `memfs_setfiledisposition`
(`samples/dokan_memfs/memfs_operations.cpp`). On `mirror`,
`MirrorSetFileDisposition` (via `MirrorSetDispositionOnHandle` at
`samples/dokan_mirror/mirror_io.c:190`) has already called
`NtSetInformationFile` (`FileDispositionInformationEx` /
`FileDispositionInformation`) on the backing NTFS handle (including for
data-mapped files, where `MirrorCreateFile` succeeds
on `DELETE` opens with `kShareAll`), and `dokan3.sys` never sends a rollback
request when returning `STATUS_CANNOT_DELETE`, so the backing file rejects new
opens with `STATUS_DELETE_PENDING` while the deleting handle stays open and is
deleted as soon as the mapped section unmaps. Separately, `memfs` records
speculative `delete_pending` state (`apply_base_disposition_flag` at
`samples/dokan_memfs/filenodes.cpp:134, 642`) and rolls back unconfirmed state
on `Cleanup` (`samples/dokan_memfs/filenodes.cpp:234`) when the kernel
completion path rejects deletion, so `DispositionInfoExForceImageSectionCheck`
passes; however, while the rejected deleting handle remains open,
`reconcile_unconfirmed_delete_pending_locked`
(`samples/dokan_memfs/filenodes_create.cpp:151-169, 492-493`) skips clearing
`delete_pending` because `delete_setter_handles > 0`, so concurrent shared opens
fail with `STATUS_DELETE_PENDING` for both data-mapped and `SEC_IMAGE`-mapped
files. In addition, on `memfs` (`DeleteImageMappedFileFailsCannotDelete` and
the clean-path `DeleteAndRecreateAfterImageUnmapSucceeds` without any prior
rejected disposition), once
an unmapped `SEC_IMAGE` file is deleted via `DeleteFileW`,
`sys/cleanup.c:174-182` removes the node while Windows Memory Manager
(builds `>= 17763`, passing on Server 2016 build 14393) retains a cached
`ImageSectionObject` that delays `IRP_MJ_CLOSE`; the deleted FCB remains in
`Vcb->FcbTable` with `DOKAN_FCB_STATE_DELETE_PENDING` still set (cleared by
`DokanResetFcbOpenLifetimeFlags` in `sys/util/fcb.c` both on GC cancellation in
`DokanCancelFcbGarbageCollection` and in `DokanGetFCB` when `OpenCount == 0`,
which cannot run while the cached `ImageSectionObject` keeps `OpenCount > 0`),
so subsequent opens hit
`DokanCheckShareAccess` (`sys/create.c:292-293`) and fail with
`STATUS_DELETE_PENDING` instead of `STATUS_OBJECT_NAME_NOT_FOUND` (tracked in
#1343). On `mirror`, `DeleteAndRecreateAfterImageUnmapSucceeds` similarly
observes `STATUS_DELETE_PENDING` on lookup and `ERROR_FILE_EXISTS` on
`CREATE_NEW` for drive mounts on build `>= 17763`, while passing on
`mirror_unc`. In
`sys/create.c`, `DokanDispatchCreate` never calls
`MmFlushImageSection(&fcb->SectionObjectPointers, MmFlushForWrite)` on
write opens against an active `ImageSectionObject` (and skips
`DokanCheckShareAccess` altogether when `fcb->OpenCount == 1` after the mapping
handle was closed), allowing `GENERIC_WRITE` opens on `SEC_IMAGE`-mapped files
instead of failing `STATUS_SHARING_VIOLATION`, and never calls
`MmCanFileBeTruncated` on overwrite/supersede (`CREATE_ALWAYS` /
`TRUNCATE_EXISTING` / `FILE_SUPERSEDE`) against an active user-mapped section
(allowing truncation instead of `STATUS_USER_MAPPED_FILE`), and accepts
`FILE_DELETE_ON_CLOSE` opens against an active `ImageSectionObject` without
calling `MmFlushImageSection(&fcb->SectionObjectPointers, MmFlushForDelete)`
(allowing a running or `SEC_IMAGE`-mapped executable to be deleted on close
instead of failing `STATUS_CANNOT_DELETE`, tracked in #1338). Similarly,
`DokanDispatchSetInformation` (`sys/fileinfo.c:619-625, 659-665`) skips
`MmCanFileBeTruncated` unless the target size is strictly below cached
`fcb->AdvancedFCBHeader.AllocationSize` or `FileSize` (initialized to `4096` at
`sys/util/fcb.c:67-68`), while `DokanCompleteSetInformation`
(`sys/fileinfo.c:924-926, 940-996`) exits early on `IRP_PAGING_IO` and never
updates those fields on `FileAllocationInformation` or
`FileEndOfFileInformation`; shrinking a file extended by `CreateFileMappingW`
therefore succeeds unless a host minifilter refreshes them via
`FileAllInformation`, `FileStandardInformation`, or
`FileNetworkOpenInformation` (`sys/fileinfo.c:230-276`, tracked in #1554).
Furthermore, unlike `FileEndOfFileInformation`, `DokanDispatchSetInformation`
does not call `DokanFlushAndPurgeFcb(..., Purge=TRUE)` (nor does
`DokanCompleteSetInformation` purge) when shrinking `FileAllocationInformation`
after unmapping, so standby tail pages in `DataSectionObject` remain visible
when remapped (and dirty tail pages remain visible to `ReadFile` and remaps) if
the file is re-extended via a trailing write without closing the handle.

**Covered Tests:**

- `CreateOpenTest.OverwriteAndSupersedeOfReadOnlyUserMappedFileFail`
  (`memfs`, `mirror`)
- `CreateOpenTest.OverwriteAndSupersedeOfUserMappedFileFail` (`memfs`, `mirror`)
- `DataIoTest.FileAllocationInfoShrinkAfterUnmapPurgesTailBeforeClose`
  (`memfs`, `mirror`)
- `DataIoTest.ImageMappedFileRejectsWriteOpen` (`memfs`, `mirror`)
- `DataIoTest.TruncateAllocationBelowMappingExtendedSizeFailsUserMappedFile`
  (`memfs`, `mirror`, `allow_xpass`)
- `DataIoTest.TruncateEofBelowMappingExtendedSizeFailsUserMappedFile`
  (`memfs`, `mirror`, `allow_xpass`)
- `DeleteTest.DeleteAndRecreateAfterImageUnmapSucceeds`
  (`memfs`, `mirror` without `mirror_unc`, `os_min_build: 17763`, `allow_xpass`)
- `DeleteTest.DeleteFileWOnMappedFileFailsBeforeWin11_24H2` (`mirror`)
- `DeleteTest.DeleteImageMappedFileFailsCannotDelete`
  (`memfs`, `os_min_build: 17763`, `allow_xpass`; `mirror`)
- `DeleteTest.DeleteImageMappedFileRejectedDispositionAllowsOpenWhileHandleHeld`
  (`memfs`, `mirror`)
- `DeleteTest.DeleteImageMappedFileSurvivesRejectedDelete` (`mirror`)
- `DeleteTest.DeleteMappedFileFailsCannotDelete` (`mirror`)
- `DeleteTest.DeleteMappedFileRejectedDispositionAllowsOpenWhileHandleHeld`
  (`memfs`, `mirror`)
- `DeleteTest.DeleteOnCloseOnImageMappedFileFailsCannotDelete`
  (`memfs`, `mirror`)
- `DeleteTest.DispositionInfoExForceImageSectionCheck` (`mirror`)

### GAP-06: Maximum-Allowed Granted Access Not Narrowed

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`
- **Tracking Issue:**
  [#1424](https://github.com/dokan-dev/dokany/issues/1424)

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.1.2 (Open of an Existing File)][ms-fsa-open-existing] and
[`ZwCreateFile`][wdk-zwcreatefile], opening an existing file with
`MAXIMUM_ALLOWED` must grant only rights permitted by the object's DACL and
must strip `FILE_WRITE_DATA` and `FILE_APPEND_DATA` when
`FILE_ATTRIBUTE_READONLY` is set, with the narrowed effective mask reported by
`FileAccessInformation`.

**Observed Dokan Behavior:**
`EVENT_INFORMATION.Operation.Create` (`sys/public.h:332-335`) carries no
`GrantedAccess` field and `DokanCompleteCreate` (`sys/create.c`)
never updates `AccessState->PreviouslyGrantedAccess`, so neither `memfs` nor
`mirror` can narrow `MAXIMUM_ALLOWED` granted access to DACL-permitted rights
or strip write/append bits on read-only files. (All other `FILE_SUPERSEDE`,
`FILE_DELETE_ON_CLOSE`, read-only `FILE_APPEND_DATA`, and delete-pending parent
rules previously tracked here are now enforced in user mode by both `memfs` and
`mirror`.)

**Covered Tests:**

- `CreateOpenTest.MaximumAllowedGrantsEffectiveAccessAndQueriesFileAccessInfo`
  (`memfs`, `mirror`)
- `CreateOpenTest.MaximumAllowedReadOnlyRejectsWritableMappingAndNarrowsShare`
  (`memfs`, `mirror`)
- `SecurityAclTest.MaximumAllowedGrantsOnlyDaclPermittedRights`
  (`memfs`, `mirror`)

### GAP-07: Missing Write-Path Byte-Range Lock Enforcement

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`
- **Tracking Issue:**
  [#894](https://github.com/dokan-dev/dokany/issues/894)
  (see also `GAP-31` in `tests/driver_test/KNOWN_ISSUES.md`)

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.4 (Write) and 2.1.5.8 (Byte-Range Lock)][ms-fsa-events],
[`FsRtlCheckLockForWriteAccess`][wdk-check-write-lock], and
[`LockFileEx`][win32-lockfileex], both exclusive and shared byte-range locks
must block conflicting writes from other handles (and shared locks must block
writes even from the locking handle) with `STATUS_FILE_LOCK_CONFLICT`
(`ERROR_LOCK_VIOLATION`), tracked independently per stream.

**Observed Dokan Behavior:**
`DokanCommonLockControl` (`sys/lock.c`) stores kernel-mode locks in
`fcb->FileLock` via `FsRtlProcessFileLock`, and `DokanDispatchRead`
(`sys/read.c:223`) calls `FsRtlCheckLockForReadAccess`, but
`DokanDispatchWrite` (`sys/write.c`) never calls
`FsRtlCheckLockForWriteAccess`. As a result, `WriteFile` succeeds across
conflicting exclusive and shared locks on both main and alternate streams on
both `memfs` and `mirror`.

**Covered Tests:**

- `LocksOplocksTest.ExclusiveLockBlocksOverlappingWriteFromOtherHandle`
  (`memfs`, `mirror`)
- `LocksOplocksTest.SharedLocksBlockWritesOnAllHandles` (`memfs`, `mirror`)
- `LocksOplocksTest.ZeroLengthByteRangeLockBlocksStraddlingWrite`
  (`memfs`, `mirror`)
- `StreamsTest.StreamByteRangeLockBlocksConflictingWrite` (`memfs`, `mirror`)

### GAP-08: Mapped-View Coherence and No-Buffering Alignment

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`, `mirror_unc`

**NTFS Specification (Microsoft proof):**
Per [Reading and Writing From a File View][win32-file-view], regular
`WriteFile` calls and active `MapViewOfFile` views of the same file are
coherent through the Windows Cache Manager. Per
[File Buffering][win32-file-buffering], `FILE_FLAG_NO_BUFFERING` requires
sector-aligned offsets and transfer sizes (rejecting unaligned offsets or
lengths with `ERROR_INVALID_PARAMETER`) and memory buffer addresses satisfying
the volume's `FileAlignmentInformation` (`DeviceObject->AlignmentRequirement`)
mask.

**Observed Dokan Behavior:**
`DokanDispatchWrite` (`sys/write.c`) invokes `CcFlushCache` and
`CcPurgeCacheSection`—which cannot purge pages actively mapped into a user
address space—and forwards writes directly to user mode rather than updating
the Cache Manager via `CcCopyWrite`, leaving active mapped views stale. In the
reverse direction, `DokanDispatchRead` (`sys/read.c`) calls
`DokanFlushAndPurgeFcb(..., Purge=FALSE)` (`sys/fileinfo.c`, invoking
`CcFlushCache` with a null `IoStatus` block) and then reads from user mode
instead of reading through the Cache Manager; unflushed dirty writes made
through a `PAGE_READWRITE` mapped view are not pushed down and remain invisible
to `ReadFile` on both the mapped handle and concurrent handles. For
`FILE_FLAG_NO_BUFFERING`, Dokan reports `FILE_BYTE_ALIGNMENT` (`0`), which is
valid for a software virtual device (the suite's
`NoBufferingBufferAddressHonorsAlignmentRequirement` test gates buffer-address
rejection on `FileAlignmentInformation`), and `samples/dokan_mirror/`
(`mirror_operations.c` / `mirror_io.c`) now uses an aligned bounce buffer when
forwarding unaligned IPC buffers to a `FILE_NO_INTERMEDIATE_BUFFERING` backing
handle; however, on `mirror_unc`, MUP/`dokan3.sys` still accepts unaligned
`SetFilePointerEx` offsets instead of returning `ERROR_INVALID_PARAMETER`.

**Covered Tests:**

- `DataIoTest.MemoryMappedUnflushedViewWriteVisibleToReadFile`
  (`memfs`, `mirror`)
- `DataIoTest.MemoryMappedWriteFileVisibleInView` (`memfs`, `mirror`)
- `DataIoTest.NoBufferingUnalignedSeekOffsetRejected` (`mirror_unc`)

### GAP-09: Initial `AllocationSize` and Directory Read-Write Status

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`
- **Tracking Issue:**
  [#898](https://github.com/dokan-dev/dokany/issues/898)
  (initial `AllocationSize`)

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.1.1–2.1.5.1.2 (`AllocationSize`)][ms-fsa-open-existing],
[`ZwCreateFile`][wdk-zwcreatefile], and
[MS-FSA 2.1.5.3 / 2.1.5.4 (Read / Write)][ms-fsa-events], creating a file with
a non-zero `AllocationSize` preallocates space independently above `EndOfFile`,
and `ReadFile` / `WriteFile` on a directory handle fail with
`STATUS_INVALID_DEVICE_REQUEST` (`ERROR_INVALID_FUNCTION`) without modifying
the directory.

**Observed Dokan Behavior:**
Although the Dokan v3.0 `DOKAN_OPERATIONS` ABI (`dokan/dokan.h`) carries
NT-native `DOKAN_FILE_INFORMATION` (`ChangeTime`, independent
`AllocationSize`), atomic `SetFileBasicInformation`, and optional
`SetValidDataLength` (with central `SeManageVolumePrivilege` capture in
`dokan/create.c` and validation in `dokan/setfile.c`), and both `mirror`
(`samples/dokan_mirror/mirror_operations.c`) and `memfs`
(`samples/dokan_memfs/`) persist independent `ChangeTime` and `AllocationSize`
and implement `SetValidDataLength`, `CREATE_CONTEXT` (`sys/public.h:191-200`) /
`DOKAN_OPERATIONS::ZwCreateFile` still do not forward create-time
`Irp->Overlay.AllocationSize`. In addition, `DokanInitializeFcb`
(`sys/util/fcb.c:56`) still initializes `ValidDataLength` to `MAXLONGLONG`,
and `DokanDispatchRead` (`sys/read.c:142`) / `DokanDispatchWrite`
(`sys/write.c:75`) return `STATUS_INVALID_PARAMETER` instead of
`STATUS_INVALID_DEVICE_REQUEST` (`ERROR_INVALID_FUNCTION`) on directory
handles.

**Covered Tests:**

- `CreateOpenTest.NtCreateFileInitialAllocationSize` (`memfs`, `mirror`)
- `DataIoTest.ReadOnDirectoryHandleFailsInvalidFunction` (`memfs`, `mirror`)
- `DataIoTest.WriteOnDirectoryHandleFailsInvalidFunction` (`memfs`, `mirror`)

### GAP-11: Oplock Breaks, Batch Ordering, and Complete-If-Oplocked

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`
- **Tracking Issues:**
  [#1390](https://github.com/dokan-dev/dokany/issues/1390),
  [#1411](https://github.com/dokan-dev/dokany/issues/1411),
  [#1456](https://github.com/dokan-dev/dokany/issues/1456) (oplock break
  ordering, `FILE_COMPLETE_IF_OPLOCKED`, and parent-directory RH oplock breaks)

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.1.2 (Open of an Existing File)][ms-fsa-open-existing],
[MS-FSA 2.1.5.18 (Server Requests an Oplock)][ms-fsa-oplock], and
[`ZwCreateFile`][wdk-zwcreatefile], creating a child entry inside a directory
holding a Read-Handle (`RH`) oplock must break the parent directory's oplock,
conflicting opens (including `ShareMode = 0`) must break an existing Batch
oplock *before* share-access validation so the holder can acknowledge with
`FSCTL_OPBATCH_ACK_CLOSE_PENDING` and close cleanly, and opens specifying
`FILE_COMPLETE_IF_OPLOCKED` against a conflicting oplock must initiate an
oplock break and return `STATUS_OPLOCK_BREAK_IN_PROGRESS`. Per MS-FSA 2.1.5.8
and [`LockFileEx`][win32-lockfileex], acquiring a byte-range lock starting
within the file's allocation size must break a held shared Read (`R`) oplock to
`None`.

Similarly (verified against NTFS on Windows 10 build 19045 and Windows 11 build
26200), opening a file with `FILE_READ_ATTRIBUTES`, full sharing, and
`FILE_RESERVE_OPFILTER` while another handle is open must fail with
`STATUS_OPLOCK_NOT_GRANTED`, a conflicting `ShareMode = 0` open must break a
held legacy Filter oplock before returning `STATUS_SHARING_VIOLATION`, and
requesting a shared oplock (`Level 2`, `R`, or `RH`) while a byte-range lock is
held at an offset below the file's allocation size (including `>= 4096`) must
fail with `STATUS_OPLOCK_NOT_GRANTED`.

**Observed Dokan Behavior:**
`DokanDispatchCreate` (`sys/create.c`) checks oplocks only on the target
file's own FCB and never looks up or breaks an RH oplock held on the parent
directory FCB when creating a child file. For regular opens,
`DokanDispatchCreate` evaluates `DokanCheckShareAccess` (`IoCheckShareAccess`)
*before* calling `FsRtlCheckOplock`; on `STATUS_SHARING_VIOLATION`, it calls
only `FsRtlOplockBreakH` (`CACHE_HANDLE_LEVEL` oplocks) and never breaks a
legacy Batch oplock (`FSCTL_REQUEST_BATCH_OPLOCK`), so a conflicting
`ShareMode = 0` open fails immediately without signaling an oplock break. On
non-conflicting `FILE_COMPLETE_IF_OPLOCKED` opens (where both handles pass
`kShareAll`), `FsRtlCheckOplock` (`sys/create.c:1153`) *does* initiate the
break and returns `STATUS_OPLOCK_BREAK_IN_PROGRESS`, but `DokanDispatchCreate`
immediately overwrites `status` via
`FsRtlCheckOplockEx(..., OPLOCK_FLAG_OPLOCK_KEY_CHECK_ONLY, ...)`
(`sys/create.c:1178`), and `DokanCompleteCreate` (`sys/create.c:1311`)
completes the IRP with user-mode `EventInfo->Status` (`STATUS_SUCCESS`).
(Separately, when a sharing conflict *does* occur alongside
`FILE_COMPLETE_IF_OPLOCKED`, `sys/create.c:1021-1124` bypasses
`FsRtlOplockBreakH` and fails with `STATUS_SHARING_VIOLATION`.) Finally,
`DokanInitializeFcb` (`sys/util/fcb.c:61`) initializes
`AdvancedFCBHeader.AllocationSize` to `4096`, `DokanCompleteWrite`
(`sys/write.c:333-352`) updates only `FileSize` (never `AllocationSize`), and
`DokanCommonLockControl` (`sys/lock.c:67-72`) only invokes `DokanCheckOplock`
when `ByteOffset < AllocationSize`, so a byte-range lock at offset `>= 4096` on
a larger file skips the Read oplock break even while the FCB stays live (without
requiring FCB GC) unless a host minifilter first updates `AllocationSize` via
`FileStandardInformation` / `FileNetworkOpenInformation` / `FileAllInformation`
(`sys/fileinfo.c:224-271`) -- deferred to the kernel metadata cache (#1390,
#1411).

Three additional paths share these defects: `DokanDispatchCreate`
(`sys/create.c:978-980, 1187-1223`) handles only `FILE_OPEN_REQUIRING_OPLOCK`
and never checks `FILE_RESERVE_OPFILTER` (and
`samples/dokan_mirror/mirror_operations.c:221-224` strips
`FILE_RESERVE_OPFILTER` on backing opens), so contended
`FILE_RESERVE_OPFILTER` opens return `STATUS_SUCCESS`; the
`STATUS_SHARING_VIOLATION` branch (`sys/create.c:1021-1041`) invoking
`FsRtlOplockBreakH` likewise fails to break legacy Filter oplocks; and the
oplock-request path (`sys/fscontrol.c:207-208, 261-262`) calls
`FsRtlCheckLockForOplockRequest` with the same stale
`AdvancedFCBHeader.AllocationSize` initialized to `4096` (`sys/util/fcb.c:61`),
never updated by `DokanCompleteWrite` (`sys/write.c:333-352`), and refreshed
only by `DokanCompleteQueryInformation` (`sys/fileinfo.c:240-271`), allowing
shared oplock requests to succeed over locks at offset `>= 4096` unless a host
minifilter queries file size first.

**Covered Tests:**

- `LocksOplocksTest.ByteRangeLockAbove4KiBBreaksReadOplock`
  (`memfs`, `mirror`, `allow_xpass`)
- `LocksOplocksTest.DirectoryOplockBreaksOnChildCreate` (`memfs`, `mirror`)
- `LocksOplocksTest.FilterOplockBrokenByShareConflictOpen` (`memfs`, `mirror`)
- `LocksOplocksTest.OplockCompleteIfOplockedFlag` (`memfs`, `mirror`)
- `LocksOplocksTest.OplockOpbatchAckClosePendingReleasesOpener`
  (`memfs`, `mirror`)
- `LocksOplocksTest.OplockRequestRejectedWhileByteRangeLockAbove4KiBHeld`
  (`memfs`, `mirror`, `allow_xpass`)
- `LocksOplocksTest.ReserveOpfilterRejectedWhenAnotherHandleOpen`
  (`memfs`, `mirror`)

### GAP-12: Directory Enumeration Classes, Wildcards, and Ex Flags

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`
- **Tracking Issue:**
  [#1158](https://github.com/dokan-dev/dokany/issues/1158)
  (`SL_RESTART_SCAN` pattern rebinding)

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.6 (Directory Query)][ms-fsa-events],
[MS-FSA 2.1.4.4 (Wildcard Expression Matching)][ms-fsa-wildcard],
[MS-FSCC 2.4 (`File Information Classes`)][ms-fscc-fileinfo], and
[`NtQueryDirectoryFileEx`][wdk-querydir-ex], directory enumeration must reject
regular-file handles with `STATUS_INVALID_PARAMETER`, populate real 64-bit and
128-bit `FileId` values across directory ID info classes, match `?`, `DOS_QM`
(`'>'`), and `DOS_DOT` (`'"'`) wildcards per NTFS rules without reading past
the string terminator, honor `SL_RETURN_SINGLE_ENTRY` (`0x02`) with
`SL_NO_CURSOR_UPDATE` (`0x10`) by reading from the start (or matching a
transient `FileName`) without updating the scan cursor, evaluate a new
`FileName` pattern (literal, wildcard, or match-all) supplied with
`SL_RESTART_SCAN` (`0x01`) either after exhaustion or mid-scan, return
`STATUS_NO_MORE_FILES` (not `STATUS_NO_SUCH_FILE`) on subsequent or restarted
empty queries, fill every remaining byte (including an odd trailing byte) on
`STATUS_BUFFER_OVERFLOW`, and reject literal `.` and `..` search patterns with
`STATUS_OBJECT_NAME_INVALID`.

**Observed Dokan Behavior:**
`dokan/directory.c` (`DokanWriteDirectoryEntry`) and
`samples/dokan_mirror/mirror_operations.c` (`MirrorFindFiles`, via
`NtQueryDirectoryFile` with `FileIdExtdBothDirectoryInformation` /
`FileIdBothDirectoryInformation`) populate 64-bit `FileId` and 128-bit
`FILE_ID_128` values across both `memfs` and `mirror`. However,
`DokanQueryDirectory` and `DokanCompleteDirectoryControl`
(`sys/directory.c:118-149, 172-179, 299`) ignore `SL_NO_CURSOR_UPDATE` (`0x10`)
alongside `SL_RETURN_SINGLE_ENTRY` (`0x02`) (unconditionally advancing
`ccb->Context`), ignore a new `QueryDirectory.FileName` pattern whenever
`initial == FALSE` including with `SL_RESTART_SCAN` (replaying the prior scan
instead of evaluating the new pattern, tracked in #1158), and copy literal `.`
and `..` patterns into `ccb->SearchPattern` without rejecting them (matched by
`AddMissingCurrentAndParentFolder` at `dokan/directory.c:356-359` and
`FilterDirectoryList` at `dokan/directory.c:443` via `DokanIsNameInExpression`
at `dokan/directory.c:832`). In `dokan/directory.c`, `MatchFiles` returns
`STATUS_NO_SUCH_FILE` whenever `entryCount == 0` and `startIndex == 0`
(`dokan/directory.c:328-330`) instead of `STATUS_NO_MORE_FILES` on non-initial
or restarted empty queries, and masks `avail` down to an even `sizeof(WCHAR)`
multiple on `STATUS_BUFFER_OVERFLOW` (`dokan/directory.c:280-289`) instead of
filling the final odd byte.

**Covered Tests:**

<!-- markdownlint-disable MD013 -->

- `DirEnumTest.NtQueryDirectoryBufferOverflowOddLengthFillsAllBytes`
  (`memfs`, `mirror`)
- `DirEnumTest.NtQueryDirectoryFileExNoCursorUpdateKeepsCursor`
  (`memfs`, `mirror`)
- `DirEnumTest.NtQueryDirectoryFileExNoCursorUpdateWithTransientPattern`
  (`memfs`, `mirror`)
- `DirEnumTest.NtQueryDirectoryLiteralDotAndDotDotFailInvalid`
  (`memfs`, `mirror`)
- `DirEnumTest.NtQueryDirectoryRestartScanReplacesWildcardAndMidScanPattern`
  (`memfs`, `mirror`)
- `DirEnumTest.NtQueryDirectoryRestartScanWithNewPattern` (`memfs`, `mirror`)
- `DirEnumTest.NtQueryDirectoryRestartScanWithUnmatchedPatternReturnsNoMoreFiles`
  (`memfs`, `mirror`)
- `DirEnumTest.NtQueryDirectorySubsequentEmptyQueryReturnsNoMoreFiles`
  (`memfs`, `mirror`)

<!-- markdownlint-enable MD013 -->

### GAP-13: File Info Queries, Change Notify, and Mount Manager

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`, `mirror_unc`
- **Tracking Issues:**
  [#1175](https://github.com/dokan-dev/dokany/issues/1175),
  [#1333](https://github.com/dokan-dev/dokany/issues/1333),
  [#1411](https://github.com/dokan-dev/dokany/issues/1411),
  [#1555](https://github.com/dokan-dev/dokany/issues/1555)
  (related: [#899](https://github.com/dokan-dev/dokany/issues/899); see also
  `GAP-15` in `tests/driver_test/KNOWN_ISSUES.md`)

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.12.3 (`FileAllInformation`)][ms-fsa-allinfo],
[MS-FSA 2.1.5.12.30 (`FileNormalizedNameInformation`)][ms-fsa-normname],
[MS-FSCC 2.4 (`FileStandardLinkInformation`)][ms-fscc-fileinfo],
[MS-FSCC 2.7 (`Directory Change Notifications`)][ms-fscc-notify],
[`ReadDirectoryChangesExW`][win32-rdc-ex], and
[`GetFinalPathNameByHandleW`][win32-finalpath], `FileAllInformation` populates
granted access and file mode, `FileNormalizedNameInformation` returns
canonical on-disk casing, `FileStandardLinkInformation.DeletePending` reflects
active delete disposition across handles, file-size growth emits
`FILE_NOTIFY_CHANGE_SIZE`, `ReadDirectoryChangesExW` delivers extended records,
and volume-registered mounts resolve DOS and volume-GUID paths (including on
alternate data stream handles). In addition, no-op size sets emit no
`FILE_NOTIFY_CHANGE_SIZE`, `FileEndOfFileInformation` changes also emit
`FILE_NOTIFY_CHANGE_LAST_WRITE`, same-directory renames on case-insensitive
volumes emit `RENAMED_OLD_NAME`/`RENAMED_NEW_NAME` regardless of parent-path
casing (with canonical on-disk casing in `RENAMED_OLD_NAME` even when renamed
via a non-canonical source path), alternate-stream growth emits
`FILE_NOTIFY_CHANGE_STREAM_SIZE`, and `FileStatInformation` /
`FileStatLxInformation` report `EffectiveAccess` from the current security
descriptor (including `0` when a non-owner has all access denied).

**Observed Dokan Behavior:**
`DokanCompleteQueryInformation` (`sys/fileinfo.c:216-252`) runs `RtlZeroMemory`
and overwrites the entire `FILE_ALL_INFORMATION` buffer from user mode,
refilling only `Position`, `DeletePending`, and `Name`—wiping the
I/O-manager-prefilled `AccessInformation` and `ModeInformation` fields (unlike
FastFAT/NTFS, which skip those sub-structs). `DokanDispatchQueryInformation`
(`sys/fileinfo.c`) routes `FileNormalizedNameInformation` to
`FillNameInformation`, returning `Fcb->FileName` in caller casing rather than
canonical on-disk casing (including for alternate data streams), and
`DokanCompleteQueryInformation`
(`sys/fileinfo.c:224-276`) omits `FileStandardLinkInformation` (class 54) from
its `DokanFCBIsPendingDeletion(fcb)` overwrite while
`DokanFillFileStandardLinkInfo` (`dokan/fileinfo.c:314`) hardcodes
`DeletePending = FALSE` (tracked in #1411). `dokan3.sys` does not complete
pending `ReadDirectoryChangesW` watches when the watched directory becomes
delete-pending, `DokanInitializeFcb` (`sys/util/fcb.c:62`) initializes
`AdvancedFCBHeader.FileSize` to `4096` so `DokanCompleteWrite`
(`sys/write.c:335-352`) suppresses `FILE_NOTIFY_CHANGE_SIZE` (and
`FILE_NOTIFY_CHANGE_STREAM_SIZE`, remapped by `DokanNotifyReportChangeForVcb` at
`sys/dokan.c:540-541`) on sub-4 KiB file and alternate-stream growth unless a
host minifilter first updates `FileSize` via `FileStandardInformation`
(`sys/fileinfo.c:253-271`, tracked in #1555), `DokanCompleteSetInformation`
(`sys/fileinfo.c:977-980, 988-991`) unconditionally emits
`FILE_NOTIFY_CHANGE_SIZE` on `FileAllocationInformation` and
`FileEndOfFileInformation` even when the size is unchanged and omits
`FILE_NOTIFY_CHANGE_LAST_WRITE` when `FileEndOfFileInformation` changes EOF,
`IsInSameDirectory` (`sys/fileinfo.c:870-885`) compares parent directory
prefixes case-sensitively so same-directory renames whose destination path
differs only in parent casing emit `FILE_ACTION_REMOVED` / `FILE_ACTION_ADDED`
instead of `FILE_ACTION_RENAMED_OLD_NAME` / `FILE_ACTION_RENAMED_NEW_NAME`,
`DokanCompleteSetInformation` (`sys/fileinfo.c:981-987`) unconditionally fires
all four basic-info notify filters
(`ATTRIBUTES | LAST_WRITE | LAST_ACCESS | CREATION`) on every
`FileBasicInformation` set (tracked in #1175), `DokanCompleteWrite`
(`sys/write.c:354`) sets `DOKAN_FILE_CHANGE_LAST_WRITE` without
`DokanDispatchCleanup` (`sys/cleanup.c:147-150`) ever clearing it (emitting
spurious `FILE_ACTION_MODIFIED` notifications on subsequent read-only closes
while the FCB stays live, tracked in #1333), and `DokanDispatchDirectoryControl`
(`sys/directory.c:43-51`) does not handle `IRP_MN_NOTIFY_CHANGE_DIRECTORY_EX`,
failing `ReadDirectoryChangesExW` (both `ReadDirectoryNotifyExtendedInformation`
and `ReadDirectoryNotifyFullInformation`) with `STATUS_INVALID_PARAMETER`. In
addition, `DokanCompleteCreate` (`sys/create.c:1357-1366`) emits notifications
only when `IoStatus.Information == FILE_CREATED` (omitting
`FILE_ACTION_MODIFIED` on `FILE_OVERWRITTEN` via `CREATE_ALWAYS` and
`FILE_SUPERSEDED` via `FILE_SUPERSEDE`), `DokanCompleteSetInformation`
(`sys/fileinfo.c:995-1017`) omits `FILE_ACTION_REMOVED` for a displaced target
on both same-directory and cross-directory replace renames,
`DokanCompleteSetInformation` (`sys/fileinfo.c:1021-1023`) emits
`FILE_NOTIFY_CHANGE_SIZE` on `FileValidDataLengthInformation` even when
`EndOfFile` is unchanged (whereas NTFS stays silent), and alternate-stream
renames route through `DokanNotifyReportChangeForVcb` (`sys/dokan.c:519-548`,
called from `DokanNotifyReportChange0`), which
maps them to `FILE_NOTIFY_CHANGE_STREAM_NAME` with unconverted
`FILE_ACTION_RENAMED_OLD_NAME`/`FILE_ACTION_RENAMED_NEW_NAME` actions and clears
non-stream filter bits instead of NTFS's `FILE_ACTION_MODIFIED` (`LAST_WRITE`)
on the host file and `FILE_ACTION_MODIFIED_STREAM` (`STREAM_WRITE`) on the
renamed stream. For case-only renames opened with a differently cased
source path, `DokanCompleteSetInformation` (`sys/fileinfo.c`) passes
caller-cased `fcb->FileName` into `FILE_ACTION_RENAMED_OLD_NAME` instead of the
canonical on-disk name. For `FileStatInformation` / `FileStatLxInformation`,
`DokanResolveEffectiveAccess` (`dokan/fileinfo.c`) treats `EffectiveAccess == 0`
as an unpopulated sentinel and substitutes `FILE_ALL_ACCESS`, while `memfs`
(`samples/dokan_memfs/filenode.cpp`) ORs the handle's open-time `granted_access`
into `EffectiveAccess`, keeping stale rights after a DACL downgrade and
preventing a `0` mask on a non-owner deny-all file (related to #899, which
tracks remaining `FileStatInformation` query-by-name and
`GUID_ECP_QUERY_ON_CREATE` support). Finally,
non-Mount-Manager mounts (`/o` omitted) do not register with Mount Manager,
failing `GetFinalPathNameByHandleW(VOLUME_NAME_DOS)` on both base files and
alternate data streams (passing on `mirror_mntmgr` and
`mirror_removable_mntmgr`).

**Covered Tests:**

<!-- markdownlint-disable MD013 -->

- `InfoQueriesTest.GetFinalPathNameByHandleWFormats` (`mirror` without `/o`)
- `InfoQueriesTest.NtQueryFileAllInfoAccessModeAlignment` (`memfs`, `mirror`)
- `InfoQueriesTest.NtQueryFileNormalizedNameInfo`
  (`memfs`, `mirror` without `mirror_unc`; `mirror_unc`, `os_min_build: 17763`)
- `InfoQueriesTest.NtQueryFileStandardLinkInfoDeletePending` (`memfs`, `mirror`)
- `InfoQueriesTest.NtQueryFileStatEffectiveAccessOpenHandleAfterDaclDowngrade`
  (`memfs`)
- `InfoQueriesTest.NtQueryFileStatEffectiveAccessZeroOnNonOwnerDenyDacl`
  (`memfs`, `mirror`)
- `InfoQueriesTest.ReadDirectoryChangesBasicInfoFilterIsolation`
  (`memfs`, `mirror`)
- `InfoQueriesTest.ReadDirectoryChangesCaseOnlyRenameWrongSourceCase`
  (`memfs`, `mirror` without `mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesCrossDirRenameReplaceExistingTarget`
  (`memfs`, `mirror` without `mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesExExtendedInfo` (`memfs`, `mirror`)
- `InfoQueriesTest.ReadDirectoryChangesExFullInfo` (`memfs`, `mirror`)
- `InfoQueriesTest.ReadDirectoryChangesNoOpBasicInfoSilent` (`memfs`, `mirror`)
- `InfoQueriesTest.ReadDirectoryChangesNoOpSetSizeSilent` (`memfs`, `mirror`)
- `InfoQueriesTest.ReadDirectoryChangesOverwriteAndSupersede`
  (`memfs`, `mirror`)
- `InfoQueriesTest.ReadDirectoryChangesReadOnlyCloseAfterWriteNoSpuriousNotify`
  (`memfs`, `mirror`)
- `InfoQueriesTest.ReadDirectoryChangesRenameReplaceExistingTarget`
  (`memfs`, `mirror` without `mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesSameDirRenameDifferentParentCase`
  (`memfs`, `mirror` without `mirror_unc`)
- `InfoQueriesTest.ReadDirectoryChangesSetEndOfFileEmitsLastWrite`
  (`memfs`, `mirror`)
- `InfoQueriesTest.ReadDirectoryChangesSetValidDataLengthNoSizeNotify`
  (`memfs`, `mirror`)
- `InfoQueriesTest.ReadDirectoryChangesSizeFilter`
  (`memfs`, `mirror`, `allow_xpass`)
- `InfoQueriesTest.ReadDirectoryChangesStreamRename` (`memfs`, `mirror`)
- `InfoQueriesTest.ReadDirectoryChangesStreamSizeFilterSubCluster`
  (`memfs`, `mirror`, `allow_xpass`)
- `InfoQueriesTest.ReadDirectoryChangesWatchedDirectoryDeletePendingCompletesWatch`
  (`memfs`, `mirror`)
- `StreamsTest.StreamGetFinalPathNameDos` (`mirror` without `/o`)
- `StreamsTest.StreamNormalizedNameReturnsStoredCasing`
  (`memfs`, `mirror` without `mirror_unc`; `mirror_unc`, `os_min_build: 17763`)

<!-- markdownlint-enable MD013 -->

### GAP-14: Trailing Backslash on Regular Files

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [Naming Files, Paths, and Namespaces][win32-naming] and
[MS-FSA 2.1.5.1 (Open of a File)][ms-fsa-events], opening a regular file with
a trailing backslash fails (`STATUS_OBJECT_NAME_INVALID` /
`STATUS_NOT_A_DIRECTORY`).

**Observed Dokan Behavior:**
`DokanDispatchCreate` (`sys/create.c:560-565`) unconditionally strips a
trailing `\` from `fileObject->FileName` before forwarding to userland or
checking whether the target is a directory, allowing regular files to be opened
or created with a trailing backslash on both `memfs` and `mirror`. Similarly,
`PopulateRenameEventInformations` (`sys/fileinfo.c:522-526`) strips trailing
`\` characters unconditionally from `FileRenameInformation.FileName`, accepting
simple same-directory (`RootDirectory == NULL`) regular-file renames ending in
`\` instead of returning `STATUS_OBJECT_NAME_INVALID` (verified against NTFS on
Windows 10 build 19045 and Windows 11 build 26200, where `MoveFileExW` and
`RootDirectory`-relative targets accept a trailing `\` while bare
same-directory targets fail `STATUS_OBJECT_NAME_INVALID`). (Verbatim
long paths, 255-character components and stream names, trailing dots/spaces,
and literal DOS device names now pass on `mirror` via verbatim NT `\??\...`
paths and direct `NtCreateFile` calls in `samples/dokan_mirror/`
(`mirror_path.c` / `mirror_operations.c`).)

**Covered Tests:**

- `CreateOpenTest.TrailingBackslashOnFileFailsNotADirectory` (`memfs`, `mirror`)
- `NamingPathsTest.TrailingBackslashOnRegularFileFails` (`memfs`, `mirror`)
- `RenameMoveTest.RenameRegularFileBareTrailingBackslashFails`
  (`memfs`, `mirror`)

### GAP-21: POSIX Delete, Rename, and Extended Disposition Flags

- **Severity:** Unimplemented NTFS Feature
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.15.4 (`FileDispositionInformationEx`)][ms-fsa-disp-ex],
[`FILE_DISPOSITION_INFORMATION_EX`][wdk-disp-ex], and
[`FILE_RENAME_INFORMATION`][wdk-rename-info], Windows 10+ NTFS supports
`FILE_DISPOSITION_POSIX_SEMANTICS` (immediate namespace unlink while handles
or, on Windows 11 24H2+, data-mapped views remain open),
`FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE`, rejecting
`FILE_DISPOSITION_ON_CLOSE` on non-delete-on-close handles with
`STATUS_NOT_SUPPORTED`, and `FileRenameInformationEx` flags
`FILE_RENAME_POSIX_SEMANTICS` (including replacing open data-mapped targets on
Windows 10 1809+) and `FILE_RENAME_IGNORE_READONLY_ATTRIBUTE`.

**Observed Dokan Behavior:**
`DokanDispatchSetInformation` (`sys/fileinfo.c:641-651`) extracts only
`FILE_DISPOSITION_DELETE` and short-circuits matching states to
`STATUS_SUCCESS` (so
`FILE_DISPOSITION_DO_NOT_DELETE | FILE_DISPOSITION_ON_CLOSE` returns
`STATUS_SUCCESS` without clearing `DOKAN_DELETE_ON_CLOSE` from the CCB), and
neither it nor `DokanSetDispositionInformation` (`dokan/setfile.c:29-32,
116-124`) rejects `FILE_DISPOSITION_DELETE | FILE_DISPOSITION_ON_CLOSE` on
handles opened without `FILE_DELETE_ON_CLOSE` (on `mirror`,
`MirrorSetDispositionOnHandle` at `samples/dokan_mirror/mirror_io.c:190-207`
also catches `STATUS_NOT_SUPPORTED` via `MirrorIsUnsupportedInfoClassStatus` at
lines 97-108 and retries with legacy `FileDispositionInformation`; both kernel
and DLL also ignore `POSIX_SEMANTICS`). Both
`DokanSetDispositionInformation` and `MirrorSetFileDisposition`
(`samples/dokan_mirror/mirror_operations.c`, via
`FileDispositionInformationEx`) now honor
`FILE_DISPOSITION_IGNORE_READONLY_ATTRIBUTE` (resolving
`DispositionInfoExIgnoreReadOnly` on both `memfs` and `mirror`), but on Windows
11 24H2+ (build `>= 26100`), `DeleteFileW` uses POSIX unlink on data-mapped
files, which still fails `ERROR_ACCESS_DENIED` on both `memfs` and `mirror`.
Likewise, although `PopulateRenameEventInformations` (`sys/fileinfo.c`) copies
the full 32-bit `Flags` for `FileRenameInformationEx` and
`DokanSetRenameInformation` (`dokan/setfile.c`) forwards `RenameFlags` to
`DOKAN_OPERATIONS::MoveFile`, `dokan3.sys` still lacks POSIX/extended kernel
rename handling, and `MirrorMoveFile`
(`samples/dokan_mirror/mirror_operations.c`) uses legacy `FileRenameInformation`
(class 10) with `FILE_RENAME_REPLACE_IF_EXISTS` only without forwarding
`FILE_RENAME_IGNORE_READONLY_ATTRIBUTE` via `FileRenameInformationEx`. On
`memfs`, `fs_filenodes::move` (`samples/dokan_memfs/filenodes_move.cpp`) rejects
`FILE_RENAME_POSIX_SEMANTICS` with `STATUS_NOT_SUPPORTED` (since
`FILE_SUPPORTS_POSIX_UNLINK_RENAME` is not advertised) and does not yet
implement `FILE_RENAME_IGNORE_READONLY_ATTRIBUTE`.

**Covered Tests:**

- `DeleteTest.DeleteFileWOnMappedFilePosixUnlinksOnWin11_24H2`
  (`memfs`, `mirror`)
- `DeleteTest.DeleteFileWhileOpenPosix` (`memfs`, `mirror`)
- `DeleteTest.DispositionInfoExOnCloseClearsDeleteOnClose` (`memfs`, `mirror`)
- `DeleteTest.DispositionInfoExOnCloseRejectedWithoutDeleteOnClose`
  (`memfs`, `mirror`)
- `DeleteTest.DispositionInfoExPosixOnEmptyDirectory` (`memfs`, `mirror`)
- `DeleteTest.DispositionInfoExPosixUnlinkAndReuseName` (`memfs`, `mirror`)
- `RenameMoveTest.FileRenameInfoExIgnoreReadOnlyTarget` (`memfs`, `mirror`)
- `RenameMoveTest.FileRenameInfoExPosixReplaceOpenTarget` (`memfs`, `mirror`)
- `RenameMoveTest.PosixRenameOntoDeletePendingTargetFailsDeletePending`
  (`memfs`, `mirror`)
- `RenameMoveTest.PosixRenameReplaceChainOverOpenHandlesAndCreates`
  (`memfs`, `mirror`)
- `RenameMoveTest.PosixRenameReplacesDataMappedTarget` (`memfs`, `mirror`)
- `StreamsTest.PosixDeleteFileWhileStreamHandleOpenUnlinksName`
  (`memfs`, `mirror`)

### GAP-22: Reparse Points, Symbolic Links, and Junctions

- **Severity:** Unimplemented NTFS Feature
- **Affected Targets:** `memfs`, `mirror`
- **Tracking Issues:**
  [#343](https://github.com/dokan-dev/dokany/issues/343),
  [#716](https://github.com/dokan-dev/dokany/issues/716) (directory reparse-tag
  reporting in `EaSize` / `dwReserved0`)

**NTFS Specification (Microsoft proof):**
Per [Reparse Points][win32-reparse],
[MS-FSA 2.1.5.10 (`FSCTL_SET_REPARSE_POINT` / `GET` / `DELETE`)][ms-fsa-events],
and [MS-FSCC 2.3 (`FSCTLs`)][ms-fscc-fsctl], NTFS supports setting, querying,
and deleting reparse points (symbolic links, directory junctions, and custom
GUID tags, rejecting tag/GUID mismatches), returns `STATUS_REPARSE` during
path resolution (including intermediate component traversal, chained symlinks,
`FILE_FLAG_OPEN_REPARSE_POINT`, and loop detection), and reports reparse tags
in Win32 `FindFirstFileW` (`WIN32_FIND_DATAW::dwReserved0`),
`FileAttributeTagInformation`, `EaSize` for `FileFullDirectoryInformation` /
`FileBothDirectoryInformation` / `FileIdFullDirectoryInformation` /
`FileIdBothDirectoryInformation`, and `ReparsePointTag` for
`FileIdExtdDirectoryInformation` / `FileIdExtdBothDirectoryInformation`.

**Observed Dokan Behavior:**
`DokanVolumeUserFsRequest` (`sys/fscontrol.c`) hardcodes
`STATUS_NOT_A_REPARSE_POINT` for `FSCTL_GET_REPARSE_POINT` and returns
`STATUS_INVALID_DEVICE_REQUEST` (`ERROR_INVALID_FUNCTION`) for
`FSCTL_SET_REPARSE_POINT` and `FSCTL_DELETE_REPARSE_POINT`. While
`DokanFillFileAttributeTagInfo` (`dokan/fileinfo.c`),
`DokanWriteDirectoryEntry` (`dokan/directory.c`), and
`samples/dokan_mirror/mirror_operations.c` populate and forward
`DOKAN_FILE_INFORMATION::ReparseTag` and `DOKAN_FIND_DATA::ReparseTag` for
`FileAttributeTagInformation` and `FileIdExtd*` directory queries, `memfs`
still leaves `ReparseTag = 0`, `DokanWriteDirectoryEntry` leaves `EaSize`
zero-initialized across `FileFull*`, `FileBoth*`, `FileIdFull*`, and
`FileIdBoth*` (used by Win32 `FindFirstFileW` to populate `dwReserved0`),
and `sys/create.c` has no `STATUS_REPARSE` dispatch path.

**Covered Tests:**

- `DirEnumTest.FileIdExtdDirectoryInfoReportsReparseTag` (`memfs`, `mirror`)
- `DirEnumTest.NtQueryDirectoryInfoClassesReportReparseTagInEaSize`
  (`memfs`, `mirror`)
- `InfoQueriesTest.NtQueryFileAttributeTagJunctionReparsePoint`
  (`memfs`, `mirror`)
- `LinksReparseTest.BrokenSymlinkOpenFailsAndOpenReparsePointSucceeds`
  (`memfs`, `mirror`)
- `LinksReparseTest.ChainedSymlinkToJunctionIntermediateTraversal`
  (`memfs`, `mirror`)
- `LinksReparseTest.ChainedSymlinksAndIntermediateComponentTraversal`
  (`memfs`, `mirror`)
- `LinksReparseTest.CustomApplicationReparseTagRoundTrip` (`memfs`, `mirror`)
- `LinksReparseTest.DeleteReparsePointWithMismatchedGuidFails`
  (`memfs`, `mirror`)
- `LinksReparseTest.DeleteReparsePointWithMismatchedTagFails`
  (`memfs`, `mirror`)
- `LinksReparseTest.DirectoryJunctionCreateFollowAndRemove` (`memfs`, `mirror`)
- `LinksReparseTest.DirectorySymlinkFollowAndRemove` (`memfs`, `mirror`)
- `LinksReparseTest.DirectorySymlinkToFileFailsDirectoryOpen`
  (`memfs`, `mirror`)
- `LinksReparseTest.FileSymlinkFollowAndOpenReparsePoint` (`memfs`, `mirror`)
- `LinksReparseTest.FileSymlinkToAlternateDataStream` (`memfs`, `mirror`)
- `LinksReparseTest.FileSymlinkToDirectoryFailsDataOpen` (`memfs`, `mirror`)
- `LinksReparseTest.FindFilesReportsReparseTagInReserved0` (`memfs`, `mirror`)
- `LinksReparseTest.FindFilesReportsSymlinkReparseTagInReserved0`
  (`memfs`, `mirror`)
- `LinksReparseTest.GetAndDeleteReparsePointFsctl` (`memfs`, `mirror`)
- `LinksReparseTest.GetReparsePointSmallBufferFailsMoreData` (`memfs`, `mirror`)
- `LinksReparseTest.JunctionIntermediateComponentTraversal` (`memfs`, `mirror`)
- `LinksReparseTest.JunctionOnNonEmptyDirectoryFailsNotEmpty`
  (`memfs`, `mirror`)
- `LinksReparseTest.RelativeSymlinkResolution` (`memfs`, `mirror`)
- `LinksReparseTest.RemoveJunctionPointingToNonEmptyDirectorySucceeds`
  (`memfs`, `mirror`)
- `LinksReparseTest.RenameSymlinkRenamesLinkNotTargetAndIndependentMetadata`
  (`memfs`, `mirror`)
- `LinksReparseTest.ReparseDataAtMaximumSizeRoundTrips` (`memfs`, `mirror`)
- `LinksReparseTest.ReparseDataOverMaximumSizeFailsInvalidReparseData`
  (`memfs`, `mirror`)
- `LinksReparseTest.ReparsePointMatchingTagAndGuidUpdatesAndDeletes`
  (`memfs`, `mirror`)
- `LinksReparseTest.SetReparsePointWithMismatchedGuidFails` (`memfs`, `mirror`)
- `LinksReparseTest.SetReparsePointWithMismatchedTagFails` (`memfs`, `mirror`)
- `LinksReparseTest.SymlinkLoopDetectedAsCantResolveFilename`
  (`memfs`, `mirror`)

### GAP-23: Hard Links (`FileLinkInformation`) and Enumeration

- **Severity:** Unimplemented NTFS Feature
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [Hard Links and Junctions][win32-hardlinks] and
[MS-FSA 2.1.5.15.7 (`FileLinkInformation`)][ms-fsa-link], NTFS allows
multiple directory entries to reference a single file record (sharing data,
`FileIndex`, metadata, and alternate streams while tracking `NumberOfLinks`,
supporting links to read-only files and renaming one link onto a sibling),
rejects hard links on directories with `STATUS_FILE_IS_A_DIRECTORY` /
`ERROR_ACCESS_DENIED`, and enumerates links via `FileHardLinkInformation`.

**Observed Dokan Behavior:**
`DispatchSetInformation` (`dokan/setfile.c`) and
`DokanEndDispatchGetFileInformation` (`dokan/fileinfo.c`) do not handle
`FileLinkInformation`, `FileLinkInformationEx`, or `FileHardLinkInformation`,
returning `STATUS_INVALID_PARAMETER` (`ERROR_INVALID_PARAMETER`), and
`DOKAN_OPERATIONS` defines no hard-link callback.

**Covered Tests:**

- `DeleteTest.DeleteOnCloseThroughHardLinkRemovesOnlyThatLink`
  (`memfs`, `mirror`)
- `DeleteTest.HardLinkLegacyDeletePreservesOtherLink` (`memfs`, `mirror`)
- `DeleteTest.HardLinkPosixUnlinkPreservesOtherLink` (`memfs`, `mirror`)
- `LinksReparseTest.FileHardLinkInformationListsAllLinks` (`memfs`, `mirror`)
- `LinksReparseTest.HardLinkCountLimitFailsTooManyLinks` (`memfs`, `mirror`)
- `LinksReparseTest.HardLinkCreateSharedDataAndFileIndex` (`memfs`, `mirror`)
- `LinksReparseTest.HardLinkFileNameEnumeration` (`memfs`, `mirror`)
- `LinksReparseTest.HardLinkOnDirectoryFailsAccessDenied` (`memfs`, `mirror`)
- `LinksReparseTest.HardLinkOnReadOnlyFile` (`memfs`, `mirror`)
- `LinksReparseTest.HardLinkOverExistingFileFailsAlreadyExists`
  (`memfs`, `mirror`)
- `LinksReparseTest.HardLinkRenameOneLinkPreservesOtherLinks`
  (`memfs`, `mirror`)
- `LinksReparseTest.HardLinkSharedMetadataAndUnlink` (`memfs`, `mirror`)
- `LinksReparseTest.HardLinkSharesAlternateDataStreams` (`memfs`, `mirror`)
- `LinksReparseTest.LinkInfoExPosixReplacesOpenTarget` (`memfs`, `mirror`)
- `RenameMoveTest.RenameHardLinkOntoSiblingHardLink` (`memfs`, `mirror`)
- `TimestampsAttrsTest.HardLinkCreationUpdatesChangeTimeNotLastWriteTime`
  (`memfs`, `mirror`)

### GAP-24: Sparse Files and Zero-Data Deallocation

- **Severity:** Unimplemented NTFS Feature
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [Sparse Files][win32-sparse],
[MS-FSA 2.1.5.10 (`FSCTL_SET_SPARSE` / `FSCTL_SET_ZERO_DATA` /
`FSCTL_QUERY_ALLOCATED_RANGES`)][ms-fsa-events], and
[MS-FSCC 2.3 (`FSCTLs`)][ms-fscc-fsctl], NTFS tracks
`FILE_ATTRIBUTE_SPARSE_FILE` per stream (which cannot be cleared via
`SetFileAttributesW`; on Windows 8+ NTFS, `FSCTL_SET_SPARSE` with
`SetSparse = FALSE` clears the flag by allocating/materializing any sparse
holes while preserving data), zeroes ranges on both sparse and non-sparse files
via `FSCTL_SET_ZERO_DATA` (including sub-cluster ranges and 64-bit offsets over
4 GiB), deallocates sparse holes, and enumerates allocated extents via
`FSCTL_QUERY_ALLOCATED_RANGES` (including paginated small-buffer queries).

**Observed Dokan Behavior:**
`DokanVolumeUserFsRequest` (`sys/fscontrol.c`) implements none of
`FSCTL_SET_SPARSE`, `FSCTL_SET_ZERO_DATA`, or `FSCTL_QUERY_ALLOCATED_RANGES`,
falling through to `STATUS_INVALID_DEVICE_REQUEST` (`ERROR_INVALID_FUNCTION`),
and `DOKAN_OPERATIONS` exposes no generic FSCTL callback.

**Covered Tests:**

- `DataIoTest.QueryAllocatedRangesNegativeRangeFailsInvalidParameter`
  (`memfs`, `mirror`)
- `DataIoTest.QueryAllocatedRangesOnNonSparseFileReportsWholeFile`
  (`memfs`, `mirror`)
- `DataIoTest.SetZeroDataInvalidRangeFailsInvalidParameter` (`memfs`, `mirror`)
- `DataIoTest.SetZeroDataOnNonSparseFileZeroesWithoutSettingSparse`
  (`memfs`, `mirror`)
- `DataIoTest.SetZeroDataPastEofDoesNotExtendFile` (`memfs`, `mirror`)
- `DataIoTest.SparseClearFlagWithHoleSucceedsAndPreservesData`
  (`memfs`, `mirror`)
- `DataIoTest.SparseExtendWithSetEndOfFileLeavesHoleUnallocated`
  (`memfs`, `mirror`)
- `DataIoTest.SparseFile64BitOffsetsOver4GiB` (`memfs`, `mirror`)
- `DataIoTest.SparseQueryAllocatedRanges` (`memfs`, `mirror`)
- `DataIoTest.SparseQueryAllocatedRangesBufferPagination` (`memfs`, `mirror`)
- `DataIoTest.SparseSetAndQueryFlag` (`memfs`, `mirror`)
- `DataIoTest.SparseSetZeroDataSubClusterRangeZeroesOnlyRequestedBytes`
  (`memfs`, `mirror`)
- `DataIoTest.SparseZeroDataDeallocatesAndReadsZeroes` (`memfs`, `mirror`)
- `StreamsTest.SparseNamedStreamZeroDataAndAllocatedRanges` (`memfs`, `mirror`)
- `TimestampsAttrsTest.SetFileAttributesCannotClearSparseFlag`
  (`memfs`, `mirror`)

### GAP-25: NTFS File Compression

- **Severity:** Unimplemented NTFS Feature
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [File Compression and Decompression][win32-compression],
[MS-FSA 2.1.5.10 (`FSCTL_SET_COMPRESSION`)][ms-fsa-events], and
[MS-FSCC 2.4 (`FileCompressionInformation`)][ms-fscc-fileinfo], NTFS supports
enabling and querying LZNT1 compression via `FSCTL_SET_COMPRESSION` /
`FSCTL_GET_COMPRESSION`, inherits directory compression onto newly created
children (unless `FILE_NO_COMPRESSION` is specified), updates
`FILE_ATTRIBUTE_COMPRESSED`, and reports compressed size via
`FileCompressionInformation`.

**Observed Dokan Behavior:**
`DokanVolumeUserFsRequest` (`sys/fscontrol.c:341`) rejects
`FSCTL_SET_COMPRESSION` and `FSCTL_GET_COMPRESSION` with
`STATUS_INVALID_DEVICE_REQUEST` (`ERROR_INVALID_FUNCTION`), and
`DokanEndDispatchGetFileInformation` (`dokan/fileinfo.c`) returns
`STATUS_NOT_IMPLEMENTED` for `FileCompressionInformation`.

**Covered Tests:**

- `DataIoTest.CompressionSetGetAndCompressedFileSize` (`memfs`, `mirror`)
- `DataIoTest.DirectoryCompressionInheritanceAndNoCompressionOption`
  (`memfs`, `mirror`)
- `InfoQueriesTest.NtQueryFileCompressionInformation` (`memfs`, `mirror`)

### GAP-26: Extended Attributes Query and Set

- **Severity:** Unimplemented NTFS Feature
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.15.6 (`FileFullEaInformation`)][ms-fsa-ea] and
[MS-FSCC 2.4 (`File Information Classes`)][ms-fscc-fileinfo], NTFS persists
key-value Extended Attributes supplied at create time (`NtCreateFile`
`EaBuffer`) or via `NtSetEaFile`, returns them via `NtQueryEaFile` (including
`EaList` filtering, `FILE_NEED_EA`, and invalid-buffer rejection), and reports
`EaSize` in `FileEaInformation` and `FileFullDirectoryInformation`.

**Observed Dokan Behavior:**
`DriverEntry` (`sys/dokan.c:305-330`) never registers
`DriverObject->MajorFunction[IRP_MJ_QUERY_EA]` or
`DriverObject->MajorFunction[IRP_MJ_SET_EA]`, so the Windows I/O Manager's
default `IopInvalidDeviceRequest` fails `NtQueryEaFile` and `NtSetEaFile` with
`STATUS_INVALID_DEVICE_REQUEST` before `DokanDispatchRequest` is ever entered.
In addition, `DokanDispatchCreate` (`sys/create.c`) ignores incoming
`EaBuffer` payloads, and `dokan/fileinfo.c` / `dokan/directory.c` hardcode
`EaSize = 0`.

**Covered Tests:**

- `DirEnumTest.FileFullDirectoryInfoReportsEaSize` (`memfs`, `mirror`)
- `InfoQueriesTest.ExtendedAttributesCreateWithEaBuffer` (`memfs`, `mirror`)
- `InfoQueriesTest.ExtendedAttributesDeleteAndEmptyQuery` (`memfs`, `mirror`)
- `InfoQueriesTest.ExtendedAttributesEaListQueryReturnsRequestedSubset`
  (`memfs`, `mirror`)
- `InfoQueriesTest.ExtendedAttributesInconsistentEaListRejected`
  (`memfs`, `mirror`)
- `InfoQueriesTest.ExtendedAttributesInvalidEaNameRejected` (`memfs`, `mirror`)
- `InfoQueriesTest.ExtendedAttributesNeedEaBlocksNoEaKnowledgeOpen`
  (`memfs`, `mirror`)
- `InfoQueriesTest.ExtendedAttributesOnDirectory` (`memfs`, `mirror`)
- `InfoQueriesTest.ExtendedAttributesOptionalEaAllowsNoEaKnowledgeOpen`
  (`memfs`, `mirror`)
- `InfoQueriesTest.ExtendedAttributesOversizedEaSetRejected` (`memfs`, `mirror`)
- `InfoQueriesTest.ExtendedAttributesSetAndQuery` (`memfs`, `mirror`)

### GAP-27: Open-by-File-ID and NTFS Object IDs

- **Severity:** Unimplemented NTFS Feature
- **Affected Targets:** `memfs`, `mirror`
- **Tracking Issue:**
  [#149](https://github.com/dokan-dev/dokany/issues/149)
  (`FILE_OPEN_BY_FILE_ID`)

**NTFS Specification (Microsoft proof):**
Per [`FILE_ID_DESCRIPTOR`][win32-fileid-desc],
[`ZwCreateFile`][wdk-zwcreatefile], and
[MS-FSA 2.1.5.10 (`FSCTL_CREATE_OR_GET_OBJECT_ID` /
`FSCTL_GET_OBJECT_ID`)][ms-fsa-events], NTFS supports opening files by 64-bit
File ID or 128-bit GUID Object ID via `FILE_OPEN_BY_FILE_ID` / `OpenFileById`
and managing per-file GUID Object IDs via Object ID FSCTLs (reporting
`SupportsObjects = TRUE` in `FileFsVolumeInformation` when supported).

**Observed Dokan Behavior:**
`DokanDispatchCreate` (`sys/create.c`) treats `fileObject->FileName` strictly
as a Unicode path string and never checks `FILE_OPEN_BY_FILE_ID`, while
`DokanVolumeUserFsRequest` (`sys/fscontrol.c`) returns
`STATUS_INVALID_DEVICE_REQUEST` (`ERROR_INVALID_FUNCTION`) for all Object ID
FSCTLs, and both `DokanFsVolumeInformation` (`dokan/volume.c:174`) and
`DokanDispatchQueryVolumeInformation` (`sys/volume.c:76`) hardcode
`FileFsVolumeInformation.SupportsObjects` to `FALSE`.

**Covered Tests:**

- `InfoQueriesTest.FileFsVolumeInfoSupportsObjects` (`memfs`, `mirror`)
- `InfoQueriesTest.ObjectIdCreateGetAndOpenByObjectId` (`memfs`, `mirror`)
- `InfoQueriesTest.OpenFileByIdAndNtOpenByFileId` (`memfs`, `mirror`)

### GAP-28: Modern Info Classes and Volume Feature Flags

- **Severity:** Unimplemented NTFS Feature
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [`FILE_CASE_SENSITIVE_INFORMATION`][wdk-casesens],
[MS-FSCC 2.5 (`FileFsAttributeInformation` and
`FileFsSectorSizeInformation`)][ms-fscc-fsinfo],
and [`GetVolumeInformationW`][win32-volinfo], modern NTFS supports querying
`FileFsSectorSizeInformation`, `FileFsControlInformation`, and
`FSCTL_READ_FILE_USN_DATA`, querying/setting per-directory
`FileCaseSensitiveInformation` (inherited by child directories), and
advertising accurate NTFS capability flags.

**Observed Dokan Behavior:**
`DokanEndDispatchGetFileInformation` (`dokan/fileinfo.c`) and
`DispatchSetInformation` (`dokan/setfile.c`) do not recognize
`FileCaseSensitiveInformation` (and `DokanCompareFcb` at
`sys/util/fcb.c:507-509` compares FCBs globally by
`DOKAN_EVENT_CASE_SENSITIVE`), falling through to
`STATUS_INVALID_PARAMETER`. Likewise,
`DokanDispatchQueryVolumeInformation` (`sys/volume.c:55-234`) handles only
`FileFsVolumeInformation`, `FileFsSizeInformation`, `FileFsDeviceInformation`,
`FileFsAttributeInformation`, and `FileFsFullSizeInformation`, returning
`STATUS_INVALID_PARAMETER` for `FileFsSectorSizeInformation` and
`FileFsControlInformation`, while `DokanVolumeUserFsRequest`
(`sys/fscontrol.c`) rejects `FSCTL_READ_FILE_USN_DATA` with
`STATUS_INVALID_DEVICE_REQUEST` (`ERROR_INVALID_FUNCTION`). In volume queries,
`memfs_getvolumeinformation` (`samples/dokan_memfs/memfs_operations.cpp`) sets
`FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES |
FILE_UNICODE_ON_DISK | FILE_PERSISTENT_ACLS | FILE_SUPPORTS_REMOTE_STORAGE |
FILE_NAMED_STREAMS`, and `MirrorGetVolumeInformation`
(`samples/dokan_mirror/mirror_operations.c`) sets `FILE_CASE_PRESERVED_NAMES |
FILE_PERSISTENT_ACLS | FILE_NAMED_STREAMS | FILE_UNICODE_ON_DISK |
FILE_SUPPORTS_REMOTE_STORAGE` (and ORs `FILE_CASE_SENSITIVE_SEARCH` when `/b`
is passed); both omit sparse, reparse, hard-link, and EA flags.

**Covered Tests:**

- `InfoQueriesTest.GetVolumeInformationNtfsFeatureFlags` (`memfs`, `mirror`)
- `InfoQueriesTest.NtQueryFileFsSectorSizeInformation` (`memfs`, `mirror`)
- `InfoQueriesTest.NtQueryVolumeFsControlInformation` (`memfs`, `mirror`)
- `InfoQueriesTest.ReadFileUsnDataMatchesFileIdParentAndName`
  (`memfs`, `mirror`)
- `NamingPathsTest.PerDirectoryCaseSensitivityFlag` (`memfs`, `mirror`)
- `NamingPathsTest.PerDirectoryCaseSensitivityInheritanceAndMoveSemantics`
  (`memfs`, `mirror`)
- `NamingPathsTest.PerDirectoryCaseSensitivityRejectedOnNonEmptyDirectory`
  (`memfs`, `mirror`)

### GAP-31: Volume Label Validation and `FileFsVolumeInformation` Truncation

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`
- **Tracking Issue:**
  [#1495](https://github.com/dokan-dev/dokany/issues/1495)
  (see also `GAP-18` in `tests/driver_test/KNOWN_ISSUES.md`)

**NTFS Specification (Microsoft proof):**
Per [MS-FSCC 2.5.5 (`FileFsLabelInformation`)][ms-fscc-fsinfo] and
[MS-FSCC 2.5.9 (`FileFsVolumeInformation`)][ms-fscc-fsinfo] (verified against
NTFS on Windows 11 build 26200):

- `NtSetVolumeInformationFile(FileFsLabelInformation)` rejects non-volume
  (regular-file and directory) handles with `STATUS_ACCESS_DENIED`
  (`0xC0000022`), returns `STATUS_INVALID_VOLUME_LABEL` (`0xC0000086`) for odd
  (non-`WCHAR`-aligned) `VolumeLabelLength` values, and accepts embedded NUL
  code units within the counted UTF-16LE label.
- When `NtQueryVolumeInformationFile(FileFsVolumeInformation)` receives a
  buffer of at least `sizeof(FILE_FS_VOLUME_INFORMATION)` (24 bytes) that is
  smaller than the full label, it returns `STATUS_BUFFER_OVERFLOW`, reports the
  full untruncated `VolumeLabelLength`, fills all remaining bytes of the output
  buffer (preserving the complete leading UTF-16 code units), and sets
  `IoStatus.Information` to the supplied buffer length.

**Observed Dokan Behavior:**
- `DokanDispatchSetVolumeInformation` (`sys/volume.c:325-391`) never checks
  that the target `FILE_OBJECT` represents an open volume handle (accepting
  regular-file and directory handles), returns `STATUS_INVALID_PARAMETER`
  instead of `STATUS_INVALID_VOLUME_LABEL` for odd `VolumeLabelLength`
  (`sys/volume.c:352-355`), and rejects embedded NUL code units with
  `STATUS_INVALID_VOLUME_LABEL` (`sys/volume.c:360-365`, storing
  `Dcb->VolumeLabel` as a NUL-terminated string).
- On truncated `FileFsVolumeInformation` queries, before `Dcb->VolumeLabel` is
  set, `DokanFsVolumeInformation` (`dokan/volume.c:178-190`) silently truncates
  the volume label, sets `VolumeLabelLength` to the truncated byte count, and
  returns `STATUS_SUCCESS` instead of `STATUS_BUFFER_OVERFLOW`. Once
  `Dcb->VolumeLabel` is populated, `DokanCompleteQueryVolumeInformation`
  (`sys/volume.c:299-313`) returns `STATUS_BUFFER_OVERFLOW` but writes the
  truncated `VolumeLabelLength` and masks `bytesToCopy` down to an even
  `sizeof(WCHAR)` multiple, setting `IoStatus.Information` to
  `OutputBufferLength - 1` when the remaining space is odd.

**Covered Tests:**

- `InfoQueriesTest.FileFsLabelInfoOddLengthAndEmbeddedNul` (`memfs`, `mirror`)
- `InfoQueriesTest.FileFsLabelInfoRejectsNonVolumeHandles` (`memfs`, `mirror`)
- `InfoQueriesTest.FileFsVolumeInfoSmallBufferOverflow` (`memfs`, `mirror`)

### GAP-32: Guest Hang Canceling Oplock-Break-Wait Create IRP on Build 26100

- **Severity:** Crash / Handle Leak
- **Affected Targets:** `memfs`, `mirror` (Windows build `26100`)
- **Tracking Issue:**
  [#1496](https://github.com/dokan-dev/dokany/issues/1496)
  (see also `GAP-01` in `tests/driver_test/KNOWN_ISSUES.md`)

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.1][ms-fsa-open-existing] and
[MS-FSA 2.1.5.18][ms-fsa-oplock], canceling a synchronous `CreateFileW` /
`NtCreateFile` blocked awaiting an oplock break acknowledgment (via
`CancelSynchronousIo`) unblocks the caller promptly with
`ERROR_OPERATION_ABORTED` / `STATUS_CANCELLED` without deadlocking the holder
handle (verified against NTFS `--strict` in 14 ms on Windows Server 2025 build
26100.1742).

**Observed Dokan Behavior:**
On Windows Server 2025 build 26100.1742 in CI, invoking `CancelSynchronousIo`
against a synchronous open waiting on an oplock break
(`FsRtlOplockBreakH` / `FsRtlCheckOplock` with
`DokanRetryCreateAfterOplockBreak` and `DokanQueueAsyncCancelCreateIrp` in
`sys/create.c` and `sys/event.c`) hangs the guest past the 300 s idle timeout
(requiring NMI BugCheck `0x80`). This reproduced deterministically on both
`memfs_drive` x86 and `memfs_drive` x64 (before `mirror_*` targets executed on
the same guest), while passing on Server 2016 (14393), Server 2019 (17763),
Server 2022 (20348), and Windows 11 25H2 (26200). Both `dokan_memfs.json` and
`dokan_mirror.json` (`mirror_base`) mark the test `skip_crash` strictly on build
`26100` until the kernel hang ([#1496](https://github.com/dokan-dev/dokany/issues/1496))
is fixed. The test is split into
`CancelSynchronousIoAbortsRwhBreakWaitCreate` (`FsRtlCheckOplock`) and
`CancelSynchronousIoAbortsOpenRequiringOplockWaitCreate` (`FsRtlOplockBreakH`);
both halves keep `skip_crash` on build `26100` until each is individually probed
on a build-`26100` host (re-verify with `--strict` once fixed).

**Covered Tests:**

- `LocksOplocksTest.CancelSynchronousIoAbortsOpenRequiringOplockWaitCreate`
  (`memfs`, `mirror`, `os_min_build: 26100`, `os_max_build: 26100`,
  `skip_crash`)
- `LocksOplocksTest.CancelSynchronousIoAbortsRwhBreakWaitCreate`
  (`memfs`, `mirror`, `os_min_build: 26100`, `os_max_build: 26100`,
  `skip_crash`)

### GAP-33: Handle-Relative Mount-Root ADS FCB Key and Stream Rename

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`
- **Tracking Issue:**
  [#1472](https://github.com/dokan-dev/dokany/issues/1472)

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.1 (Open of a File)][ms-fsa-events] and
[MS-FSA 2.1.5.15.12 (`FileRenameInformation`)][ms-fsa-rename], opening a named
alternate data stream on the volume root handle-relative to a root handle
(`RootDirectory = root_h`, `ObjectName = L":<stream>"`) must resolve to the
same stream identity (including `FileNameInformation` starting with `\` without
an embedded NUL, share-access reservation, byte-range locks, and `DeletePending`
state) as an absolute `"\:<stream>"` open and support same-base stream rename
(`":<new>"` with `RootDirectory == NULL`).

**Observed Dokan Behavior:**
In `DokanDispatchCreate` (`sys/create.c:569-634`), when `relatedFileName` is
`L"\\"` and `fileObject->FileName` starts with `L':'`, `fileNameLength` still
includes `relatedFileName->Length` (`sizeof(WCHAR)`) even though
`alternateDataStreamOfRootDir = TRUE` skips copying the leading `'\\'`, storing
`Fcb->FileName = L":stream\0"` (with a trailing embedded NUL) in
`Vcb->FcbTable` instead of `L"\\:stream"`. As a result, handle-relative and
absolute opens of the same mount-root stream map to distinct FCBs (breaking
cross-path kernel identity, byte-range locks, and `DeletePending` sharing), and
`PopulateRenameEventInformations` (`sys/fileinfo.c:536-542`) mistakes `L':'` at
index `0` for "not found", appending the target stream name after the embedded
NUL instead of replacing the stream suffix (tracked in #1472).

**Covered Tests:**

- `StreamsTest.MountRootHandleRelativeStreamFcbIdentity` (`memfs`, `mirror`)
- `StreamsTest.MountRootHandleRelativeStreamRename` (`memfs`, `mirror`)

### GAP-34: `:$DATA` Stream-Type Suffix Not Canonicalized in FCB Keys

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.1 (Open of a File) and
2.1.5.8 (Byte-Range Lock)][ms-fsa-events],
[MS-FSA 2.1.5.15.3 (`FileDispositionInformation`)][ms-fsa-disp],
[MS-FSA 2.1.5.15.12 (`FileRenameInformation`)][ms-fsa-rename], and
[`ZwCreateFile`][wdk-zwcreatefile] (verified against NTFS on Windows 10 build
19045 and Windows 11 build 26200), `"file:stream"` aliases `"file:stream:$DATA"`
and `"file"` aliases `"file::$DATA"`. Both forms refer to the same open stream
for byte-range locks and `DeletePending` propagation/clearing, support same-base
stream renames from the explicit-type handle, and allow opening `":rel_ads"`
relative to a `"file::$DATA"` handle.

**Observed Dokan Behavior:**
`DokanDispatchCreate` (`sys/create.c:578-644`) keeps any trailing `:$DATA` or
`::$DATA` stream-type suffix verbatim in `Fcb->FileName` instead of stripping it
to the canonical form used in `Vcb->FcbTable`. Opening shorthand and explicit
forms therefore creates separate FCBs with independent `FileLock` and
`DeletePending` state, concatenates handle-relative `":rel_ads"` onto
`"base::$DATA"` as `"base::$DATA:rel_ads"` (failing with
`STATUS_OBJECT_NAME_INVALID`), and causes `PopulateRenameEventInformations`
(`sys/fileinfo.c:536-549`)—which scans backward for the final `L':'`—to replace
`:$DATA` instead of the source stream name.

**Covered Tests:**

- `StreamsTest.HandleRelativeAlternateStreamOpenFromDefaultDataAlias`
  (`memfs`, `mirror`)
- `StreamsTest.StreamByteRangeLockSharedAcrossDataTypeAlias` (`memfs`, `mirror`)
- `StreamsTest.StreamDeletePendingSharedAcrossDataTypeAlias` (`memfs`, `mirror`)
- `StreamsTest.StreamRenameFromExplicitDataTypeAlias` (`memfs`, `mirror`)

### GAP-35: Qualified and Relative Same-File Stream Rename Targets Accepted

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.15.12 (`FileRenameInformation`)][ms-fsa-rename] and
[`FILE_RENAME_INFORMATION`][wdk-rename-info] (verified against NTFS on Windows
10 build 19045 and Windows 11 build 26200), a stream rename must supply a bare
`":<stream>"` target with `RootDirectory == NULL`. Passing a fully qualified NT
path (`\??\...\file:dst`) or a directory-relative path (`file:dst` with
`RootDirectory` set to the parent directory) targeting the same file fails with
`STATUS_INVALID_PARAMETER` on a named-stream handle and
`STATUS_OBJECT_NAME_INVALID` on a default-stream handle.

**Observed Dokan Behavior:**
`PopulateRenameEventInformations` (`sys/fileinfo.c:528-578`) expands bare
`":dst"` to `"\dir\file:dst"` and passes fully qualified
(`targetFileObject->FileName`) and `RootDirectory`-relative (`file:dst`) targets
through in the same serialized full-path format without rejecting colon-bearing
non-stream-syntax targets, so both `memfs` and `mirror` treat them as valid
same-file stream renames (on `mirror_unc`, the fully qualified target fails
earlier under `GAP-03` because `Dcb->UNCName` remains prefixed, while the
directory-relative target hits `GAP-35`).

**Covered Tests:**

- `StreamsTest.StreamRenameQualifiedSameFileTargetRejected` (`memfs`, `mirror`)

### GAP-36: `memfs` Reports Directory Flag on Directory Named `$DATA` Streams

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`

**NTFS Specification (Microsoft proof):**
Per [MS-FSCC 2.4.7 (`FileBasicInformation`) and 2.4.47
(`FileStandardInformation`)][ms-fscc-fileinfo] (verified against NTFS on Windows
10 build 19045 and Windows 11 build 26200), a named `$DATA` stream attached to a
directory is a data stream rather than a directory: `FILE_ATTRIBUTE_DIRECTORY`
is clear in `FileBasicInformation.FileAttributes` and
`FileStandardInformation.Directory` is `FALSE`.

**Observed Dokan Behavior:**
`filenode::fill_file_information` (`samples/dokan_memfs/filenode.cpp:569`)
copies the owning directory's `attributes` (including
`FILE_ATTRIBUTE_DIRECTORY`) verbatim onto named `$DATA` stream queries, and
`DokanFillFileStandardInfo` (`dokan/fileinfo.c:133-134`) derives
`StandardInfo->Directory` directly from `FILE_ATTRIBUTE_DIRECTORY`. `mirror`
passes because the backing NTFS volume clears `FILE_ATTRIBUTE_DIRECTORY` on the
directory's named stream handle.

**Covered Tests:**

- `StreamsTest.DirectoryStreamStandardInfoReportsNotDirectory` (`memfs`)

### GAP-37: Base-File DeletePending Not Visible on Open Named `$DATA` Streams

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.15.3 (`FileDispositionInformation`)][ms-fsa-disp] and
[MS-FSCC 2.4.47 (`FileStandardInformation`)][ms-fscc-fileinfo] (verified against
NTFS on Windows 10 build 19045 and Windows 11 build 26200), marking a file's
base stream for deletion causes `FileStandardInformation.DeletePending` queried
on an already-open named `$DATA` stream handle of that file to report `TRUE`.

**Observed Dokan Behavior:**
`DokanCompleteSetInformation` (`sys/fileinfo.c:949`) sets
`DOKAN_FCB_STATE_DELETE_PENDING` only on the base file's `DokanFCB`, leaving
open sibling named-stream FCBs unchanged. Because `DokanFillFileStandardInfo`
(`dokan/fileinfo.c:132`) initializes `StandardInfo->DeletePending` to `FALSE`
and `DokanCompleteQueryInformation` (`sys/fileinfo.c:244, 264`) overwrites it
from the queried handle's own `DokanFCB`, querying `FileStandardInformation` on
an open named `$DATA` stream continues to report `FALSE`.

**Covered Tests:**

- `StreamsTest.BaseFileDeletePendingVisibleOnOpenNamedStream`
  (`memfs`, `mirror`)

### GAP-38: `FILE_CREATE` Short-Circuit on Open Dirs and Delete-Pending Files

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.1.2 (Open of an Existing File)][ms-fsa-open-existing]
(verified against NTFS on Windows 10 build 19045 and Windows 11 build 26200),
`FILE_CREATE` with `FILE_NON_DIRECTORY_FILE` on an existing directory returns
`STATUS_FILE_IS_A_DIRECTORY` (Win32 `ERROR_ACCESS_DENIED`), and `FILE_CREATE`
on an open delete-pending regular file returns `STATUS_DELETE_PENDING`, even
while another handle to the target remains open.

**Observed Dokan Behavior:**
When any handle holds the target FCB open (`UncleanCount != 0`, incremented in
`sys/create.c:1382`), `DokanDispatchCreate` (`sys/create.c:702-705`)
unconditionally returns `STATUS_OBJECT_NAME_COLLISION` for `FILE_CREATE` before
checking `FILE_NON_DIRECTORY_FILE` against directory FCBs or delegating to
`DokanCheckShareAccess` (`sys/create.c:273, 1026`) for delete-pending state.
Both `memfs` and `mirror` therefore report `STATUS_OBJECT_NAME_COLLISION`
instead of `STATUS_FILE_IS_A_DIRECTORY` or `STATUS_DELETE_PENDING`.

**Covered Tests:**

- `CreateOpenTest.CreateNewOnDeletePendingFileReturnsDeletePending`
  (`memfs`, `mirror`)
- `CreateOpenTest.CreateNewOnOpenDirectoryReturnsIsADirectory`
  (`memfs`, `mirror`)

### GAP-39: `memfs` `MAXIMUM_ALLOWED` Ignores Share-Mode Enforcement

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.1.2 (Open of an Existing File)][ms-fsa-open-existing] and
[`ZwCreateFile`][wdk-zwcreatefile] (verified against NTFS on Windows 10 build
19045 and Windows 11 build 26200), `MAXIMUM_ALLOWED` resolves to the caller's
effective rights prior to share-mode validation, so it conflicts with an open
`share_access = 0` data handle and records a matching share reservation on both
open and `FILE_CREATE`.

**Observed Dokan Behavior:**
In `memfs`, `acquire_open_handle_locked`
(`samples/dokan_memfs/filenodes_create.cpp:105-107`) passes raw
`ctx->req.desired_access` (carrying unexpanded `MAXIMUM_ALLOWED`) instead of
`granted_access` into `share_access_table::check_and_acquire`
(`samples/dokan_memfs/filenode.cpp:39-42, 164-199`). Because `MAXIMUM_ALLOWED`
is absent from the read, write, and delete share masks, `memfs` bypasses both
conflict checks and reservations. `dokan3.sys` also forwards unexpanded
`DesiredAccess` to `DokanCheckShareAccess` (`sys/create.c:273, 1026`) and
`IoSetShareAccess` / `IoUpdateShareAccess` (`sys/create.c:1152-1154`); `mirror`
passes today by delegating share checks on backing NTFS handles.

**Covered Tests:**

- `CreateOpenTest.MaximumAllowedEnforcesShareMode` (`memfs`)

### GAP-40: Embedded NUL Truncated in Counted NT Filenames

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [Naming Files, Paths, and Namespaces][win32-naming] and
[MS-FSA 2.1.5.1 (Open of a File)][ms-fsa-events] (verified against NTFS on
Windows 10 build 19045 and Windows 11 build 26200), an embedded `U+0000` inside
a counted `UNICODE_STRING` object name passed to `NtCreateFile` fails with
`STATUS_OBJECT_NAME_INVALID` on both `FILE_CREATE` and `FILE_OPEN` without
creating or opening the prefix preceding the NUL.

**Observed Dokan Behavior:**
`DokanDispatchCreate` forwards the counted `FileNameLength` without rejecting
embedded NUL characters, while `DOKAN_OPERATIONS::ZwCreateFile`
(`dokan/dokan.h:741`) accepts only a NUL-terminated `LPCWSTR`. `CheckFileName`
(`dokan/dokan.c:1002-1012`) and `HasLiteralDotOrDotDotSegment`
(`dokan/create.c:117, 261`) inspect strings only up to the first `L'\0'`, so
both `memfs` and `mirror` truncate the path at the embedded NUL instead of
returning `STATUS_OBJECT_NAME_INVALID`.

**Covered Tests:**

- `NamingPathsTest.EmbeddedNulInNtFilenameRejected` (`memfs`, `mirror`)

### GAP-41: Verbatim Repeated Backslashes Accepted on Create

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [Naming Files, Paths, and Namespaces][win32-naming] and
[MS-FSA 2.1.5.1 (Open of a File)][ms-fsa-events] (verified against NTFS on
Windows 10 build 19045 and Windows 11 build 26200), verbatim `\\?\` and native
`\??\` paths containing empty components from interior double backslashes
(`sub\\file`) or triple leading backslashes (`\\?\X:\\\...`) fail with
`STATUS_OBJECT_NAME_INVALID` (Win32 `ERROR_INVALID_NAME`).

**Observed Dokan Behavior:**
For interior double backslashes, `split_path_segments`
(`samples/dokan_memfs/memfs_helper.cpp:146-164`) skips arbitrary runs of path
separators so `memfs` accepts `sub\\file` (while `mirror` rejects it via
backing NTFS). For triple leading backslashes, `DokanDispatchCreate`
(`sys/create.c:510-519`) strips one leading `\` and `CheckFileName`
(`dokan/dokan.c:1002-1012`, invoked at `dokan/create.c:251`) strips a second
leading `\`, normalizing `\\\...` into `\...` on both `memfs` and `mirror`.

**Covered Tests:**

- `NamingPathsTest.VerbatimInteriorDoubleBackslashRejected` (`memfs`)
- `NamingPathsTest.VerbatimTripleLeadingBackslashRejected` (`memfs`, `mirror`)

### GAP-42: Non-Empty Directory Delete-on-Close Marks Sibling Handles Pending

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [MS-FSA] 2.1.5.5 (closing an open) and
[MS-FSA 2.1.5.15.3 (`FileDispositionInformation`)][ms-fsa-disp] (verified
against NTFS on Windows 10 build 19045 and Windows 11 build 26200), closing a
`FILE_DELETE_ON_CLOSE` handle on a non-empty directory while a sibling handle
remains open leaves `FileStandardInformation.DeletePending` as `FALSE`, allows
new opens of the directory, and leaves the directory intact even if its child
is later removed before the sibling handle closes.

**Observed Dokan Behavior:**
`DokanDispatchCleanup` (`sys/cleanup.c:127-137`) unconditionally sets
`DOKAN_FCB_STATE_DELETE_PENDING` on the FCB when any `DOKAN_DELETE_ON_CLOSE`
handle closes without checking whether the directory is empty. While a sibling
handle holds the FCB open, `DokanCompleteQueryInformation`
(`sys/fileinfo.c:244, 253, 264`) reports `DeletePending == TRUE`, new opens
fail with `STATUS_DELETE_PENDING`, and on final cleanup
(`sys/cleanup.c:146-147`) `memfs` removes the directory if it was emptied in
the meantime (`samples/dokan_memfs/filenodes.cpp:531, 569`).

**Covered Tests:**

- `DeleteTest.DeleteOnCloseNonEmptyDirectoryWithSiblingOpenNotPending`
  (`memfs`, `mirror`)

### GAP-43: Undefined DispositionEx and RenameEx Flag Bits Not Rejected

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.15.4 (`FileDispositionInformationEx`)][ms-fsa-disp-ex],
[`FILE_DISPOSITION_INFORMATION_EX`][wdk-disp-ex], and
[`FILE_RENAME_INFORMATION`][wdk-rename-info] (verified against NTFS on Windows
10 build 19045 and Windows 11 build 26200), passing undefined flag bits to
`FileDispositionInformationEx` (class 64) or `FileRenameInformationEx`
(class 65) fails with `STATUS_NOT_SUPPORTED` regardless of whether
`FILE_DISPOSITION_DELETE` matches the object's current delete-pending state.

**Observed Dokan Behavior:**
`DokanDispatchSetInformation` (`sys/fileinfo.c:641-651`) inspects only
`FILE_DISPOSITION_DELETE` and returns `STATUS_SUCCESS` whenever it matches
`DokanFCBIsPendingDeletion(fcb)`; when an undefined bit does reach user mode,
`DokanSetDispositionInformation` (`dokan/setfile.c:29-32, 116-124`) returns
`STATUS_INVALID_PARAMETER` instead of `STATUS_NOT_SUPPORTED`. For renames,
`PopulateRenameEventInformations` (`sys/fileinfo.c`) copies the full 32-bit
`Flags` for `FileRenameInformationEx` and `DokanSetRenameInformation`
(`dokan/setfile.c`) forwards them to `DOKAN_OPERATIONS::MoveFile`, but neither
`dokan3.sys`, `dokan3.dll`, `MirrorMoveFile`
(`samples/dokan_mirror/mirror_operations.c`), nor `fs_filenodes::move`
(`samples/dokan_memfs/filenodes_move.cpp`) rejects undefined flag bits, so
reserved `FileRenameInformationEx` flags succeed on local mounts (on
`mirror_unc`, absolute-path `FileRenameInformationEx` fails earlier under
`GAP-03`).

**Covered Tests:**

- `DeleteTest.DispositionInfoExInvalidFlagsRejected` (`memfs`, `mirror`)
- `RenameMoveTest.FileRenameInfoExInvalidFlagsRejected`
  (`memfs`, `mirror` without `mirror_unc`)

### GAP-44: Mixed-Case Subtree Rename Skips Dirty Unmapped Descendant Flush

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`
- **Related:** `GAP-32` in `tests/driver_test/KNOWN_ISSUES.md`

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.15.12 (`FileRenameInformation`)][ms-fsa-rename] (verified
against NTFS on Windows 10 build 19045 and Windows 11 build 26200), moving a
directory across parents using differing case on a case-insensitive mount
preserves dirty bytes written through a writable file mapping whose handle was
closed prior to writing and unmapping.

**Observed Dokan Behavior:**
`FlushAllCachedFcb` (`sys/fileinfo.c:403-468`, called at `sys/fileinfo.c:712`)
filters `Vcb->FcbTable` via `IsCachedDescendantFcb` (`sys/fileinfo.c:352-369`),
which calls `StartsWith` (`sys/util/str.c:105-107`) and performs a
case-sensitive UTF-16 comparison (`DokanCoreStartsWithUtf16`,
`sys/core/path_rules.c:31`). Moving a lowercase source directory into a
distinct destination parent skips flushing dirty unmapped descendant FCBs
opened under uppercase casing (same-parent moves mask this via the destination
parent flush at `sys/fileinfo.c:710`), and because `DokanRenameFcb`
(`sys/util/fcb.c:552-584`) does not rewrite descendant FCB paths, reading the
moved files returns stale bytes (on `mirror_unc`, `MoveFileExW` fails earlier
under `GAP-03`).

**Covered Tests:**

- `RenameMoveTest.RenameSubtreeWithMixedCaseDirtyUnmappedSection`
  (`memfs`, `mirror` without `mirror_unc`)

### GAP-45: Synchronous Append Writes Corrupt `CurrentByteOffset`

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.4 (Write)][ms-fsa-events] (verified against NTFS on Windows
10 build 19045 and Windows 11 build 26200), a synchronous non-paging write
targeting `FILE_WRITE_TO_END_OF_FILE` (`-1`)—including on a
`FILE_APPEND_DATA`-only handle, a synchronous Win32 `WriteFile` with
`OVERLAPPED` offset `-1`, or `NtWriteFile` with `ByteOffset = -1`—advances
`FileObject->CurrentByteOffset` to `old_eof + bytes_written` so subsequent
pointer-relative writes append at the new EOF.

**Observed Dokan Behavior:**
`DokanDispatchWrite` (`sys/write.c:91-95, 168-174`) copies the raw sentinel
`ByteOffset = -1` into `eventContext->Operation.Write.ByteOffset` alongside
`DOKAN_WRITE_TO_END_OF_FILE`. `DOKAN_OPERATIONS::WriteFile`
(`dokan/dokan.h:852-858`) passes `Offset` by value with no out-parameter for
the resolved end offset, so `dokan/write.c:131-133` sets
`Operation.Write.CurrentByteOffset` to `ByteOffset + writtenLength`
(`-1 + writtenLength`), and `DokanCompleteWrite` (`sys/write.c:360-367`) stores
that value directly in `fileObject->CurrentByteOffset` (also leaving
`AdvancedFCBHeader.FileSize` stale in `sys/write.c:335-352`).

**Covered Tests:**

- `DataIoTest.SyncAppendWriteAdvancesFilePositionToNewEof` (`memfs`, `mirror`)

### GAP-46: `memfs` Does Not Trim Excess Preallocation on Close

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`

**NTFS Specification (Microsoft proof):**
Per [MS-FSA 2.1.5.15.1 (`FileAllocationInformation`) and 2.1.5.5
(Cleanup)][ms-fsa-events] (verified against NTFS on Windows 10 build 19045 and
Windows 11 build 26200), closing the final open handle to a file with excess
preallocation trims `AllocationSize` back to the cluster-aligned `EndOfFile`.

**Observed Dokan Behavior:**
`file_stream::set_allocation_size` (`samples/dokan_memfs/filenode.cpp:392-403`)
stores the aligned preallocation size in `allocation_size`, and neither
`fs_filenodes::cleanup_handle` (`samples/dokan_memfs/filenodes.cpp:551`) nor
`release_and_update_delete_state_locked`
(`samples/dokan_memfs/filenodes.cpp:205`) truncates unused preallocation back
to aligned data length when the last handle closes. `mirror` passes by closing
the backing NTFS handle during cleanup.

**Covered Tests:**

- `DataIoTest.FileAllocationInfoExcessPreallocationTrimmedOnClose` (`memfs`)

### GAP-47: `FileFsVolumeInformation` Hardcodes Zero `VolumeCreationTime`

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per [MS-FSCC 2.5.9 (`FileFsVolumeInformation`)][ms-fscc-fsinfo] (verified
against NTFS on Windows 10 build 19045 and Windows 11 build 26200),
`FileFsVolumeInformation.VolumeCreationTime` reports a non-zero creation
timestamp for the mounted volume.

**Observed Dokan Behavior:**
Both `DokanFsVolumeInformation` (`dokan/volume.c:172`) and
`DokanDispatchQueryVolumeInformation` (`sys/volume.c:70`) unconditionally
assign `VolumeCreationTime.QuadPart = 0`, and `DOKAN_OPERATIONS` provides no
field to report a volume creation time.

**Covered Tests:**

- `InfoQueriesTest.FileFsVolumeInfoReportsNonZeroCreationTime`
  (`memfs`, `mirror`)

### GAP-48: Creator Security Descriptor Assignment Errors Silently Dropped

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`
- **Related:** [#316](https://github.com/dokan-dev/dokany/issues/316) (parent
  security descriptor forwarding in `SeAssignSecurity`)

**NTFS Specification (Microsoft proof):**
Per MS-FSA 2.1.5.1.1 (Creation of a New File),
[`ZwCreateFile`][wdk-zwcreatefile], and `SeAssignSecurity` (verified against
NTFS on Windows 10 build 19045 and Windows 11 build 26200), creating a new file
with a security descriptor whose owner SID is not assignable by the caller's
token without `SeRestorePrivilege` must fail with `STATUS_INVALID_OWNER`
without creating the file.

**Observed Dokan Behavior:**
`DokanDispatchCreate` (`sys/create.c:742-758`) calls `SeAssignSecurity` with
`ParentDescriptor = NULL` and discards every non-`STATUS_SUCCESS` return in an
`else` branch setting `newFileSecurityDescriptor = NULL`
(`sys/create.c:756-758`). `SetIOSecurityContext` (`dokan/create.c:60-68`) then
forwards `SecurityDescriptor = NULL`, so both `memfs`
(`samples/dokan_memfs/filenodes_create.cpp:205-211`) and `mirror`
(`samples/dokan_mirror/mirror_operations.c:207-213`) create the file with
default/inherited security and return `STATUS_SUCCESS`, silently dropping the
entire creator security descriptor.

**Covered Tests:**

<!-- markdownlint-disable MD013 -->

- `SecurityAclTest.CreateFileUnassignableOwnerWithoutRestorePrivilegeFailsInvalidOwner`
  (`memfs`, `mirror`)

<!-- markdownlint-enable MD013 -->

### GAP-49: `SetSecurity` Reuses Handle-Open Token Instead of Caller Token

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`, `mirror`

**NTFS Specification (Microsoft proof):**
Per MS-FSA 2.1.5.17 (Server Requests Setting Security Information) and
`NtSetSecurityObject` (verified against NTFS on Windows 10 build 19045 and
Windows 11 build 26200), owner-assignability and `SeRestorePrivilege` checks
evaluate the calling thread's effective token at `NtSetSecurityObject` call
time rather than the token active when the handle was opened: switching to a
token without `SeRestorePrivilege` must fail with `STATUS_INVALID_OWNER`, and
switching to a token with `SeRestorePrivilege` enabled must succeed.

**Observed Dokan Behavior:**
`DokanGetAccessToken` (`sys/access.c:75-79, 90-99`) only resolves pending
`IRP_MJ_CREATE` IRPs, and `DokanDispatchSetSecurity` (`sys/security.c:156-235`)
transmits no per-call caller token. Both `memfs`
(`samples/dokan_memfs/memfs_operations.cpp:105, 576-578`,
`samples/dokan_memfs/filenode.cpp:660-672`,
`samples/dokan_memfs/memfs_security.cpp:503-543`) and `mirror` under `/p`
(`samples/dokan_mirror/mirror_operations.c:246-247, 1521-1536`) reuse the
opener token captured during `IRP_MJ_CREATE`. Opening with `SeRestorePrivilege`
enabled and calling `NtSetSecurityObject` under a stripped token succeeds on
Dokan, while the reverse fails with `STATUS_INVALID_OWNER`.

**Covered Tests:**

- `SecurityAclTest.SetSecurityOwnerRejectsWhenCallerDropsRestorePrivilege`
  (`memfs`, `mirror`)
- `SecurityAclTest.SetSecurityOwnerSucceedsWhenCallerAcquiresRestorePrivilege`
  (`memfs`, `mirror`)

### GAP-50: `memfs` Non-`$I30` `$INDEX_ALLOCATION` Status

- **Severity:** Semantic Bug
- **Affected Targets:** `memfs`

**NTFS Specification (Microsoft proof):**
Per MS-FSA 2.1.5.1 (Server Requests an Open of a File) and Win32 File Streams
(verified against NTFS on Windows 10 build 19045 and Windows 11 build 26200),
opening a directory using a `$INDEX_ALLOCATION` stream name other than the
default unnamed stream (`::$INDEX_ALLOCATION`) or `:$I30:$INDEX_ALLOCATION`
(for example, `dir:bogus:$INDEX_ALLOCATION`) fails with
`STATUS_INVALID_PARAMETER` (`ERROR_INVALID_PARAMETER`).

**Observed Dokan Behavior:**
`parse_stream_spec` in `samples/dokan_memfs/memfs_helper.cpp:220-227` accepts
only an empty stream name or `$I30` for `$INDEX_ALLOCATION` and returns
`STATUS_OBJECT_NAME_INVALID` (`ERROR_INVALID_NAME`) for any other stream name,
whereas `mirror` forwards the open to backing NTFS and returns
`STATUS_INVALID_PARAMETER` (`ERROR_INVALID_PARAMETER`).

**Covered Tests:**

- `StreamsTest.DirectoryNamedIndexAllocationFailsInvalidParameter` (`memfs`)

<!-- markdownlint-disable MD013 -->

[ms-fsa-events]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fsa/da2364cd-37da-4e20-8ae3-d3493e8e50b1
[ms-fsa-open-existing]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fsa/fcb0b2d4-1a91-4c74-9f79-c5c8e31a89f9
[ms-fsa-wildcard]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fsa/38f095fc-efd0-4054-a690-3a1ec4b9015c
[ms-fsa-allinfo]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fsa/f67e52b2-f327-463d-8621-e1262d1487ea
[ms-fsa-normname]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fsa/074a169b-2a78-4389-9dbd-0275ccb9552d
[ms-fsa-disp]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fsa/d316718d-ef57-45db-9ff0-eb31e0b3c66f
[ms-fsa-disp-ex]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fsa/114c000d-5aae-4e78-8314-e05ee73e73cc
[ms-fsa-ea]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fsa/837b03b6-963e-46cb-8457-4d7a8d9b1eef
[ms-fsa-link]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fsa/df33b8a1-6385-48b4-8255-a0cd7c963a70
[ms-fsa-rename]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fsa/48574d75-4dcf-448c-af9f-5ccab3d5c90a
[ms-fsa-oplock]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fsa/38f0898f-517f-47dc-9f06-e17f0e5eb46d
[ms-fscc-fsctl]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fscc/e44db832-51e6-4034-81c8-ce79490e6df0
[ms-fscc-fileinfo]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fscc/a9bcadbf-8d26-47ab-af96-3bc55627685e
[ms-fscc-fsinfo]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fscc/9611b714-f5a0-4a87-9bb8-dc921869e5d4
[ms-fscc-notify]: https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fscc/3c678a3a-3c75-472d-82d2-5a415a999fa1
[win32-naming]: https://learn.microsoft.com/en-us/windows/win32/fileio/naming-a-file
[win32-file-buffering]: https://learn.microsoft.com/en-us/windows/win32/fileio/file-buffering
[win32-file-view]: https://learn.microsoft.com/en-us/windows/win32/memory/reading-and-writing-from-a-file-view
[win32-finalpath]: https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-getfinalpathnamebyhandlew
[win32-volinfo]: https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-getvolumeinformationw
[win32-lockfileex]: https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-lockfileex
[win32-rdc-ex]: https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-readdirectorychangesexw
[win32-fileid-desc]: https://learn.microsoft.com/en-us/windows/win32/api/winbase/ns-winbase-file_id_descriptor
[win32-hardlinks]: https://learn.microsoft.com/en-us/windows/win32/fileio/hard-links-and-junctions
[win32-sparse]: https://learn.microsoft.com/en-us/windows/win32/fileio/sparse-files
[win32-reparse]: https://learn.microsoft.com/en-us/windows/win32/fileio/reparse-points
[win32-compression]: https://learn.microsoft.com/en-us/windows/win32/fileio/file-compression-and-decompression
[wdk-mmflushimage]: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/nf-ntifs-mmflushimagesection
[wdk-check-write-lock]: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/nf-ntifs-fsrtlchecklockforwriteaccess
[wdk-querydir-ex]: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/nf-ntifs-ntquerydirectoryfileex
[wdk-zwcreatefile]: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/wdm/nf-wdm-zwcreatefile
[wdk-disp-ex]: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/ns-ntifs-_file_disposition_information_ex
[wdk-rename-info]: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/ns-ntifs-_file_rename_information
[wdk-casesens]: https://learn.microsoft.com/en-us/windows-hardware/drivers/ddi/ntifs/ns-ntifs-_file_case_sensitive_information

<!-- markdownlint-enable MD013 -->
