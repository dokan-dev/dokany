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
- `skip_crash: true` excludes a test from execution only on the pinned OS build
  range (`os_min_build` / `os_max_build`) where it triggers a kernel hang or
  BugCheck.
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
