<!-- markdownlint-disable MD043 -->

# Dokan Driver Integration Known Issues

This catalog tracks every expected failure or build-scoped crash skip recorded
in [`baselines/dokan_driver.json`](baselines/dokan_driver.json), grouped into
root-cause entries (`GAP-XX`). `GAP-XX` identifiers here are scoped to
`tests/driver_test/` (separate from `tests/fstest/CONFORMANCE_GAPS.md`, sharing
only the `^GAP-[0-9]{2,}$` format enforced by `fstest_cli_lib`). The JSON
manifest is the single source of truth via each entry's `"gap"` field; every
entry's `**Covered Tests:**` block below is synchronized via
`python3 tests/driver_test/scripts/check_known_issues.py --sync` and validated
in CI by `scripts/ci/test_ci_scripts.sh` alongside
`dokan_driver_test.exe --validate-baseline`.

All entries follow the `schema_version: 1` baseline schema documented in
[`tests/fstest/baselines/schema.md`](../fstest/baselines/schema.md):

- Normal baselined tests still execute on every CI run; once a fix lands,
  `dokan_driver_test.exe` exits with code `3` (`XPASS`) under the default
  `--xpass-policy=fail` so stale entries are pruned promptly.
- `skip_crash: true` excludes a test from execution (either across all builds or
  on the pinned `os_min_build` / `os_max_build` range) where it triggers a
  kernel hang or BugCheck; entries using it must cite a `GAP-XX` section and a
  filed `#NNN` tracking issue.
- `allow_xpass: true` is reserved for genuine race conditions whose reproduction
  rate is nondeterministic; entries using it must still cite a `GAP-XX` section
  and a tracking issue.

Retired identifiers are not reused: `GAP-12` (the `DokanEventWrite`
cancel-routine race under Verifier, `#1403`) was fixed and removed in commit
`f89cc0d9`.

---

## Executive Summary

<!-- markdownlint-disable MD013 -->

