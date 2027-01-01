# Releasing Dokany

Official Dokany releases are built and signed **locally on a maintainer's
Windows machine**, never in GitHub Actions. Kernel-mode driver submission to
Microsoft Hardware Dev Center requires an Extended Validation (EV) code-signing
certificate that cannot be stored on GitHub-hosted runners. GitHub Actions CI
produces **test-signed** builds only (using the public test certificate in
`cert/`).

## Standalone Release Contract

Keep the local release path runnable without GitHub Actions environment
variables (`CI`, `GITHUB_*`, `RUNNER_*`), Actions caches, or uploaded
artifacts. Do not delete or couple any of the following files to CI:

- `scripts/build_and_release.ps1` (end-to-end release entrypoint)
- `scripts/set_assembly_version.ps1` (version stamper reading `CHANGELOG.md`)
- `scripts/build.ps1` and `scripts/build_helper.ps1` (solution build and shared
  PowerShell helpers)
- `scripts/sign.ps1` (Authenticode signing with timestamping and retries)
- `dokan_fuse/build.ps1` (Cygwin x64 and MSYS2 `MINGW32` / `UCRT64` FUSE builds)
- `dokan_wix/dokan.ddf` (driver CAB manifest for Hardware Dev Center)
- `dokan_wix/DokanMSI_x64.wixproj`, `dokan_wix/DokanMSI_ARM64.wixproj`, and
  `dokan_wix/Bootstrapper/Bootstrapper.wixproj` (Release signing targets)
- `chocolatey/package.ps1` and `chocolatey/release.ps1` (`dokany3` packaging)

`scripts/ci/build_and_package.ps1` is strictly for CI test-signed artifacts and
must remain separate from `scripts/build_and_release.ps1`.

## Prerequisites

- **Visual Studio 2026** with **Desktop development with C++**,
  Spectre-mitigated libraries, the **Windows SDK**, and the **Windows Driver
  Kit** component.
- **`nuget.exe`** on `PATH` (restores pinned WDK NuGet packages in
  `sys/packages.config` and WiXCA packages in `dokan_wix/WiXCA/packages.config`;
  WiX v5 SDK packages restore via `msbuild /t:Restore`).
- **7-Zip** (`7z.exe` on `PATH` or under `%ProgramFiles%\7-Zip\7z.exe`).
- **Cygwin 64-bit** (`C:\cygwin64` or `CYGWIN_INST_DIR`) with `cmake`, `make`,
  `gcc-core`, `gcc-g++`, and `pkg-config`.
- **MSYS2** (`C:\msys64` or `MSYS2_INST_DIR`) with `make`,
  `mingw-w64-i686-gcc`, and `mingw-w64-ucrt-x86_64-gcc` (plus a native Windows
  `cmake.exe` from CMake or Visual Studio if `mingw-w64-*-cmake` is omitted).
- **Chocolatey** (`choco.exe` on `PATH`) if publishing `dokany3`.
- **Git submodules** checked out (`git submodule update --init --recursive`).

## Environment Variables

Ensure `DOKAN_SKIP_TIMESTAMP` is **unset** for official releases so all
signatures receive an RFC 3161 timestamp.

<!-- markdownlint-disable MD013 -->

| Variable | Required | Purpose |
| :--- | :--- | :--- |
| `SIGNTOOL` | Yes | Full path to `signtool.exe` |
| `SHA2_CERTTHUMBPRINT` | Yes | SHA-1 thumbprint of the SHA-256 code-signing certificate (user-mode binaries, MSIs, bundle) |
| `EV_CERTTHUMBPRINT` | Official release | SHA-1 thumbprint of the EV certificate to sign `dokan_wix\Dokan.cab` and strip `*.sys` test signatures |
| `SHA1_CERTTHUMBPRINT` | No | Optional legacy SHA-1 thumbprint for dual-signing PE/bundle outputs |
| `DOKAN_TIMESTAMP_URL` | No | RFC 3161 / Authenticode TSA URL (default: `http://timestamp.digicert.com`) |
| `CHOCO_API_KEY` | For Chocolatey | API key used by `chocolatey/release.ps1` to push `dokany3` |
| `CYGWIN_INST_DIR` | No | Custom Cygwin root (default: `C:\cygwin64`) |
| `MSYS2_INST_DIR` | No | Custom MSYS2 root (default: `C:\msys64`) |

<!-- markdownlint-enable MD013 -->

## Release Steps

1. Update the top version header in `CHANGELOG.md` (lines 1-10, 4-part format
   such as `3.0.0.1000`), and bump `PROJECT_NUMBER` in `documentations/Doxyfile`
   and the pinned `DOKAN_VERSION` assertion in
   `dokan/dokan_abi_static_asserts.c` (both still updated manually).
2. From the repository root in PowerShell, with the environment variables above
   set, run:

   ```powershell
   .\scripts\build_and_release.ps1
   ```

   Both Cygwin and MSYS2 (`MINGW32` + `UCRT64`) are required by default so an
   official release never silently drops FUSE DLLs. Pass `-AllowMissingFuse`
   only for partial non-release local builds.
3. When the script pauses after EV-signing `dokan_wix\Dokan.cab`, submit the
   CAB to Microsoft Hardware Dev Center for attestation/WHQL signing.
4. Extract the Microsoft-signed driver outputs (`dokan3.sys`, `dokan3.cat`, and
   `dokan.inf`) back into all four directories:
   - `x64\Release\Driver\sys\`
   - `ARM64\Release\Driver\sys\`
   - `x64\Debug\Driver\sys\`
   - `ARM64\Debug\Driver\sys\`

   Also replace the sibling `Driver\dokan3.sys` outside `sys\` in those four
   folders if you want `dokan.zip` to avoid carrying stripped copies alongside
   `Driver\sys\`.
5. Press `Enter` to rebuild the WiX v5 Release and Debug installers (logs are
   written to `msbuild-release.log` and `msbuild-debug.log`) and recreate
   `dokan_wix\dokan.zip`. Wait to answer the Chocolatey prompt.
6. Verify the generated artifacts under `dokan_wix\`:
   - `DokanSetup.exe` (signed Release bundle)
   - `DokanSetupDbg.exe` (Debug bundle; unsigned, matching 2.x)
   - `Dokan_x64.msi` and `Dokan_ARM64.msi` (signed Release MSIs; embedded
     `WiXCA.dll` stays unsigned, matching 2.x)
   - `dokan.zip` (full `Win32`, `x64`, and `ARM64` output trees)
7. Commit the version-stamped tracked files, push tag `v<version>`, and publish
   the GitHub release with all five assets above.
8. Confirm the Chocolatey prompt (`y`) only **after** the GitHub release assets
   are live, because `chocolatey/package.ps1` writes those release URLs and
   SHA-256 digests into `VERIFICATION.txt`. (Or run
   `.\chocolatey\release.ps1 <version>` separately later.)
