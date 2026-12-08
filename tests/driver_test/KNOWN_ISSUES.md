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

<!-- markdownlint-enable MD013 -->
