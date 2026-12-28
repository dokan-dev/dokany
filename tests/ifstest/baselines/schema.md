<!-- markdownlint-disable MD043 -->

# HLK IFSTest Baseline Manifest Schema (`schema_version: 1`)

This document describes the JSON schema, validation rules, evaluation semantics,
and maintenance workflow for Windows Hardware Lab Kit (HLK) `ifstest.exe` xfail
baseline manifests evaluated by
[`scripts/ifstest_baseline.ps1`](../../../scripts/ifstest_baseline.ps1) and
[`scripts/run_ifstest.ps1`](../../../scripts/run_ifstest.ps1).

## Purpose

An IFSTest baseline manifest tracks **known, expected HLK IFSTest failures** per
filesystem implementation and mount mode (for example, `memfs_drive`,
`mirror_drive`, or `mirror_junction`) so CI detects regressions immediately and
tracks pass/fail progress across Windows Server versions and architectures.

Key principles:

- **Baselined tests still execute on every run.** Known failures run normally
  and classify as `XFAIL` (exit `0`), so hangs, crashes, or regressions in any
  other test still fail CI.
- **Fixes and stale entries surface immediately as exit `3`.** When a
  deterministic baselined test starts passing (`XPASS`), or when an active
  baseline entry does not appear in an unfiltered run (`unobserved_xfails`,
  such as a resolved group-level setup failure or a skipped group),
  `run_ifstest.ps1` exits with code `3` (under the default `-XpassPolicy fail`)
  so stale entries and silent group skips are caught promptly.
- **Failure-mode drift is caught via `expected_statuses` and `expected_variants`.**
  Every xfail entry must pin `expected_statuses`; any observed non-`00000000`
  status code outside that list classifies as an unexpected `FAIL` (exit `1`)
  rather than `XFAIL`. Multi-variant tests may also pin `expected_variants` so a
  failing variant outside the pinned set classifies as `FAIL` (exit `1`).
- **Session / process setup regressions, missing groups, and truncation are
  never masked.** `C0000095` (`IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE`) on
  `SetOwnerSecurityTest`, `DirectoryTraverseTest`, or `<unknown>` always
  classifies as an unmaskable `FAIL` (exit `1`), even if listed in a baseline or
  run with `-FailurePolicy warn`. Zero parsed tests, malformed records, any
  missing group listed in `expected_groups` (on unfiltered runs), or any test
  group that terminates without `40000006` (`IFSTEST_INFO_END_OF_GROUP`) or a
  group-level setup failure record always fail with exit code `2`.
- **Group-setup failures are never dropped as trailers.** Only records with
  status `40000006` (`IFSTEST_INFO_END_OF_GROUP`) are treated as group trailers.
  Group-level failures where `Test == Group` (such as
  `FileInformation.FileInformation` with `C0000012`) are evaluated as normal
  test records and also surface a warning listing the affected groups whose
  remaining tests did not execute.
- **Duplicate critical fields fail closed.** A record block with duplicate
  `Status:`, `Group:`, or `TestVariant:` fields is recorded in
  `malformed_blocks` and fails with exit code `2`. An empty `40000006` group
  trailer with zero executed test records (such as `FileSystemControlVolume`
  when all of its tests are excluded via `-t`) is not treated as malformed, but
  does not satisfy `expected_groups`, so an expected group with zero executed
  tests still fails with exit code `2` via `missing_groups`.
- **Cleanup warnings are tracked separately.** Empty-name `IfsTestRtl` records
  with status `4000000C` (`IFSTEST_INFO_PROBLEM_IN_CLEANUP`) are captured in
  `cleanup_warnings` rather than failing or masking individual test outcomes.
- **Known HLK malformed failure normalization.** When HLK `ifstest.exe` emits a
  blank `Test:` and blank `Group:` record with `Status: 00000000
  (IFSTEST_SUCCESS)` and the exact `{Msg# oplocks!stinfbrk!18}` description
  (with no duplicate fields and no `IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE`
  hit), `scripts/ifstest_baseline.ps1` normalizes it to
  `OpLocks.OplockSetInfoBreakTest` with reserved synthetic failure status
  `E0000018` (`IFSTEST_MALFORMED_STINFBRK_18`). Raw (non-synthetic) blocks
  carrying `E0000018` and all other blank or missing-name records still fail
  closed as `malformed_blocks` with exit code `2`.
