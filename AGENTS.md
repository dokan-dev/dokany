# Agent Guidelines

Read [`CONTRIBUTING.md`](CONTRIBUTING.md) for local build commands, coding
conventions, and PR checks, and [`scripts/ci/README.md`](scripts/ci/README.md)
for the GitHub Actions architecture.

## Non-Negotiable Release Invariant

Official Dokany releases are built and signed **locally on a maintainer's
Windows machine** because the EV code-signing certificate and Microsoft
Hardware Dev Center submission cannot run in GitHub Actions. See
[`RELEASING.md`](RELEASING.md) for the full contract and workflow.

- **Never** remove `scripts/build_and_release.ps1` or assume GitHub Actions
  replaces local releases.
- **Never** require `CI`, `GITHUB_*`, or `RUNNER_*` environment variables,
  Actions caches, or workflow artifacts inside standalone release scripts:
  `scripts/build_and_release.ps1`, `scripts/set_assembly_version.ps1`,
  `scripts/build.ps1`, `scripts/build_helper.ps1`, `scripts/sign.ps1`,
  `dokan_fuse/build.ps1`, `chocolatey/package.ps1`, or `chocolatey/release.ps1`.
- **Keep** `dokan_wix/dokan.ddf` and the Release signing hooks in
  `dokan_wix/DokanMSI_x64.wixproj`, `dokan_wix/DokanMSI_ARM64.wixproj`, and
  `dokan_wix/Bootstrapper/Bootstrapper.wixproj` working with local environment
  variables (`SIGNTOOL`, `SHA2_CERTTHUMBPRINT`, optional `SHA1_CERTTHUMBPRINT`).
- **Keep** `scripts/ci/build_and_package.ps1` separate for CI test-signing, and
  **never** add secrets, production signing keys, or self-hosted runners to
  `.github/workflows/build-and-test.yml`.

## Editing & Verification Reminders

- Do not reorder Windows or WDK `#include` blocks (`.clang-format` sets
  `SortIncludes: Never`).
- Keep C/C++ sources strictly pure ASCII with no UTF-8 BOM (enforced for
  non-`/utf-8` targets in CI to avoid MSVC `C4819`).
- Avoid PowerShell backtick line continuations in `.ps1` files for SonarCloud
  compatibility.
- When editing CI or release scripts, run `./scripts/ci/test_ci_scripts.sh`.