| Cluster | Title | Tracking Issue | Severity |
| :--- | :--- | :--- | :--- |
| [GAP-01](#gap-01-oplock-break-wait-create-cancellation-hang-on-build-26100) | Oplock-Break-Wait Create Cancellation Hang on Build 26100 | [#1496](https://github.com/dokan-dev/dokany/issues/1496) | Crash / Hang |
| [GAP-02](#gap-02-synchronous-create-cancellation-stalls-until-timeout-on-build-26100) | Synchronous Create Cancellation Stalls Until Timeout on Build 26100 | [#1497](https://github.com/dokan-dev/dokany/issues/1497) | High |
| [GAP-03](#gap-03-synchronous-setendoffile-cancellation-stalls-on-windows-server) | Synchronous SetEndOfFile Cancellation Stalls on Windows Server | [#1498](https://github.com/dokan-dev/dokany/issues/1498) | Medium |
| [GAP-05](#gap-05-dokanglobaleventrelease-short-branch-odd-length-alignment-bypass) | DokanGlobalEventRelease Short-Branch Odd-Length Alignment Bypass | [#1401](https://github.com/dokan-dev/dokany/issues/1401) | Medium |
| [GAP-06](#gap-06-timed-out-or-canceled-create-skips-orphan-cleanup-and-closefile) | Timed-Out or Canceled Create Skips Orphan Cleanup and CloseFile | [#1461](https://github.com/dokan-dev/dokany/issues/1461) | High |
| [GAP-08](#gap-08-dokangetaccesstoken-grants-generic_all-token-mutation-rights) | DokanGetAccessToken Grants GENERIC_ALL Token Mutation Rights | [#1350](https://github.com/dokan-dev/dokany/issues/1350) | High |
| [GAP-09](#gap-09-volume-lock-unlock-and-dismount-fsctls-lack-vcb-contract) | Volume Lock, Unlock, and Dismount FSCTLs Lack VCB Contract | [#1412](https://github.com/dokan-dev/dokany/issues/1412) | Medium |
| [GAP-10](#gap-10-volume-root-file_delete_on_close-poisons-root-fcb-state) | Volume Root FILE_DELETE_ON_CLOSE Poisons Root FCB State | [#1459](https://github.com/dokan-dev/dokany/issues/1459) | Medium |
| [GAP-11](#gap-11-zero-allocationsize-placeholders-skip-read-oplock-breaks) | Zero AllocationSize Placeholders Skip Read Oplock Breaks | [#1411](https://github.com/dokan-dev/dokany/issues/1411) | Medium |
| [GAP-13](#gap-13-dokannotifyxattrupdate-emits-attributes-instead-of-ea-filter) | DokanNotifyXAttrUpdate Emits Attributes Instead of EA Filter | Unfiled | Low |
| [GAP-15](#gap-15-dokannotifyrename-on-alternate-streams-diverges-from-ntfs) | DokanNotifyRename on Alternate Streams Diverges From NTFS | Unfiled | Low |
| [GAP-17](#gap-17-open-descendant-directory-rename-succeeds) | Open-Descendant Directory Rename Succeeds | Unfiled | Medium |
| [GAP-18](#gap-18-volume-label-and-filefsvolumeinformation-overflow-diverge-from-ntfs) | Volume Label and FileFsVolumeInformation Overflow Diverge From NTFS | [#1495](https://github.com/dokan-dev/dokany/issues/1495) | Medium |
| [GAP-20](#gap-20-ioctl_mountdev_link_created-and-link_deleted-accept-user-mode-callers) | IOCTL_MOUNTDEV_LINK_CREATED and LINK_DELETED Accept User-Mode Callers | [#1401](https://github.com/dokan-dev/dokany/issues/1401) | High |
| [GAP-21](#gap-21-fsctl_mountpoint_cleanup-accepts-unprivileged-and-filtered-admin-callers) | FSCTL_MOUNTPOINT_CLEANUP Accepts Unprivileged and Filtered-Admin Callers | [#1401](https://github.com/dokan-dev/dokany/issues/1401) | Medium |
| [GAP-26](#gap-26-ioctl_disk_get_length_info-hardcodes-500-mib-instead-of-dokan_default_disk_size) | IOCTL_DISK_GET_LENGTH_INFO Hardcodes 500 MiB Instead of DOKAN_DEFAULT_DISK_SIZE | Unfiled | Low |
| [GAP-27](#gap-27-ioctl_volume_get_volume_disk_extents-misreports-bounds-and-extent-length) | IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS Misreports Bounds and Extent Length | Unfiled | Medium |
| [GAP-28](#gap-28-ioctl_storage_query_property-checks-input-size-instead-of-output-size) | IOCTL_STORAGE_QUERY_PROPERTY Checks Input Size Instead of Output Size | Unfiled | Medium |
| [GAP-29](#gap-29-pre-mount-system-volume-information-rejection-is-case-sensitive) | Pre-Mount System Volume Information Rejection Is Case-Sensitive | [#1488](https://github.com/dokan-dev/dokany/issues/1488) | Medium |
| [GAP-31](#gap-31-dokandispatchwrite-skips-fsrtlchecklockforwriteaccess) | DokanDispatchWrite Skips FsRtlCheckLockForWriteAccess | [#894](https://github.com/dokan-dev/dokany/issues/894) | High |
| [GAP-32](#gap-32-iscacheddescendantfcb-uses-case-sensitive-prefix-matching) | IsCachedDescendantFcb Uses Case-Sensitive Prefix Matching | Unfiled | Medium |
| [GAP-33](#gap-33-unsynchronized-directory-rename-tears-notify-relative-names) | Unsynchronized Directory Rename Tears Notify Relative Names | [#1544](https://github.com/dokan-dev/dokany/issues/1544) | High |
| [GAP-34](#gap-34-canceled-oplock-break-wait-create-calls-ioremoveshareaccess-unconditionally) | Canceled Oplock-Break-Wait Create Calls IoRemoveShareAccess Unconditionally | Unfiled | High |
| [GAP-35](#gap-35-directory-enumeration-omits-reparsetag-from-easize-and-dwreserved0) | Directory Enumeration Omits ReparseTag From EaSize and dwReserved0 | [#716](https://github.com/dokan-dev/dokany/issues/716) | Medium |
| [GAP-36](#gap-36-network-mount-causes-fltmc-instances-to-fail-with-0x80070057) | Network Mount Causes fltmc instances to Fail With 0x80070057 | [#1305](https://github.com/dokan-dev/dokany/issues/1305) | Medium |
| [GAP-37](#gap-37-cleanup-dispatch-vs-completion-races-and-premature-file_action_removed) | Cleanup Dispatch-vs-Completion Races and Premature FILE_ACTION_REMOVED | [#1451](https://github.com/dokan-dev/dokany/issues/1451) | Medium |
| [GAP-38](#gap-38-concurrent-create-seteof-and-file-mapping-hang) | Concurrent Create, SetEOF, and File Mapping Hang | [#759](https://github.com/dokan-dev/dokany/issues/759) | High |
| [GAP-39](#gap-39-unwaited-network-unmount-broadcast-races-process-exit) | Unwaited Network Unmount Broadcast Races Process Exit | [#1326](https://github.com/dokan-dev/dokany/issues/1326) | Medium |
| [GAP-40](#gap-40-sec_image-section-creation-deadlocks-with-contended-create-completions) | SEC_IMAGE Section Creation Deadlocks With Contended Create Completions | [#1119](https://github.com/dokan-dev/dokany/issues/1119) | High |

<!-- markdownlint-enable MD013 -->

---

### GAP-01: Oplock-Break-Wait Create Cancellation Hang on Build 26100

**Tracking Issue:** [#1496](https://github.com/dokan-dev/dokany/issues/1496)

On Windows Server 2025 (build `26100`; the `os_min_build` / `os_max_build`
predicate also matches Windows 11 24H2 client build `26100`), canceling a
synchronous `IRP_MJ_CREATE` parked waiting for an oplock break
(`PendingRetryIrp` / `DokanRetryCreateAfterOplockBreak` /
`DokanQueueAsyncCancelCreateIrp`) hangs the guest past the 300 s CI idle
timeout and triggers host NMI crash capture. The non-canceling slices
(`OpenRequiringOplockReturnsCannotBreakOplock` and
`RetriedCreateAfterOplockBreakTimesOut`) remain unbaselined and run live on
build `26100`; only the two cancellation subtests below are skipped in the
baseline (and `CancelSuite.CancelSynchronousCreateBlockedInOplockBreakPreservesShareAccess`
under `GAP-34` also calls runtime `GTEST_SKIP()` on build `26100`) until
`#1496` narrows and fixes the hang. The former combined test passed on Windows
Server 2016 (`14393`), 2019 (`17763`), 2022 (`20348`), and Windows 11 25H2
(`26200`) under Driver Verifier. See also `GAP-32` in
`tests/fstest/CONFORMANCE_GAPS.md`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `CancelSuite.CancelSynchronousCreateBlockedInOplockBreak` (`dokan_driver`) (`skip_crash`, build `== 26100`)
- `CancelSuite.CancelSynchronousCreateRacesOplockBreakAck` (`dokan_driver`) (`skip_crash`, build `== 26100`)

<!-- markdownlint-enable MD013 -->

---

### GAP-02: Synchronous Create Cancellation Stalls Until Timeout on Build 26100

**Tracking Issue:** [#1497](https://github.com/dokan-dev/dokany/issues/1497)

On Windows build `26100` (Windows Server 2025 in CI; the `os_min_build` /
`os_max_build` predicate also matches Windows 11 24H2 client build `26100`),
`CancelSynchronousIo` against a gated synchronous `CreateFileW` parked inside
`ZwCreateFile` does not abort the pending create promptly; the caller waits for
the full 15 s Dokan IRP timeout (`ERROR_NO_SYSTEM_RESOURCES`). The test still
executes live on build `26100` and remains strict on builds `14393`, `17763`,
`20348`, and `26200`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `CancelSuite.CancelSynchronousCreateAtGate` (`dokan_driver`) (build `== 26100`)

<!-- markdownlint-enable MD013 -->

---

### GAP-03: Synchronous SetEndOfFile Cancellation Stalls on Windows Server

**Tracking Issue:** [#1498](https://github.com/dokan-dev/dokany/issues/1498)

On Windows Server 2016 (`14393`), 2019 (`17763`), 2022 (`20348`), and 2025
(`26100`; the `os_max_build` predicate also matches Windows 10/11 client builds
`<= 26100`), `CancelSynchronousIo` returns `TRUE` while a synchronous
`SetEndOfFile` (`FileEndOfFileInformation`) remains blocked until the 15 s
gate/IRP timeout. Passes on Windows 11 25H2 (`26200`) under Driver Verifier.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `CancelSuite.CancelSynchronousSetEndOfFileAtGate` (`dokan_driver`) (build `<= 26100`)

<!-- markdownlint-enable MD013 -->

---

### GAP-05: DokanGlobalEventRelease Short-Branch Odd-Length Alignment Bypass

**Tracking Issue:** [#1401](https://github.com/dokan-dev/dokany/issues/1401)

In `sys/notification.c` (`DokanGlobalEventRelease`), the short drive-letter
branch checks `(szMountPoint->Length / sizeof(WCHAR)) < 4` before checking
`Length == 0` or `(szMountPoint->Length % sizeof(WCHAR)) != 0`. `Length == 0`
and odd byte lengths in `{1, 3, 5, 7}` therefore bypass validation and release
the drive named by `Buffer[0]`. Executes live and fails with exit `3` (`XPASS`)
once alignment and non-zero length are enforced for all inputs.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.GlobalEventReleaseRejectsShortOddMountPointLength` (`dokan_driver`)
- `IoctlSecurityAndBoundsSuite.GlobalEventReleaseRejectsZeroMountPointLength` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-06: Timed-Out or Canceled Create Skips Orphan Cleanup and CloseFile

**Tracking Issue:** [#1461](https://github.com/dokan-dev/dokany/issues/1461)

When a pending `IRP_MJ_CREATE` times out or is canceled via
`CancelSynchronousIo` in `dokan3.sys` after user mode has already entered
`ZwCreateFile`, `DokanCompleteIrp` (`sys/event.c:729-745, 756-774, 848-855`)
discards the late `STATUS_SUCCESS` reply carrying a non-zero `Context` without
delivering synthetic `Cleanup` (`DeletePending == FALSE`) followed by
`CloseFile` callbacks. On build `26100`, `GAP-02` (`#1497`) can also delay
canceled-create completion until the 15 s IRP timeout
(`ERROR_NO_SYSTEM_RESOURCES`); if `GAP-06` is pruned before `GAP-02` is fixed,
add a build-`26100`-gated `GAP-02` entry for
`CancelSuite.CanceledCreateDeliversOrphanCleanupAndClose`. Executes live and
fails with exit `3` (`XPASS`) once orphaned create replies trigger clean
teardown.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `CancelSuite.CanceledCreateDeliversOrphanCleanupAndClose` (`dokan_driver`)
- `CancelSuite.TimedOutCreateDeliversOrphanCleanupAndClose` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-08: DokanGetAccessToken Grants GENERIC_ALL Token Mutation Rights

**Tracking Issue:** [#1350](https://github.com/dokan-dev/dokany/issues/1350)

In `sys/access.c` (`DokanGetAccessToken`), `ObOpenObjectByPointer` opens the
requestor's `ACCESS_TOKEN` in `KernelMode` with `GENERIC_ALL`, granting
user-mode handles token mutation rights (`WRITE_DAC`, `WRITE_OWNER`, `DELETE`,
`TOKEN_ADJUST_*`, and `TOKEN_ASSIGN_PRIMARY`). Executes live and fails with
exit `3` (`XPASS`) once the handle is narrowed to read/impersonation rights.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.RequestorTokenDoesNotGrantMutationRights` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-09: Volume Lock, Unlock, and Dismount FSCTLs Lack VCB Contract

**Tracking Issue:** [#1412](https://github.com/dokan-dev/dokany/issues/1412)

In `sys/fscontrol.c` (`DokanVolumeUserFsRequest`), `FSCTL_LOCK_VOLUME` and
`FSCTL_UNLOCK_VOLUME` return `STATUS_SUCCESS` unconditionally without tracking
single-handle volume lock ownership or rejecting concurrent opens, and
`FSCTL_DISMOUNT_VOLUME` falls through with `STATUS_INVALID_DEVICE_REQUEST`.
Executes live and fails with exit `3` (`XPASS`) once WDK FastFAT lock, unlock,
and dismount semantics are wired into `VcbCondition`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `TeardownAndMountSuite.VolumeDismountInvalidatesOpenHandles` (`dokan_driver`)
- `TeardownAndMountSuite.VolumeLockRejectsBusyAndConcurrentOpens` (`dokan_driver`)
- `TeardownAndMountSuite.VolumeUnlockOwnershipAndCloseAutoUnlock` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-10: Volume Root FILE_DELETE_ON_CLOSE Poisons Root FCB State

**Tracking Issue:** [#1459](https://github.com/dokan-dev/dokany/issues/1459)

In `sys/create.c:1375-1380` and `sys/cleanup.c:127-137`, opening the volume
root (`\` or its default directory index aliases `\::$INDEX_ALLOCATION` /
`\:$I30:$INDEX_ALLOCATION`, absolute or root-handle-relative; where
`sys/create.c:600-644` also omits the leading `\` for root-relative opens) with
`FILE_DELETE_ON_CLOSE` causes `DokanDispatchCleanup` to set
`DOKAN_FCB_STATE_DELETE_PENDING` on the FCB and deliver `DeletePending == TRUE`
on last-handle cleanup, poisoning subsequent root opens with
`STATUS_DELETE_PENDING` while any sibling handle pins the FCB. On live NTFS
(verified on Windows 10 `19045` and Windows 11 `26200`), these opens return
`STATUS_SUCCESS` without setting `DeletePending` (the tests pin `STATUS_SUCCESS`
with `DeletePending == FALSE`). Executes live and fails with exit `3` (`XPASS`)
once root opens suppress `DOKAN_DELETE_ON_CLOSE` /
`DOKAN_FCB_STATE_DELETE_PENDING` without poisoning.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `PagingAndFcbLockSuite.VolumeRootDeleteOnCloseDoesNotPoisonRootFcb` (`dokan_driver`)
- `PagingAndFcbLockSuite.VolumeRootIndexAllocationDeleteOnCloseDoesNotPoisonRootFcb` (`dokan_driver`)
- `PagingAndFcbLockSuite.VolumeRootRelativeIndexAllocationDeleteOnCloseDoesNotPoisonRootFcb` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-11: Zero AllocationSize Placeholders Skip Read Oplock Breaks

**Tracking Issue:** [#1411](https://github.com/dokan-dev/dokany/issues/1411)

In `sys/fileinfo.c:245-276` (`DokanCompleteQueryInformation`), userland-reported
`AllocationSize == 0` (`DOKAN_ALLOCATION_SIZE_ZERO`) is copied verbatim into
`AdvancedFCBHeader.AllocationSize` across `FileStandardInformation`,
`FileAllInformation`, and `FileNetworkOpenInformation`. As a result,
`DokanCommonLockControl` (`sys/lock.c:67-70`) skips oplock breaks for
byte-range locks past offset 0, `FsRtlCheckLockForOplockRequest`
(`sys/fscontrol.c:206-207`) ignores existing byte-range locks past offset 0 when
granting shared Read oplocks, and `FileAllocationInformation` truncation to 0
(`sys/fileinfo.c:619-624`) skips `MmCanFileBeTruncated` instead of returning
`STATUS_USER_MAPPED_FILE`. Executes live and fails with exit `3` (`XPASS`) once
`AdvancedFCBHeader.AllocationSize` is clamped to at least `FileSize`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `PagingAndFcbLockSuite.PlaceholderZeroAllocationSizeBreaksReadOplockAfterAllAndNetworkOpenQuery` (`dokan_driver`)
- `PagingAndFcbLockSuite.PlaceholderZeroAllocationSizeRejectsMappedAllocationTruncation` (`dokan_driver`)
- `PagingAndFcbLockSuite.PlaceholderZeroAllocationSizeRejectsReadOplockWhileLocked` (`dokan_driver`)
- `PagingAndFcbLockSuite.PlaceholderZeroAllocationSizeStillBreaksReadOplock` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-13: DokanNotifyXAttrUpdate Emits Attributes Instead of EA Filter

**Tracking Issue:** Unfiled

`DokanNotifyXAttrUpdate` (`dokan/dokan.c:1854-1858`) forwards
`FILE_NOTIFY_CHANGE_ATTRIBUTES` with `FILE_ACTION_MODIFIED` rather than
`FILE_NOTIFY_CHANGE_EA` (`0x00000080`), even though `dokan/dokan.h:1641`
documents it as reporting extended attribute changes. On Windows 11 (`26200`),
`ReadDirectoryChangesW` accepts `FILE_NOTIFY_CHANGE_EA`, times out on
`DokanNotifyXAttrUpdate`, and instead signals a parallel watcher registered for
`FILE_NOTIFY_CHANGE_ATTRIBUTES`. Executes live and fails with exit `3` (`XPASS`)
if behavior changes.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `NotificationSuite.NotifyXAttrUpdateDeliversEaChange` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-15: DokanNotifyRename on Alternate Streams Diverges From NTFS

**Tracking Issue:** Unfiled

`DokanNotifyRename` (`dokan/dokan.c:1860-1886`) sends
`FILE_NOTIFY_CHANGE_FILE_NAME` with `FILE_ACTION_RENAMED_OLD_NAME` and
`FILE_ACTION_RENAMED_NEW_NAME`. For paths containing `:`,
`DokanNotifyReportChangeForVcb` (`sys/dokan.c:519-548`) maps the filter to
`FILE_NOTIFY_CHANGE_STREAM_NAME`, leaves `FILE_ACTION_RENAMED_OLD_NAME` and
`FILE_ACTION_RENAMED_NEW_NAME` unconverted (only remapping `ADDED`, `REMOVED`,
and `MODIFIED`), and clears all non-stream filter bits. Watchers waiting on real
NTFS stream-rename events (`FILE_ACTION_MODIFIED` on the host file under
`FILE_NOTIFY_CHANGE_LAST_WRITE` and `FILE_ACTION_MODIFIED_STREAM` on the renamed
stream under `FILE_NOTIFY_CHANGE_STREAM_WRITE`) time out. Executes live and
fails with exit `3` (`XPASS`) if behavior changes. See also `GAP-13` in
`tests/fstest/CONFORMANCE_GAPS.md`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `NotificationSuite.NotifyPathAlternateDataStreamRename` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-17: Open-Descendant Directory Rename Succeeds

**Tracking Issue:** Unfiled

`DokanDispatchSetInformation` (`sys/fileinfo.c:693-830`) does not reject
renaming a directory while descendant handles (directory watchers or files)
remain open, unlike NTFS (`STATUS_ACCESS_DENIED` per `[MS-FSA]` 2.1.5.15.12; see
`RenameMoveTest.RenameDirectoryWithOpenDescendantFails` in `tests/fstest/`).
In addition, `DokanCompleteSetInformation` (`sys/fileinfo.c:957-974`) invokes
`DokanRenameFcb` (`sys/util/fcb.c:538-598`), replacing `FileName` only on the
renamed directory FCB and leaving open descendant FCB paths stale. The contract
tests below enforce `STATUS_ACCESS_DENIED` (with the directory preserved and
armed watchers kept active). Three active tests stay on the pre-fix allow path
until this gap is fixed and must be updated or retired alongside pruning this
entry (as must `GAP-32` and the ancestor half of `GAP-33`,
`NotificationSuite.AncestorDirectoryRenameNotifyRejectsTornNames`): the two
concurrency race tests
`NotificationSuite.AncestorDirectoryRenameRacesConcurrentNotify` and
`PagingAndFcbLockSuite.SlowPagingIoRacesSubtreeRenameSiblingOpsAndSizes`, plus
`PagingAndFcbLockSuite.OpenChildHandleSeesRenamedParentDirectory`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `NotificationSuite.AncestorDirectoryRenameWithOpenDescendantRejected` (`dokan_driver`)
- `PagingAndFcbLockSuite.RenameDirectoryWithOpenCachedDescendantRejected` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-18: Volume Label and FileFsVolumeInformation Overflow Diverge From NTFS

**Tracking Issue:** [#1495](https://github.com/dokan-dev/dokany/issues/1495)

Per `[MS-FSCC]` 2.5.5 and 2.5.9 (see also `GAP-31` in
`tests/fstest/CONFORMANCE_GAPS.md`), overflowing
`FileFsVolumeInformation` queries return `STATUS_BUFFER_OVERFLOW` with the full
untruncated `VolumeLabelLength` and `IoStatus.Information` equal to the buffer
length, odd `VolumeLabelLength` in `FileFsLabelInformation` returns
`STATUS_INVALID_VOLUME_LABEL`, and embedded NUL code units are accepted.
`DokanFsVolumeInformation` (`dokan/volume.c:178-190`, when `Dcb->VolumeLabel`
is `NULL`) returns `STATUS_SUCCESS` with truncated `VolumeLabelLength`;
`DokanCompleteQueryVolumeInformation` (`sys/volume.c:296-313`) rounds
`bytesToCopy` down to an even `WCHAR` count and reports truncated
`VolumeLabelLength`; and `DokanDispatchSetVolumeInformation`
(`sys/volume.c:352-365`) returns `STATUS_INVALID_PARAMETER` for odd lengths and
rejects embedded NULs with `STATUS_INVALID_VOLUME_LABEL`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.VolumeLabelAndQueryOverflowMatchNtfsContract` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-20: IOCTL_MOUNTDEV_LINK_CREATED and LINK_DELETED Accept User-Mode Callers

**Tracking Issue:** [#1401](https://github.com/dokan-dev/dokany/issues/1401)

`DiskDeviceControl` (`HandleMountDevLinkCreated` and
`HandleMountDevLinkDeleted` in `sys/device.c`), reachable on any volume handle
via `VolumeDeviceControl`, handles `IOCTL_MOUNTDEV_LINK_CREATED` and
`IOCTL_MOUNTDEV_LINK_DELETED` without checking `RequestorMode == KernelMode` or
caller authorization. A user-mode caller can send `IOCTL_MOUNTDEV_LINK_CREATED`
or `IOCTL_MOUNTDEV_LINK_DELETED`; sending the live `\DosDevices\<X>:` mount
point on `IOCTL_MOUNTDEV_LINK_DELETED` also enters `DokanEventRelease` in
`HandleMountDevLinkDeleted` synchronously while `DiskDeviceControlWithLock`
still holds `dcb->RemoveLock`, self-deadlocking in `IoReleaseRemoveLockAndWait`
(`sys/notification.c:395, 444`), so the test passes a non-matching path for
`LINK_DELETED` to stay live without hanging the runner. The xfail test expects
`STATUS_ACCESS_DENIED` (if a fix instead returns `STATUS_INVALID_DEVICE_REQUEST`
matching `sys/network.c:172-174`, update both this test and the coupled
truncated-input check in `DiskDeviceControlBoundsAndOutput` when pruning this
entry). When closing GAP-20, also update
`MountDevLinkCreatedRacesCreateAndQueries` and
`MountDevLinkCreatedRacesDebugLockAndVolumeGuid` to trigger reassignment through
Mount Manager instead of sending `IOCTL_MOUNTDEV_LINK_CREATED` from user mode.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.MountDevLinkIoctlsRejectUserModeCallers` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-21: FSCTL_MOUNTPOINT_CLEANUP Accepts Unprivileged and Filtered-Admin Callers

**Tracking Issue:** [#1401](https://github.com/dokan-dev/dokany/issues/1401)

`DokanGlobalUserFsRequest` (`sys/fscontrol.c:381-391`) rejects sandboxed and
sub-`SecurityImpersonation` callers and scopes cleanup to the caller's logon
`AuthenticationId` LUID and owner SID (opening verified links with kernel access
because `IoCreateSymbolicLink` assigns a protected descriptor without `DELETE`
for non-elevated users), but still returns `STATUS_SUCCESS` to unprivileged and
filtered-admin callers. Whether to require privileged callers or narrow the test
contract remains open under `#1401` because unprivileged `DokanCreateFileSystem`
calls `DokanMountPointsCleanUp` (`dokan/dokan.c:216`).

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.MountpointCleanupRejectsUnauthorizedCallers` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-26: IOCTL_DISK_GET_LENGTH_INFO Hardcodes 500 MiB Instead of DOKAN_DEFAULT_DISK_SIZE

**Tracking Issue:** Unfiled

`DiskDeviceControl` (`sys/device.c:120-130`) returns a hardcoded
`1024 * 1024 * 500` (500 MiB) for `IOCTL_DISK_GET_LENGTH_INFO`, disagreeing
with `DOKAN_DEFAULT_DISK_SIZE` (1 GiB, `sys/public.h:95`) returned by the
geometry and partition IOCTLs (`sys/device.c:42-74`).

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.DiskLengthInfoMatchesDefaultDiskSize` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-27: IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS Misreports Bounds and Extent Length

**Tracking Issue:** Unfiled

`DiskDeviceControl` (`sys/device.c:484-493`) returns `STATUS_INVALID_PARAMETER`
instead of `STATUS_BUFFER_TOO_SMALL` when the output buffer is smaller than
`sizeof(VOLUME_DISK_EXTENTS)`, and sets `NumberOfDiskExtents = 1` without
populating `Extents[0]` (`ExtentLength` stays `0`).

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.VolumeDiskExtentsChecksBoundsAndPopulatesExtent` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-28: IOCTL_STORAGE_QUERY_PROPERTY Checks Input Size Instead of Output Size

**Tracking Issue:** Unfiled

`DiskDeviceControl` (`sys/device.c:232-280`) calls `GET_IRP_BUFFER_OR_BREAK`
(lines 243 and 262), which validates `InputBufferLength` instead of
`OutputBufferLength` (`sys/util/irp_buffer_helper.h:105-107`). As a result, a
padded `StorageDeviceProperty` query with a 4-byte output returns
`STATUS_SUCCESS` with `0` bytes, a standard-sized `STORAGE_PROPERTY_QUERY` with
a full `STORAGE_DEVICE_DESCRIPTOR` output returns `STATUS_BUFFER_TOO_SMALL`,
and `PropertyExistsQuery` for `StorageDeviceUniqueIdProperty` returns
`STATUS_BUFFER_TOO_SMALL` with a standard-sized input.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.StorageQueryPropertyValidatesOutputBufferAndPopulatesDescriptor` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-29: Pre-Mount System Volume Information Rejection Is Case-Sensitive

**Tracking Issue:** [#1488](https://github.com/dokan-dev/dokany/issues/1488)

In the pre-mount (`!Vcb->HasEventWait`) branch of `DokanDispatchCreate`
(`sys/create.c:468-476`), `\System Volume Information` is matched via
case-sensitive `StartsWith` (unlike `snapvol.cfg`, which uses
`RtlEqualUnicodeString` with `CaseInsensitive = TRUE` at
`sys/create.c:480-481`). Case variants such as `\system volume information`
and `\SYSTEM VOLUME INFORMATION` fall through and receive `STATUS_SUCCESS`
dummy handles instead of `STATUS_NO_SUCH_FILE` (tracked under `#1488`, which
covers revisiting the hardcoded pre-mount denylist).

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `TeardownAndMountSuite.PreMountWindowRejectsSystemVolumeInformationCaseInsensitively` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-31: DokanDispatchWrite Skips FsRtlCheckLockForWriteAccess

**Tracking Issue:** [#894](https://github.com/dokan-dev/dokany/issues/894)

`DokanDispatchRead` (`sys/read.c:226-227`) enforces kernel byte-range locks via
`FsRtlCheckLockForReadAccess`, whereas `DokanDispatchWrite` never calls
`FsRtlCheckLockForWriteAccess` in either its inline (`sys/write.c:213-232`) or
large-write (`sys/write.c:266-289`, `> EVENT_CONTEXT_MAX_SIZE`) non-paging
branch. Non-paging writes overlapping another handle's exclusive or shared
byte-range lock succeed instead of failing with `ERROR_LOCK_VIOLATION`
(`STATUS_FILE_LOCK_CONFLICT`). See also `GAP-07` in
`tests/fstest/CONFORMANCE_GAPS.md`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `PagingAndFcbLockSuite.ExclusiveAndSharedByteRangeLockRejectsConflictingWrite` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-32: IsCachedDescendantFcb Uses Case-Sensitive Prefix Matching

**Tracking Issue:** Unfiled

`IsCachedDescendantFcb` (`sys/fileinfo.c:352-369`), called by
`FlushAllCachedFcb` (`sys/fileinfo.c:403-443`) on directory rename, calls
case-sensitive `StartsWith` (`sys/util/str.c:95-108` ->
`DokanCoreStartsWithUtf16` at `sys/core/path_rules.c:31-50`). Opening
`\PARENT\TREE\dirty2.bin` and renaming `\parent\tree` on a default
case-insensitive mount skips flushing the cached descendant prior to rename
completion because neither the renamed directory FCB nor the
`SL_OPEN_TARGET_DIRECTORY` parent FCB (`sys/create.c:679-686`, flushed at
`sys/fileinfo.c:702-712`) shares a case-sensitive prefix (root-level renames
mask this because `targetFcb` is `\`). Superseded if `GAP-17` rejects
open-descendant renames with `STATUS_ACCESS_DENIED`. See also `GAP-44` in
`tests/fstest/CONFORMANCE_GAPS.md`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `PagingAndFcbLockSuite.SubtreeRenameFlushesMixedCaseCachedDescendantBeforeClose` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-33: Unsynchronized Directory Rename Tears Notify Relative Names

**Tracking Issue:** [#1544](https://github.com/dokan-dev/dokany/issues/1544)

`DokanNotifyChangeDirectory` (`sys/directory.c:238-246`) registers the uncopied
`&fcb->FileName` `UNICODE_STRING` pointer in `FsRtlNotifyFullChangeDirectory`,
while `DokanCompleteSetInformation` (`sys/fileinfo.c:961-978, 1022-1023`) calls
`DokanRenameFcb` (`sys/util/fcb.c:552-566`) to overwrite `Fcb->FileName` without
holding `Vcb->NotifySync`. When `Fcb->FileName.Length` shrinks from the long
name (`name_a` + `"_"` + 180 `'b'`s) back to `name_a` while
`FsRtlNotifyFullReportChange` (`sys/dokan.c:554-560`) is formatting a matching
notification under `name_b`, the kernel slices past `name_a` + `"_"` and emits
the 180-`'b'` tail prepended to the relative filename (observed on Windows
Server 2016 build `14393` for watcher 0 in
`AncestorDirectoryRenameRacesConcurrentNotify`, emitting `FILE_ACTION_ADDED`
with the 180-`'b'` prefix followed by `\sub\n_...txt`). Marked
`allow_xpass: true` across all builds because the race is timing-sensitive and
lives in `dokan3.sys` on every Windows version. The primary
`*RacesConcurrentNotify` tests stay unbaselined and admit only that exact
shrink-torn suffix so access-violation counters, buffer framing, action masks,
sibling isolation, and post-race sentinel delivery remain unmasked; remove the
allowance and fold these companion tests back in once `GAP-33` is fixed (or
retire the ancestor pair alongside `GAP-17`).

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `NotificationSuite.AncestorDirectoryRenameNotifyRejectsTornNames` (`dokan_driver`) (`allow_xpass`)
- `NotificationSuite.WatchedDirectoryRenameNotifyRejectsTornNames` (`dokan_driver`) (`allow_xpass`)

<!-- markdownlint-enable MD013 -->

---

### GAP-34: Canceled Oplock-Break-Wait Create Calls IoRemoveShareAccess Unconditionally

**Tracking Issue:** Unfiled

When `DokanCheckShareAccess` fails with `STATUS_SHARING_VIOLATION` and
`FsRtlOplockBreakH` returns `STATUS_PENDING` (`sys/create.c:1026-1077`),
`DokanDispatchCreate` leaves before calling `IoUpdateShareAccess` or setting the
stack-local `unwindShareAccess` flag (`sys/create.c:1152-1160`). If the parked
create IRP is then canceled, `DokanRetryCreateAfterOplockBreak` routes it
through `DokanRegisterAsyncCreateFailure` (`sys/event.c:592-603`) and
`DokanCancelCreateIrp` (`sys/dispatch.c:54-86`) into `DokanCompleteCreate`
(`sys/create.c:1394-1402`), which unconditionally calls
`IoRemoveShareAccess(RequestContext->IrpSp->FileObject, &fcb->ShareAccess)` at
`sys/create.c:1397` even though share access was never added to the FCB. While a
metadata-only handle keeps `fcb->OpenCount >= 1`, closing the original holder
and opening the file exclusively fails with `STATUS_SHARING_VIOLATION`
(`0xC0000043`). The test skips strictly on Windows build `26100` to avoid the
`GAP-01` (`#1496`) guest hang until that issue is resolved, while executing live
as a plain `XFAIL` on all other builds under `--xpass-policy=fail`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `CancelSuite.CancelSynchronousCreateBlockedInOplockBreakPreservesShareAccess` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-35: Directory Enumeration Omits ReparseTag From EaSize and dwReserved0

**Tracking Issue:** [#716](https://github.com/dokan-dev/dokany/issues/716)

`DokanWriteDirectoryEntry` (`dokan/directory.c:134-155`) leaves `EaSize`
zero-initialized for `FileFullDirectoryInformation`,
`FileBothDirectoryInformation`, `FileIdFullDirectoryInformation`, and
`FileIdBothDirectoryInformation` even when `DOKAN_FIND_DATA::ReparseTag` is
populated alongside `FILE_ATTRIBUTE_REPARSE_POINT` (unlike
`FileIdExtdDirectoryInformation`, which writes `ReparsePointTag` at line 159).
Because Win32 `FindFirstFileW` copies `EaSize` into `WIN32_FIND_DATA::dwReserved0`
for reparse points, `dwReserved0` is also reported as `0`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IssueTrackingSuite.DirectoryEnumerationReportsSyntheticReparseTag` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-36: Network Mount Causes fltmc instances to Fail With 0x80070057

**Tracking Issue:** [#1305](https://github.com/dokan-dev/dokany/issues/1305)

While a volume mounted with `DOKAN_OPTION_NETWORK` is active, running
`fltmc.exe instances` reports `0x80070057` (`The parameter is incorrect`) and
recovers after the volume unmounts.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IssueTrackingSuite.NetworkMountKeepsFltmcInstancesHealthy` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-37: Cleanup Dispatch-vs-Completion Races and Premature FILE_ACTION_REMOVED

**Tracking Issue:** [#1451](https://github.com/dokan-dev/dokany/issues/1451)

Three related `IRP_MJ_CLEANUP` dispatch-vs-completion races are tracked here:

- `DokanCheckShareAccess` (`sys/create.c:292-293`) checks
  `DokanFCBIsPendingDeletion` at dispatch time, while `fcb->UncleanCount` is
  only incremented in `DokanCompleteCreate` (`sys/create.c:1357`) without
  re-checking delete-pending. Closing a `FILE_DELETE_ON_CLOSE` handle while a
  racing `IRP_MJ_CREATE` has already opened the node in user mode lets
  `DokanDispatchCleanup` (`sys/cleanup.c:155-182`) see
  `PendingCleanupCount == UncleanCount`, delete the file underneath the
  succeeding handle, and deliver `Cleanup(DeletePending=TRUE)` a second time
  when the racing handle closes.
- `DokanCompleteSetInformation` (`sys/fileinfo.c:939-949`) only sets
  `DOKAN_FCB_STATE_DELETE_PENDING` after user mode replies. Closing an
  overlapped handle while `FileDispositionInformation` (`DeleteFile=TRUE`) is
  parked in user mode lets `DokanDispatchCleanup` (`sys/cleanup.c:172-182`)
  observe `deletePending == FALSE` and leave the file present.
- `DokanDispatchCleanup` (`sys/cleanup.c:177-182`) invokes
  `DokanNotifyReportChange` with `FILE_ACTION_REMOVED` before dispatching
  `Cleanup(DeletePending=TRUE)` to user mode and waiting for it to return, so a
  directory watcher observes removal while the user-mode `Cleanup` callback is
  still in flight.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IssueTrackingSuite.CloseWhileOverlappedSetDispositionPendingStillDeletes` (`dokan_driver`) (`allow_xpass`)
- `IssueTrackingSuite.DeleteOnCloseCleanupDoesNotDeleteUnderInFlightCreate` (`dokan_driver`) (`allow_xpass`)
- `IssueTrackingSuite.FileActionRemovedDeferredUntilDeleteCleanupReturns` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-38: Concurrent Create, SetEOF, and File Mapping Hang

**Tracking Issue:** [#759](https://github.com/dokan-dev/dokany/issues/759)

Running concurrent `CreateFileW`, `SetEndOfFile`, `CreateFileMappingW`, and
`MapViewOfFile` loops against the same file hangs past 60 s on Windows 11 26200
under both `single_thread = true` and `single_thread = false`. Both variants are
marked `skip_crash: true` in baseline runs so CI guests do not hang; run either
directly with `--gtest_filter` (without `--baseline`) to reproduce.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `PagingAndFcbLockSuite.ParallelCreateSetEofAndFileMappingNoTimeoutMultiThread` (`dokan_driver`) (`skip_crash`)
- `PagingAndFcbLockSuite.ParallelCreateSetEofAndFileMappingNoTimeoutSingleThread` (`dokan_driver`) (`skip_crash`)

<!-- markdownlint-enable MD013 -->

---

### GAP-39: Unwaited Network Unmount Broadcast Races Process Exit

**Tracking Issue:** [#1326](https://github.com/dokan-dev/dokany/issues/1326)

`DokanBroadcastLink` (`dokan/mount.c:684-718`) submits `DokanBroadcastCallback`
(the caller of `BroadcastSystemMessage` for `DBT_DEVICEREMOVECOMPLETE`) to the
default process threadpool via `TrySubmitThreadpoolCallback(..., NULL)`, while
`OnDeviceIoCtlFailed` (`dokan/dokan.c:433-438`) signals `DeviceClosedWaitHandle`
as soon as `DokanNotifyUnmounted` returns. The module pin only guards against
DLL unload, not `ExitProcess`, so a process exiting immediately after
`DokanRemoveMountPoint` can terminate the worker before Explorer receives
`DBT_DEVICEREMOVECOMPLETE` (`DBTF_NET`). Marked `allow_xpass: true` because the
worker frequently wins the race on idle hosts; deterministic DOS-device and
logical-drive-bit cleanup remains unbaselined in
`NotificationSuite.NetworkDriveChildExitAfterUnmountCleansDrive`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `NotificationSuite.NetworkDriveChildExitAfterUnmountBroadcastsRemove` (`dokan_driver`) (`allow_xpass`)

<!-- markdownlint-enable MD013 -->

---

### GAP-40: SEC_IMAGE Section Creation Deadlocks With Contended Create Completions

**Tracking Issue:** [#1119](https://github.com/dokan-dev/dokany/issues/1119)

`DokanFilterCallbackAcquireForCreateSection` (`sys/dokan.c:167`, and
`DokanAcquireForCreateSection` at `sys/dokan.c:95`) acquires
`DokanFCBLockRW(ccb->Fcb)` exclusively during `CreateFileMappingW(SEC_IMAGE)`,
while `DokanCompleteCreate` (`sys/create.c:1309`) acquires `DokanFCBLockRW(fcb)`
on the user-mode pull thread completing a concurrent `IRP_MJ_CREATE` for the
same file. When the pull pool is exhausted by completing creates (observed under
`single_thread` on Windows Server 2025 `round=1`, `20294 ms`), the section
creation stalls waiting for the pull pool until the 15 s `IrpTimeout` cancels
the pending IRPs with `ERROR_NO_SYSTEM_RESOURCES` (`1450`). Marked
`allow_xpass: true` with no OS-build cap because the lock-ordering race is
timing-dependent (reported on Server 2016; passed on Windows 11 26200 and Server
2016/2019/2022, failed on Server 2025).

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `PagingAndFcbLockSuite.ImageSectionCreateWithContendedCreatesNoTimeout` (`dokan_driver`) (`allow_xpass`)

<!-- markdownlint-enable MD013 -->
