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
  kernel hang or BugCheck.
- `allow_xpass: true` is reserved for genuine race conditions whose reproduction
  rate is nondeterministic; entries using it must still cite a `GAP-XX` section
  and a tracking issue.

---

## Executive Summary

<!-- markdownlint-disable MD013 -->

| Cluster | Title | Tracking Issue | Severity |
| :--- | :--- | :--- | :--- |
| [GAP-01](#gap-01-oplock-break-wait-create-cancellation-hang-on-build-26100) | Oplock-Break-Wait Create Cancellation Hang on Build 26100 | [#1496](https://github.com/dokan-dev/dokany/issues/1496) | Crash / Hang |
| [GAP-02](#gap-02-synchronous-create-cancellation-stalls-until-timeout-on-build-26100) | Synchronous Create Cancellation Stalls Until Timeout on Build 26100 | [#1497](https://github.com/dokan-dev/dokany/issues/1497) | High |
| [GAP-03](#gap-03-synchronous-setendoffile-cancellation-stalls-on-windows-server) | Synchronous SetEndOfFile Cancellation Stalls on Windows Server | [#1498](https://github.com/dokan-dev/dokany/issues/1498) | Medium |
| [GAP-04](#gap-04-mounted-callback-fires-before-pull-threads-set-haseventwait) | Mounted Callback Fires Before Pull Threads Set HasEventWait | [#1488](https://github.com/dokan-dev/dokany/issues/1488) | Medium |
| [GAP-05](#gap-05-dokanglobaleventrelease-short-branch-odd-length-alignment-bypass) | DokanGlobalEventRelease Short-Branch Odd-Length Alignment Bypass | [#1401](https://github.com/dokan-dev/dokany/issues/1401) | Medium |
| [GAP-06](#gap-06-timed-out-or-canceled-create-skips-orphan-cleanup-and-closefile) | Timed-Out or Canceled Create Skips Orphan Cleanup and CloseFile | [#1461](https://github.com/dokan-dev/dokany/issues/1461) | High |
| [GAP-07](#gap-07-volume-control-fsctls-lack-caller-authorization-checks) | Volume Control FSCTLs Lack Caller Authorization Checks | [#1401](https://github.com/dokan-dev/dokany/issues/1401) | High |
| [GAP-08](#gap-08-dokangetaccesstoken-grants-generic_all-token-mutation-rights) | DokanGetAccessToken Grants GENERIC_ALL Token Mutation Rights | [#1350](https://github.com/dokan-dev/dokany/issues/1350) | High |
| [GAP-09](#gap-09-volume-lock-unlock-and-dismount-fsctls-lack-vcb-contract) | Volume Lock, Unlock, and Dismount FSCTLs Lack VCB Contract | [#1412](https://github.com/dokan-dev/dokany/issues/1412) | Medium |
| [GAP-10](#gap-10-volume-root-file_delete_on_close-poisons-root-fcb-state) | Volume Root FILE_DELETE_ON_CLOSE Poisons Root FCB State | [#1459](https://github.com/dokan-dev/dokany/issues/1459) | Medium |
| [GAP-11](#gap-11-zero-allocationsize-placeholders-skip-read-oplock-breaks) | Zero AllocationSize Placeholders Skip Read Oplock Breaks | [#1411](https://github.com/dokan-dev/dokany/issues/1411) | Medium |
| [GAP-13](#gap-13-dokannotifyxattrupdate-emits-attributes-instead-of-ea-filter) | DokanNotifyXAttrUpdate Emits Attributes Instead of EA Filter | Unfiled | Low |
| [GAP-14](#gap-14-dokannotify-returns-true-after-unmount-completes) | DokanNotify* Returns TRUE After Unmount Completes | Unfiled | Low |
| [GAP-15](#gap-15-dokannotifyrename-on-alternate-streams-diverges-from-ntfs) | DokanNotifyRename on Alternate Streams Diverges From NTFS | Unfiled | Low |
| [GAP-16](#gap-16-fsctl_notify_path-accepts-empty-odd-length-and-relative-paths) | FSCTL_NOTIFY_PATH Accepts Empty, Odd-Length, and Relative Paths | Unfiled | Medium |
| [GAP-17](#gap-17-open-descendant-directory-rename-succeeds) | Open-Descendant Directory Rename Succeeds | Unfiled | Medium |
| [GAP-18](#gap-18-volume-label-and-filefsvolumeinformation-overflow-diverge-from-ntfs) | Volume Label and FileFsVolumeInformation Overflow Diverge From NTFS | Unfiled | Medium |
| [GAP-19](#gap-19-keepalive-open-and-activation-lack-authorization-checks) | Keepalive Open and Activation Lack Authorization Checks | [#1401](https://github.com/dokan-dev/dokany/issues/1401) | High |
| [GAP-20](#gap-20-ioctl_mountdev_link_created-and-link_deleted-accept-user-mode-callers) | IOCTL_MOUNTDEV_LINK_CREATED and LINK_DELETED Accept User-Mode Callers | [#1401](https://github.com/dokan-dev/dokany/issues/1401) | High |
| [GAP-21](#gap-21-fsctl_mountpoint_cleanup-lacks-caller-authorization-checks) | FSCTL_MOUNTPOINT_CLEANUP Lacks Caller Authorization Checks | [#1401](https://github.com/dokan-dev/dokany/issues/1401) | Medium |
| [GAP-22](#gap-22-fsctl_event_start-accepts-sandboxed-and-identification-callers) | FSCTL_EVENT_START Accepts Sandboxed and Identification Callers | [#1401](https://github.com/dokan-dev/dokany/issues/1401) | High |
| [GAP-23](#gap-23-fsctl_get_access_token-dereferences-non-create-irp-stack-parameters) | FSCTL_GET_ACCESS_TOKEN Dereferences Non-Create IRP Stack Parameters | Unfiled | Crash / Hang |
| [GAP-24](#gap-24-fsctl_event_process_n_pull-returns-success-on-trailing-fragment) | FSCTL_EVENT_PROCESS_N_PULL Returns Success on Trailing Fragment | Unfiled | Medium |
| [GAP-25](#gap-25-fsctl_event_start-skips-volumesecuritydescriptorlength-and-sd-validation) | FSCTL_EVENT_START Skips VolumeSecurityDescriptorLength and SD Validation | [#1401](https://github.com/dokan-dev/dokany/issues/1401) | High |
| [GAP-26](#gap-26-ioctl_disk_get_length_info-hardcodes-500-mib-instead-of-dokan_default_disk_size) | IOCTL_DISK_GET_LENGTH_INFO Hardcodes 500 MiB Instead of DOKAN_DEFAULT_DISK_SIZE | Unfiled | Low |
| [GAP-27](#gap-27-ioctl_volume_get_volume_disk_extents-misreports-bounds-and-extent-length) | IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS Misreports Bounds and Extent Length | Unfiled | Medium |
| [GAP-28](#gap-28-ioctl_storage_query_property-checks-input-size-instead-of-output-size) | IOCTL_STORAGE_QUERY_PROPERTY Checks Input Size Instead of Output Size | Unfiled | Medium |
| [GAP-29](#gap-29-pre-mount-system-volume-information-rejection-is-case-sensitive) | Pre-Mount System Volume Information Rejection Is Case-Sensitive | Unfiled | Medium |
| [GAP-30](#gap-30-fsctl_notify_path-accepts-regular-file-handles) | FSCTL_NOTIFY_PATH Accepts Regular File Handles | Unfiled | Medium |
| [GAP-31](#gap-31-dokandispatchwrite-skips-fsrtlchecklockforwriteaccess) | DokanDispatchWrite Skips FsRtlCheckLockForWriteAccess | Unfiled | High |
| [GAP-32](#gap-32-iscacheddescendantfcb-uses-case-sensitive-prefix-matching) | IsCachedDescendantFcb Uses Case-Sensitive Prefix Matching | Unfiled | Medium |
| [GAP-33](#gap-33-unsynchronized-directory-rename-tears-notify-relative-names) | Unsynchronized Directory Rename Tears Notify Relative Names | Unfiled | High |

<!-- markdownlint-enable MD013 -->

---

### GAP-01: Oplock-Break-Wait Create Cancellation Hang on Build 26100

**Tracking Issue:** [#1496](https://github.com/dokan-dev/dokany/issues/1496)

On Windows Server 2025 (build `26100`), canceling a synchronous `IRP_MJ_CREATE`
parked waiting for an oplock break (`PendingRetryIrp` /
`DokanRetryCreateAfterOplockBreak` / `DokanQueueAsyncCancelCreateIrp`) hangs the
guest past the 300 s CI idle timeout and triggers host NMI crash capture. The
same test passes on Windows Server 2016 (`14393`), 2019 (`17763`), 2022
(`20348`), and Windows 11 25H2 (`26200`) under Driver Verifier.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `CancelSuite.PendingRetryIrpOplockCancelRaces` (`dokan_driver`) (`skip_crash`, build `== 26100`)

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
(`26100`), `CancelSynchronousIo` returns `TRUE` while a synchronous
`SetEndOfFile` (`FileEndOfFileInformation`) remains blocked until the 15 s
gate/IRP timeout. Passes on Windows 11 25H2 (`26200`) under Driver Verifier.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `CancelSuite.CancelSynchronousSetEndOfFileAtGate` (`dokan_driver`) (build `<= 26100`)

<!-- markdownlint-enable MD013 -->

---

### GAP-04: Mounted Callback Fires Before Pull Threads Set HasEventWait

**Tracking Issue:** [#1488](https://github.com/dokan-dev/dokany/issues/1488)

`DokanCreateFileSystem` queues pull threads via `QueueIoEvent` and invokes
`DOKAN_OPERATIONS::Mounted` before the first `FSCTL_EVENT_PROCESS_N_PULL` sets
`Vcb->HasEventWait`. Opens issued immediately after `Mounted` fires can enter
`DokanDispatchCreate`'s pre-`IOCTL_EVENT_WAIT` dummy-handle branch (leaving
`FsContext2 == NULL`), causing subsequent `WriteFile` calls to fail
`DokanCheckCCB` with `ERROR_INVALID_PARAMETER`. Marked `allow_xpass: true`
because hitting the startup window across parallel mounts is a genuine race.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `TeardownAndMountSuite.MountCallbackGuaranteesDispatchReady` (`dokan_driver`) (`allow_xpass`)

<!-- markdownlint-enable MD013 -->

---

### GAP-05: DokanGlobalEventRelease Short-Branch Odd-Length Alignment Bypass

**Tracking Issue:** [#1401](https://github.com/dokan-dev/dokany/issues/1401)

In `sys/event.c` (`DokanGlobalEventRelease`), the short drive-letter branch
checks `(szMountPoint->Length / sizeof(WCHAR)) < 4` before checking
`(szMountPoint->Length % sizeof(WCHAR)) != 0`. An odd `Length` in `{1, 3, 5, 7}`
therefore bypasses WCHAR alignment validation and releases the drive named by
`Buffer[0]`. Executes live and fails with exit `3` (`XPASS`) once alignment is
enforced for all lengths.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.GlobalEventReleaseRejectsShortOddMountPointLength` (`dokan_driver`)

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

### GAP-07: Volume Control FSCTLs Lack Caller Authorization Checks

**Tracking Issue:** [#1401](https://github.com/dokan-dev/dokany/issues/1401)

In `sys/fscontrol.c`, `DokanDiskUserFsRequest` dispatches
`FSCTL_EVENT_PROCESS_N_PULL`, `FSCTL_EVENT_WRITE`, `FSCTL_RESET_TIMEOUT`,
`FSCTL_GET_ACCESS_TOKEN`, and `FSCTL_GET_VOLUME_METRICS`, and
`DokanVolumeUserFsRequest` dispatches `FSCTL_NOTIFY_PATH` without enforcing
caller authorization against the mount owner or administrator privileges.
Executes live and fails with exit `3` (`XPASS`) once unauthorized callers
receive `STATUS_ACCESS_DENIED`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.VolumeControlFsctlsRejectUnauthorizedCallers` (`dokan_driver`)
- `IoctlSecurityAndBoundsSuite.VolumeMetricsFsctlRejectsUnauthorizedCallers` (`dokan_driver`)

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

- `TeardownAndMountSuite.VolumeLockUnlockAndDismountContract` (`dokan_driver`)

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

`DokanNotifyXAttrUpdate` (`dokan/dokan.c:1844-1848`) forwards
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

### GAP-14: DokanNotify* Returns TRUE After Unmount Completes

**Tracking Issue:** Unfiled

`OnDeviceIoCtlFailed` (`dokan/dokan.c:441-454`) signals
`DeviceClosedWaitHandle` without closing `DokanInstance->NotifyHandle` (it stays
open until `DeleteDokanInstance` at `dokan/dokan.c:171-174`), and the
`FSCTL_NOTIFY_PATH` branch of `DokanVolumeUserFsRequest`
(`sys/fscontrol.c:337-375`) does not check `IsUnmountPendingVcb`. Calling
`DokanNotifyCreate`, `DokanNotifyDelete`, `DokanNotifyUpdate`,
`DokanNotifyXAttrUpdate`, or `DokanNotifyRename` after `DokanRemoveMountPoint`
and `DokanWaitForFileSystemClosed` return (prior to `DokanCloseHandle`)
therefore still returns `TRUE`. Executes live and fails with exit `3` (`XPASS`)
if behavior changes.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `NotificationSuite.NotifyPathAfterUnmountReturnsFalse` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-15: DokanNotifyRename on Alternate Streams Diverges From NTFS

**Tracking Issue:** Unfiled

`DokanNotifyRename` (`dokan/dokan.c:1850-1876`) sends
`FILE_NOTIFY_CHANGE_FILE_NAME` with `FILE_ACTION_RENAMED_OLD_NAME` and
`FILE_ACTION_RENAMED_NEW_NAME`. For paths containing `:`,
`DokanNotifyReportChange0` (`sys/dokan.c:515-545`) maps the filter to
`FILE_NOTIFY_CHANGE_STREAM_NAME`, leaves `FILE_ACTION_RENAMED_OLD_NAME` and
`FILE_ACTION_RENAMED_NEW_NAME` unconverted (only remapping `ADDED`, `REMOVED`,
and `MODIFIED`), and clears all non-stream filter bits. Watchers waiting on real
NTFS stream-rename events (`FILE_ACTION_MODIFIED` on the host file under
`FILE_NOTIFY_CHANGE_LAST_WRITE` and `FILE_ACTION_MODIFIED_STREAM` on the renamed
stream under `FILE_NOTIFY_CHANGE_STREAM_WRITE`) time out. Executes live and
fails with exit `3` (`XPASS`) if behavior changes.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `NotificationSuite.NotifyPathAlternateDataStreamRename` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-16: FSCTL_NOTIFY_PATH Accepts Empty, Odd-Length, and Relative Paths

**Tracking Issue:** Unfiled

`DOKAN_NOTIFY_PATH_INTERMEDIATE_SIZE_COMPARE`
(`sys/util/irp_buffer_helper.h:67-71`, invoked by
`GET_IRP_NOTIFY_PATH_INTERMEDIATE_OR_RETURN` at lines 115-118) and
`DokanVolumeUserFsRequest` (`sys/fscontrol.c:337-375`) check only that
`InputBufferLength` holds the header and `Length` payload bytes. Sending
`Length == 0`, an odd byte length (`3`), or a path without a leading `\`
(`no_slash.txt`) returns `STATUS_SUCCESS` instead of rejecting the request; in
addition, `DokanSearchWcharinUnicodeStringWithUlong` (`sys/util/str.c:170-175`)
compares a `WCHAR` offset against `MaximumLength` (in bytes). The test expects
exact `STATUS_INVALID_PARAMETER` with `IoStatus.Information == 0` without
disturbing an armed watcher. A fix that returns `STATUS_OBJECT_NAME_INVALID` for
non-rooted paths must not route through the watcher teardown at
`sys/fscontrol.c:371-373` (meant for the access-violation exception handler in
`DokanNotifyReportChange0` at `sys/dokan.c:561-571`); update the single expected
status for the non-rooted case when pruning this entry. Executes live and fails
with exit `3` (`XPASS`) if behavior changes.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `NotificationSuite.RawFsctlNotifyPathRejectsInvalidPathEncoding` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-17: Open-Descendant Directory Rename Succeeds

**Tracking Issue:** Unfiled

`DokanDispatchSetInformation` (`sys/fileinfo.c:698-835`) does not reject
renaming a directory while descendant handles (directory watchers or files)
remain open, unlike NTFS (`STATUS_ACCESS_DENIED` per `[MS-FSA]` 2.1.5.15.12; see
`RenameMoveTest.RenameDirectoryWithOpenDescendantFails` in `tests/fstest/`).
In addition, `DokanCompleteSetInformation` (`sys/fileinfo.c:961-978`) invokes
`DokanRenameFcb` (`sys/util/fcb.c:552-612`), replacing `FileName` only on the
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

**Tracking Issue:** Unfiled

Per `[MS-FSCC]` 2.5.5 and 2.5.9 (see also `GAP-31` in
`tests/fstest/CONFORMANCE_GAPS.md:1181-1219`), overflowing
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

### GAP-19: Keepalive Open and Activation Lack Authorization Checks

**Tracking Issue:** [#1401](https://github.com/dokan-dev/dokany/issues/1401)

`DokanDispatchCreate` (`sys/create.c:753-758`) returns `STATUS_SUCCESS` for
`BlockUserModeDispatch` handles (including `DOKAN_KEEPALIVE_FILE_NAME`) without
checking caller authorization (and share-access enforcement alone would not
block attribute-only opens such as `dwDesiredAccess = 0` in `dokan/dokan.c:947`
or `FILE_READ_ATTRIBUTES`), and `FSCTL_ACTIVATE_KEEPALIVE` in
`DokanVolumeUserFsRequest` (`sys/fscontrol.c:295-335`) performs no caller
authorization check. Unauthorized callers can open `DOKAN_KEEPALIVE_FILE_NAME`
on a live mount and activate keepalive on an unactivated volume (unmounting it
on close).

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.KeepaliveOpenAndActivateRejectUnauthorizedCallers` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-20: IOCTL_MOUNTDEV_LINK_CREATED and LINK_DELETED Accept User-Mode Callers

**Tracking Issue:** [#1401](https://github.com/dokan-dev/dokany/issues/1401)

`DiskDeviceControl` (`sys/device.c:381-482`), reachable on any volume handle
via `VolumeDeviceControl` (`sys/device.c:626-648`), handles
`IOCTL_MOUNTDEV_LINK_CREATED` and `IOCTL_MOUNTDEV_LINK_DELETED` without
checking `RequestorMode == KernelMode` or caller authorization. A user-mode
caller can send `IOCTL_MOUNTDEV_LINK_CREATED` or `IOCTL_MOUNTDEV_LINK_DELETED`;
sending the live `\DosDevices\<X>:` mount point on `IOCTL_MOUNTDEV_LINK_DELETED`
also enters `DokanEventRelease` (`sys/device.c:481`) synchronously while
`DiskDeviceControlWithLock` (`sys/device.c:583, 595-597`) still holds
`dcb->RemoveLock`, self-deadlocking in `IoReleaseRemoveLockAndWait`
(`sys/notification.c:395, 444`), so the test passes a non-matching path for
`LINK_DELETED` to stay live without hanging the runner. The xfail test expects
`STATUS_ACCESS_DENIED` (if a fix instead returns `STATUS_INVALID_DEVICE_REQUEST`
matching `sys/network.c:172-174`, update both this test and the coupled
truncated-input check in `DiskDeviceControlBoundsAndOutput` when pruning this
entry).

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.MountDevLinkIoctlsRejectUserModeCallers` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-21: FSCTL_MOUNTPOINT_CLEANUP Lacks Caller Authorization Checks

**Tracking Issue:** [#1401](https://github.com/dokan-dev/dokany/issues/1401)

`DokanGlobalUserFsRequest` (`sys/fscontrol.c:442-444`) invokes
`RemoveSessionDevices` (`sys/event.c:1005-1032`) on `FSCTL_MOUNTPOINT_CLEANUP`
without verifying caller authorization and returns `STATUS_SUCCESS` to
unauthorized, sandboxed, and identification-level callers.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.MountpointCleanupRejectsUnauthorizedCallers` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-22: FSCTL_EVENT_START Accepts Sandboxed and Identification Callers

**Tracking Issue:** [#1401](https://github.com/dokan-dev/dokany/issues/1401)

`DokanEventStart` (`sys/event.c:1037-1275`) lacks `IsSandboxedCallerToken` and
`SecurityImpersonation` checks (unlike `IsCallerPrivilegedSubjectContext` in
`sys/notification.c:539-556`, called by `DokanIsCallerPrivileged` at
`sys/notification.c:583-595`). Restricted, Low-IL, Untrusted-IL, AppContainer,
and `SecurityIdentification` callers with a handle to the global control device
all succeed with `DOKAN_MOUNTED`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.EventStartRejectsSandboxedAndIdentificationCallers` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-23: FSCTL_GET_ACCESS_TOKEN Dereferences Non-Create IRP Stack Parameters

**Tracking Issue:** Unfiled

`DokanGetAccessToken` (`sys/access.c:75-79`) reads
`irpEntry->RequestContext.IrpSp->Parameters.Create.SecurityContext->AccessState`
under `PendingIrp.ListLock` (`DISPATCH_LEVEL`) without checking
`MajorFunction == IRP_MJ_CREATE`. Passing the serial number of a pending
`IRP_MJ_READ` (aliasing `Parameters.Read.Length` as a pointer) triggers a
kernel crash on Windows 11 (`26200`) under Driver Verifier; marked
`skip_crash: true` until `MajorFunction == IRP_MJ_CREATE` is validated.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.NonCreateSerialGetAccessTokenRejected` (`dokan_driver`) (`skip_crash`)

<!-- markdownlint-enable MD013 -->

---

### GAP-24: FSCTL_EVENT_PROCESS_N_PULL Returns Success on Trailing Fragment

**Tracking Issue:** Unfiled

In `DokanCompleteIrp` (`sys/event.c:814-818`), when `AllowIpcBatching` is
enabled and trailing bytes smaller than `sizeof(EVENT_INFORMATION)` follow a
matched reply, the loop sets `badUsageByCaller = TRUE` and breaks without
updating `result` from `STATUS_SUCCESS`, even though `DokanUnmount` runs at
`sys/event.c:875-881`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.EventProcessNPullRejectsTrailingBatchFragment` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-25: FSCTL_EVENT_START Skips VolumeSecurityDescriptorLength and SD Validation

**Tracking Issue:** [#1401](https://github.com/dokan-dev/dokany/issues/1401)

`DokanEventStart` (`sys/event.c:1261-1267`) checks only
`VolumeSecurityDescriptorLength != 0` without enforcing
`VolumeSecurityDescriptorLength <= VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE` or
calling `RtlValidRelativeSecurityDescriptor` before `DokanSetVolumeSecurity`
(`sys/init.c:951-981`) passes the embedded buffer to `ZwSetSecurityObject` in
`KernelMode`. Both an oversized length (`VOLUME_SECURITY_DESCRIPTOR_MAX_SIZE +
1`) and a length truncated before the DACL mount successfully with
`DOKAN_MOUNTED`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.EventStartRejectsMalformedVolumeSecurityDescriptor` (`dokan_driver`)
- `IoctlSecurityAndBoundsSuite.EventStartRejectsOversizedVolumeSecurityDescriptorLength` (`dokan_driver`)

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

**Tracking Issue:** Unfiled

In the pre-mount (`!Vcb->HasEventWait`) branch of `DokanDispatchCreate`
(`sys/create.c:468-476`), `\System Volume Information` is matched via
case-sensitive `StartsWith` (unlike `snapvol.cfg`, which uses
`RtlEqualUnicodeString` with `CaseInsensitive = TRUE` at
`sys/create.c:480-481`). Case variants such as `\system volume information`
and `\SYSTEM VOLUME INFORMATION` fall through and receive `STATUS_SUCCESS`
dummy handles instead of `STATUS_NO_SUCH_FILE`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `TeardownAndMountSuite.PreMountWindowRejectsSystemVolumeInformationCaseInsensitively` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-30: FSCTL_NOTIFY_PATH Accepts Regular File Handles

**Tracking Issue:** Unfiled

`DokanVolumeUserFsRequest` (`sys/fscontrol.c:337-375`) verifies only that
`FileObject`, `CCB`, and `FCB` are non-null and valid before invoking
`DokanNotifyReportChange0`; it never checks `fcb->BlockUserModeDispatch` or
notification-file identity, so sending `FSCTL_NOTIFY_PATH` on a regular file
handle returns `STATUS_SUCCESS` instead of `STATUS_INVALID_PARAMETER`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `IoctlSecurityAndBoundsSuite.NotifyPathRejectedOnRegularFileHandle` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-31: DokanDispatchWrite Skips FsRtlCheckLockForWriteAccess

**Tracking Issue:** Unfiled

`DokanDispatchRead` (`sys/read.c:226-227`) enforces kernel byte-range locks via
`FsRtlCheckLockForReadAccess`, whereas `DokanDispatchWrite` never calls
`FsRtlCheckLockForWriteAccess` in either its inline (`sys/write.c:213-232`) or
large-write (`sys/write.c:266-289`, `> EVENT_CONTEXT_MAX_SIZE`) non-paging
branch. Non-paging writes overlapping another handle's exclusive or shared
byte-range lock succeed instead of failing with `ERROR_LOCK_VIOLATION`
(`STATUS_FILE_LOCK_CONFLICT`).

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
open-descendant renames with `STATUS_ACCESS_DENIED`.

<!-- markdownlint-disable MD013 -->

**Covered Tests:**

- `PagingAndFcbLockSuite.SubtreeRenameFlushesMixedCaseCachedDescendantBeforeClose` (`dokan_driver`)

<!-- markdownlint-enable MD013 -->

---

### GAP-33: Unsynchronized Directory Rename Tears Notify Relative Names

**Tracking Issue:** Unfiled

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
