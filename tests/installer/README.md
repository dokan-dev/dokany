# Dokan 3.x Installer Lifecycle and 2.x/3.x Coexistence Tests

`verify_installer_coexistence.ps1` is a standalone, elevated PowerShell test
harness that verifies Dokan 3.x installer hygiene, in-place `3.x` upgrades,
repair, clean uninstalls, and side-by-side coexistence with Dokan 2.x.

## Scenarios

<!-- markdownlint-disable MD013 -->

| Scenario | What It Verifies |
| :--- | :--- |
| `Lifecycle` | Fresh install, `System32`/`SysWOW64` DLL & driver layout and `FileVersion` (`dokan3.sys`, `dokan3.dll`, `dokannp3.dll`, `dokanfuse3.dll`), `Dokan3` service, `ProviderOrder`, `HKLM\SOFTWARE\Dokan\DokanLibrary3`, `DokanLibrary_3_<arch>` dependency key, CMake config/package registry state, `dokanctl /v` (`0x00000300`), live x64 + WOW64 x86 `memfs` I/O, silent repair restoring deleted `README.url` and `dokanctl.exe`, clean uninstall, and (`PostReboot`) zero leaks. |
| `Upgrade` | Fresh install of Dokan 3.x vA, in-place upgrade to vB (`0`/`3010`), preserved `Dokan3` service (no `DeleteFlag`) and single `ProviderOrder` token, downgrade vB -> vA blocked (bounded exit code + downgrade-rejection log), and (`PostReboot`) upgraded `dokan3.sys` and `System32`/`SysWOW64` `dokan3.dll`/`dokannp3.dll`/`dokanfuse3.dll` `FileVersion` + live `memfs` mount/I/O. |
| `CoexistenceUninstall3First` | Side-by-side install of Dokan 2.x + Dokan 3.x, concurrent `Dokan2`/`Dokan3` services and `ProviderOrder` tokens, simultaneous live `memfs` mounts with cross-volume isolation checks, uninstalling 3.x while verifying 2.x stays healthy and mounts cleanly, and (`PostReboot`) zero 3.x leaks with 2.x still booting and mounting cleanly. |
| `CoexistenceUninstall2First` | Same side-by-side matrix, uninstalling Dokan 2.x first and verifying Dokan 3.x stays healthy immediately and after reboot (with zero 2.x leaks). |
| `All` | Combined single-pass chain: install 3.x, verify layout and repair, optionally upgrade and test downgrade block, optionally install 2.x and verify concurrent mounts (or 3.x-only `memfs` mounts when 2.x is omitted), then uninstall 3.x while verifying 2.x survival and mount (and zero 3.x leaks + 2.x survival on `PostReboot`). |

<!-- markdownlint-enable MD013 -->

## Usage

Run from an elevated Administrator PowerShell session on a 64-bit Windows 10 /
Windows 11 / Windows Server 2016+ VM (never run installer uninstall tests on a
production workstation without a snapshot).

### Single-Pass Lifecycle Check

```powershell
.\tests\installer\verify_installer_coexistence.ps1 `
    -Dokan3Installer C:\pkg\DokanSetup.exe `
    -Scenario Lifecycle `
    -Phase Full `
    -ResultsJson C:\logs\lifecycle.json
```

### Split PreReboot / PostReboot Run (Recommended for CI & Clean Leak Audits)

<!-- markdownlint-disable MD013 -->

```powershell
# Phase 1: install, test coexistence, uninstall Dokan 3.x, verify Dokan 2.x survives
.\tests\installer\verify_installer_coexistence.ps1 `
    -Dokan3Installer C:\pkg\DokanSetup.exe `
    -Dokan2Installer C:\pkg\DokanSetup_2.3.1.1000.exe `
    -Scenario CoexistenceUninstall3First `
    -Phase PreReboot `
    -StateFile C:\ci\installer_state.json `
    -ResultsJson C:\logs\coex3_pre.json

# Cleanly reboot the guest VM here (e.g. Restart-Computer or shutdown /r; a hard
# power-reset trips System.NoNewBugChecks via EventLog 6008 / Kernel-Power 41)

# Phase 2: verify zero Dokan 3.x leaks and confirm surviving Dokan 2.x still mounts
.\tests\installer\verify_installer_coexistence.ps1 `
    -Scenario CoexistenceUninstall3First `
    -Phase PostReboot `
    -StateFile C:\ci\installer_state.json `
    -ResultsJson C:\logs\coex3_post.json `
    -CleanupSurvivor
```

<!-- markdownlint-enable MD013 -->

### Offline vs. Online Dokan 2.x Acquisition

- **Offline / CI VMs:** Pre-stage `DokanSetup.exe` (or `Dokan_x64.msi`) from
  Dokan `v2.3.1.1000` and pass `-Dokan2Installer <path>`.
- **Online developer VMs:** Omit `-Dokan2Installer` and pass `-DownloadDokan2`
  to download the official `v2.3.1.1000` `DokanSetup.exe` and verify its pinned
  SHA-256 digest before executing.

### Key Parameters

- `-Dokan3Installer` / `-Dokan3UpgradeInstaller`: `.exe` (`DokanSetup.exe`) or
  `.msi` (`Dokan_x64.msi` / `Dokan_ARM64.msi`).
- `-MountDrive2`, `-MountDrive3`, `-MountDrive3Wow64`: drive letters used for
  concurrent `memfs.exe` mounts (default `X`, `Y`, `Z`).
- `-InstallDevFiles`: default `$true` (required for `memfs.exe` live mount
  checks); pass `-InstallDevFiles:$false` to verify runtime-only MSI/bundle
  layouts (asserts dev headers, libs, samples, `LibraryPath` env vars, CMake
  config files, and `Kitware\CMake\Packages\Dokan` registry values are absent,
  and emits `SKIP` results for `memfs.exe` mount checks).
- `-CleanupSurvivor`: during coexistence and `All` `PostReboot` runs, also
  uninstalls the surviving Dokan version after verifying it boots and mounts
  cleanly.
- `-StateFile` / `-LogDir`: split-phase state JSON and installer/process log
  directory (default under `%TEMP%`: `dokan_installer_verify_state.json` and
  `dokan_installer_verify_logs`).
- `-SkipBugCheckAudit`: disables the `System.NoNewBugChecks` System event-log
  audit covering WER Event ID `1001` (BugCheck), EventLog Event ID `6008`
  (unexpected shutdown), and Kernel-Power Event ID `41` (enabled by default;
  fails the run if any matching event occurred since run start or `PreReboot`
  start).
- `-ResultsJson`: writes a structured JSON scorecard (`suite`, `scenario`,
  `phase`, `exit_code`, `summary`, and per-check `checks` array).