- **Exact canonical test IDs only.** Every test ID must match
  `<Group>.<TestName>` (`^[A-Za-z0-9_]+\.[A-Za-z0-9_]+$`). Wildcards (`*`, `?`)
  and whitespace are rejected.

## Top-Level Schema

```json
{
  "schema_version": 1,
  "description": "Human-readable description of this baseline file",
  "targets": {
    "<target_name>": { ... }
  }
}
```

| Field | Type | Required | Description |
| :--- | :--- | :---: | :--- |
| `schema_version` | integer | Yes | Must be `1`. |
| `description` | string | No | Optional summary of the manifest. |
| `targets` | object | Yes | Non-empty map of target names to definitions. |

Runtime manifest loading rejects UTF-8 BOMs, invalid JSON, unknown schema
fields, invalid types, and inheritance cycles with exit code `2`. Strict RFC
8259 syntax and canonical formatting for committed manifests (no duplicate
object keys, no comments or trailing commas, LF line endings, trailing newline,
canonical key ordering, and lexicographically sorted `xfails`) are enforced in
CI by `scripts/ci/test_ci_scripts.sh`.

## Target Object Schema

```json
{
  "abstract": false,
  "extends_file": "dokan_common.json",
  "extends": "dokan_base",
  "description": "Optional target description",
  "expected_groups": [
    "Security",
    "FileInformation"
  ],
  "remove_xfails": [
    "GroupName.InheritedTestPassingOnThisTarget"
  ],
  "xfails": {
    "GroupName.TestName": { ... }
  }
}
```

<!-- markdownlint-disable MD013 -->

| Field | Type | Required | Description |
| :--- | :--- | :---: | :--- |
| `abstract` | boolean | No | Default `false`. Abstract targets serve as reusable bases and cannot be selected directly via `-BaselineTarget`. |
| `extends` | string | No | Name of a parent target to inherit `xfails` and `expected_groups` from. Multi-level inheritance is supported; cycles fail with exit `2`. |
| `extends_file` | string | No | Relative (or absolute) path to another manifest file containing the parent named by `extends` (for example, `dokan_common.json`). Requires `extends`. |
| `description` | string | No | Optional human-readable description of the mount/target mode. |
| `expected_groups` | array of strings | No | Optional non-empty list of unique HLK IFSTest group names (`^[A-Za-z0-9_]+$`, excluding `IfsTestRtl`) expected to run on unfiltered invocations. Inherited from the parent target unless overridden. Any missing expected group fails with exit `2` (never downgraded by `-FailurePolicy warn`), catching silently skipped zero-xfail groups. |
| `xfails` | object | No | Map of exact canonical HLK IFSTest IDs (`Group.TestName`) to xfail entry objects. Child entries override parent entries with the same ID. |
| `remove_xfails` | array of strings | No | Exact test IDs inherited from the parent that pass or do not execute on this child target. Requires `extends`, every ID must exist in the resolved parent, and an ID cannot appear in both `remove_xfails` and `xfails` of the same target. |

<!-- markdownlint-enable MD013 -->

If `-BaselineTarget` is omitted, `run_ifstest.ps1` automatically selects the
sole non-abstract target in the manifest (or exits `2` if zero or multiple
concrete targets exist).

## Xfail Entry Schema

```json
{
  "reason": "Root cause explanation grounded in WDK/NTFS/HLK behavior",
  "expected_statuses": ["C0000014"],
  "expected_variants": ["00000002"],
  "os_min_build": 17763,
  "os_max_build": 20348,
  "arch": ["x64", "x86"],
  "allow_xpass": false
}
```

<!-- markdownlint-disable MD013 -->

| Field | Type | Required | Description |
| :--- | :--- | :---: | :--- |
| `reason` | string | Yes | Non-empty explanation of why the test fails on this target. |
| `expected_statuses` | array of strings | Yes | Required non-empty list of unique 8-digit uppercase hex HLK IFSTest `Status` field codes (`^[0-9A-F]{8}$`, excluding `00000000` and `40000006`). These are IFSTest `Status` codes -- **not** `LastNtStatus` or `ExpectedNtStatus` NTSTATUS values, even though both use `C000xxxx` hex codes. Every observed non-`00000000` status across all blocks of the test must be in this list; otherwise the test classifies as `FAIL` (`status_mismatch: true`). |
| `expected_variants` | array of strings | No | Optional non-empty list of unique 8-digit uppercase hex HLK IFSTest `TestVariant` IDs (`^[0-9A-F]{8}$`, parsed from the leading hex token of `TestVariant`). When present, every failing block must report a `TestVariant` in this list; otherwise the test classifies as `FAIL` (`variant_mismatch: true`). |
| `os_min_build` | uint32 | No | Entry applies only when the host Windows build is `>= os_min_build`. |
| `os_max_build` | uint32 | No | Entry applies only when the host Windows build is `<= os_max_build`. Must satisfy `os_min_build <= os_max_build` when both are set. |
| `arch` | array of strings | No | Non-empty list of unique values in `{"x64", "x86", "arm64"}`. Entry applies only when the tested sample architecture (`-Arch`) is in this list (omitted = matches all architectures). |
| `allow_xpass` | boolean | No | Default `false`. Escape hatch for known intermittent/racy tests: a pass classifies as `XPASS_ALLOWED` (exit `0`) rather than `XPASS` (exit `3`). |

<!-- markdownlint-enable MD013 -->

## Evaluation Outcomes and Exit Codes

For each parsed test (`Group.TestName`, aggregating multiple blocks/variants):

- `PASS`: all blocks returned `00000000` (`IFSTEST_SUCCESS`) and no active xfail
  entry applies.
- `XFAIL`: one or more blocks returned a non-`00000000` status, an active xfail
  entry applies, the failure is not unmaskable, every observed failure status
  matches `expected_statuses`, and (when `expected_variants` is specified) every
  failing block's `TestVariant` matches `expected_variants`.
- `XPASS`: all blocks returned `00000000` while an active xfail entry with
  `allow_xpass: false` applies.
- `XPASS_ALLOWED`: all blocks returned `00000000` while an active xfail entry
  with `allow_xpass: true` applies.
- `FAIL`: any unbaselined failure, any status-code mismatch against
  `expected_statuses`, any variant mismatch against `expected_variants`, or any
  unmaskable `C0000095` failure on `SetOwnerSecurityTest`,
  `DirectoryTraverseTest`, or `<unknown>`.

Exit code summary:

<!-- markdownlint-disable MD013 -->

| Exit Code | Meaning | Downgraded by `-FailurePolicy warn`? |
| :---: | :--- | :---: |
| `0` | All tests passed or matched expected xfails (or only `XPASS_ALLOWED` / `-XpassPolicy warn` / filtered-run unobserved entries). | N/A |
| `1` | Unmaskable `C0000095` failure, or unexpected `FAIL` / status mismatch / variant mismatch. | Unmaskable `C0000095`: **No**. Normal `FAIL`: Yes (warns, exits `0`). |
| `2` | Invalid manifest/arguments, zero parsed tests, truncated group, missing expected group, or malformed record. | **No**. |
| `3` | Disallowed `XPASS` or unobserved active baseline entry (on unfiltered runs) under `-XpassPolicy fail`. | Yes (warns, exits `0`). |

<!-- markdownlint-enable MD013 -->

Evaluation precedence order (highest to lowest):

1. Unmaskable `C0000095` (`IFSTEST_SETUP_PROCESS_CREATEPROC_FAILURE`) on
   `SetOwnerSecurityTest`, `DirectoryTraverseTest`, or `<unknown>` -> exit `1`
   (never downgraded).
2. Zero parsed tests, truncated group missing `40000006`, missing group listed
   in `expected_groups` (on unfiltered runs), or malformed record -> exit `2`
   (never downgraded).
3. Unexpected `FAIL`, `expected_statuses` mismatch, or `expected_variants`
   mismatch -> exit `1` (or exit `0` with warning under `-FailurePolicy warn`).
4. Disallowed `XPASS`, or unobserved active baseline entry on an unfiltered run
   (no `+t`/`+g`/`/t`/`/g` inclusion switch) -> exit `3` under
   `-XpassPolicy fail` (or exit `0` with warning under `-XpassPolicy warn` or
   `-FailurePolicy warn`).
5. Otherwise -> exit `0`.

When `run_ifstest.ps1` runs without `-Baseline`, it still parses the output and
exits `1` on any recorded test failure or guarded `C0000095` setup failure (or
`2` on zero parsed tests, truncated groups, or malformed records); pass
`-FailurePolicy warn` to downgrade non-unmaskable test failures to warnings.

Stderr output and non-zero `ifstest.exe` exit codes always fail the run
regardless of `-FailurePolicy`, but stdout is still parsed and evaluated first
(with stderr records filtered out and streamed with a `[stderr] ` prefix).
Stderr output overrides the final exit code to `1`; otherwise a non-zero
`ifstest.exe` exit code overrides the evaluated exit code as is (and is
recorded in `native_exit_code` so formatters label it as a failure rather than
`XPASS` or `UNOBSERVED`, even when the native code is `3`). With `-Baseline`,
the console scorecard and any `-JsonOut` report are written with that final
exit code before `run_ifstest.ps1` exits.

Active baseline entries that do not appear in the run output are always listed
under `unobserved_xfails` in the console scorecard, warnings, and JSON report.
On unfiltered runs (such as CI), unobserved active entries fail with exit code
`3` under `-XpassPolicy fail` so fixed group-level failures (like
`FileInformation.FileInformation`), silently skipped groups, or renamed HLK
tests are caught immediately. Groups or tests explicitly excluded on the
invocation command line via `-g` or `-t` are omitted from `missing_groups` and
`unobserved_xfails`. On ad-hoc inclusion-filtered runs (`+t`, `+g`, `/t`, or
`/g`), `expected_groups` is skipped and unobserved entries warn without
failing. Single-test inclusion runs (`+t` or `/t`) also suppress the missing
`40000006` end-of-group check because `ifstest.exe` omits group trailers when
running individual tests.

## Governance for `allow_xpass`

Because `allow_xpass: true` suppresses automatic CI `XPASS` (exit `3`)
notifications when an intermittent test passes:

- **Pin `expected_statuses` on every `allow_xpass: true` entry.** For example,
  `FileLocking.LockKeyTest` pins `["C0000095"]` so transient
  `CreateProcessWithLogonW` flakes do not break CI while real byte-range lock
  regressions (`C000001E`, etc.) still fail immediately.
- **Manually prune entries after fixing the underlying race.** Contributors
  fixing an intermittent failure should remove the entry from the baseline JSON
  and verify clean passes across the Windows Server matrix.

## Maintenance Guidelines

1. **Keep abstract bases clean.** Shared `dokan3.sys` and HLK harness gaps
   (plus the shared `expected_groups` inventory) live once in
   [`dokan_common.json`](dokan_common.json) (`dokan_base`) and are inherited via
   `extends_file` by both [`dokan_memfs.json`](dokan_memfs.json) and
   [`dokan_mirror.json`](dokan_mirror.json). Keep mount-mode-specific entries in
   their respective child targets (`mirror_base`, `mirror_volume_base`,
   `mirror_junction`, `memfs_drive`).
2. **Never baseline tests or expected groups excluded by `-t` or `-g`.** Tests
   or groups excluded in `samples/memfs_test.ps1` or `samples/mirror_test.ps1`
   must not appear in resolved concrete targets or `expected_groups` (enforced
   via PowerShell AST cross-check in `scripts/ci/test_ifstest_baseline.ps1`).
3. **Deterministic JSON formatting.** Use 2-space indentation, lexicographically
   sorted keys inside `xfails` (and sorted `expected_groups` / `remove_xfails`),
   canonical key ordering, LF line endings, and a single trailing newline
   without a UTF-8 BOM. Run the canonical formatter/linter after hand edits:

   ```sh
   python3 scripts/ci/lint_ifstest_baselines.py --write
   python3 scripts/ci/lint_ifstest_baselines.py --check
   ```

4. **Running locally:**

   ```powershell
   .\samples\memfs_test.ps1 `
     -ResultsDir ".\fstest-results" `
     -IfsTestFailurePolicy enforce `
     -IfsTestXpassPolicy fail

   .\samples\mirror_test.ps1 `
     -ConfigNames @('drive', 'dirJunction') `
     -ResultsDir ".\fstest-results"
   ```

   To validate baseline manifests and CI helpers without booting a Windows VM:

   ```sh
   ./scripts/ci/test_ci_scripts.sh
   ```

5. **External overlays:** Out-of-tree filesystems can inherit from an upstream
   target using `extends_file`:

   ```json
   {
     "schema_version": 1,
     "description": "Custom filesystem IFSTest overlay",
     "targets": {
       "custom_drive": {
         "extends_file": "dokan_memfs.json",
         "extends": "memfs_drive",
         "remove_xfails": [
           "FileInformation.TimeStampTest"
         ],
         "xfails": {
           "Security.SetSaclSecurityTest": {
             "reason": "SACL storage not implemented on custom backend",
             "expected_statuses": ["C000001E"]
           }
         }
       }
     }
   }
   ```
