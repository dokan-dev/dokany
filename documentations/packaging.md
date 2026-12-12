# Packaging Applications with Dokan 3.x

This guide documents how downstream installers, WiX Burn bundles, and enterprise
deployment tools can detect, bundle, upgrade, and reference-count Dokan 3.x.

## Supported Platforms and Runtime Dependencies

- **Minimum OS:** 64-bit Windows 10 (1507+, build `10240`+) / Windows 11 /
  Windows Server 2016+.
- **Architectures:** `x64` (`Dokan_x64.msi`, includes WOW64 `Win32` user-mode
  libraries in `SysWOW64` and `x86/`) and `ARM64` (`Dokan_ARM64.msi`).
  `Dokan_x86.msi` is not shipped in Dokan 3.x.
- **C Runtime:** All MSVC-built Dokan 3.x user-mode binaries link the CRT
  statically (`/MT`). No Visual C++ Redistributable package is required.
  Optional Cygwin/MSYS2 FUSE libraries depend on their own runtimes.
- **Side-by-side coexistence:** Dokan 3.x uses distinct driver, service, device,
  DLL, environment variable, and MSI GUID namespaces (`dokan3.sys`, `Dokan3`,
  `dokan3.dll`, `dokannp3.dll`, `dokanfuse3.dll`, `DokanLibrary3`) and installs
  side by side with Dokan 2.x without interference.
- **Offline driver copy:** `%DokanLibrary3%\driver\` retains the signed
  `dokan3.sys`, `dokan3.cat`, and `dokan.inf` files for enterprise/WinPE or
  manual deployment, while the MSI deploys `System32\drivers\dokan3.sys`
  directly and registers the `Dokan3` service and network provider in-process.

## Stable Identifiers (Dokan 3.x)

<!-- markdownlint-disable MD013 -->

| Identifier | Value |
| :--- | :--- |
| Bundle `UpgradeCode` | `{256D8EFB-C76D-40F5-8446-4F11E6B96188}` |
| Bundle `ProviderKey` | `{9CEE2379-285C-4D18-A9BF-829BAD2CBC45}` |
| `Dokan_x64.msi` `UpgradeCode` | `{8B1AFC87-833E-45AB-A28E-A5C35BFEFF8C}` |
| `Dokan_x64.msi` Dependency Key | `DokanLibrary_3_x64` |
| `Dokan_ARM64.msi` `UpgradeCode` | `{DFC9202B-E1D1-4779-9E06-7964A15FE817}` |
| `Dokan_ARM64.msi` Dependency Key | `DokanLibrary_3_ARM64` |
| Default `INSTALLDIR` | `%ProgramFiles%\Dokan\DokanLibrary-3\` |
| Discovery Registry Key (64-bit HKLM) | `HKLM\SOFTWARE\Dokan\DokanLibrary3` |

<!-- markdownlint-enable MD013 -->

## Detecting Installed Dokan 3.x and Pending Reboots

### 1. From an MSI or WiX Burn Bundle (Recommended)

Use Windows Installer `UpgradeCode` discovery (`util:ProductSearch` in WiX Burn
or `<Upgrade>` / `MsiEnumRelatedProducts` in an MSI) to query the installed
version without hardcoding per-release `ProductCode` GUIDs (WiX v5
auto-generates a fresh `ProductCode` on every MSI build):

<!-- markdownlint-disable MD013 -->

```xml
<!-- WiX v5 Burn Bundle (xmlns:util="http://wixtoolset.org/schemas/v4/wxs/util") -->
<util:ProductSearch
  Id="Dokan3X64VersionSearch"
  UpgradeCode="{8B1AFC87-833E-45AB-A28E-A5C35BFEFF8C}"
  Result="version"
  Variable="DOKAN3_X64_VERSION" />

<util:RegistrySearch
  Id="Dokan3RebootPendingSearch"
  Root="HKLM"
  Key="SYSTEM\CurrentControlSet\Services\Dokan3"
  Value="DeleteFlag"
  Result="value"
  Bitness="always64"
  Variable="DOKAN3_REBOOT_PENDING" />
```

<!-- markdownlint-enable MD013 -->

### 2. From Custom Bootstrappers, Scripts, or Applications

Dokan 3.x writes a stable 64-bit registry key removed cleanly on uninstall:

- Key: `HKLM\SOFTWARE\Dokan\DokanLibrary3` (always open with `KEY_WOW64_64KEY`
  from 32-bit processes)
- Values (`REG_SZ`):
  - `Version` — 4-part version string (e.g. `3.0.0.1000`)
  - `InstallDir` — installed root folder (matches `%DokanLibrary3%`)
  - `ProductCode` — active MSI `ProductCode`
  - `UpgradeCode` — architecture `UpgradeCode`
  - `Architecture` — `x64` or `ARM64`

To verify that Dokan 3 is not waiting for a reboot after a previous uninstall,
check `HKLM\SYSTEM\CurrentControlSet\Services\Dokan3\DeleteFlag` (`REG_DWORD`):
a value of `1` means Windows must reboot before `dokan3.sys` can be
reinstalled.

## Chaining Dokan 3.x with Reference Counting (WiX Burn)

Both `Dokan_x64.msi` and `Dokan_ARM64.msi` register a stable major-version
dependency provider (`DokanLibrary_3_x64` and `DokanLibrary_3_ARM64`) via WiX
`<Provides>` (`WixDependencyProvider`). When multiple applications chain
`Dokan_x64.msi` in their WiX Burn bundles:

1. Burn registers each application bundle under
   `HKLM\SOFTWARE\Classes\Installer\Dependencies\DokanLibrary_3_x64\Dependents`.
2. Upgrading one application to a newer `3.x` MSI upgrades Dokan in place while
   preserving all other applications' dependent registrations.
3. Uninstalling one application leaves Dokan 3 installed while any other
   dependent remains registered, and removes Dokan 3 automatically when the last
   dependent is uninstalled.

Minimal WiX v5 Burn chain example:

<!-- markdownlint-disable MD013 -->

```xml
<Chain>
  <!-- IMAGE_FILE_MACHINE_AMD64 = 34404 -->
  <MsiPackage
    SourceFile="Dokan_x64.msi"
    InstallCondition="(VersionNT64 AND NOT NativeMachine) OR (NativeMachine = 34404)"
    Compressed="yes"
    Visible="no">
    <MsiProperty Name="MSIUNINSTALLSUPERSEDEDCOMPONENTS" Value="1" />
    <MsiProperty Name="INSTALLDEVFILES" Value="0" />
  </MsiPackage>

  <!-- IMAGE_FILE_MACHINE_ARM64 = 43620 -->
  <MsiPackage
    SourceFile="Dokan_ARM64.msi"
    InstallCondition="NativeMachine = 43620"
    Compressed="yes"
    Visible="no">
    <MsiProperty Name="MSIUNINSTALLSUPERSEDEDCOMPONENTS" Value="1" />
    <MsiProperty Name="INSTALLDEVFILES" Value="0" />
  </MsiPackage>
</Chain>
```

<!-- markdownlint-enable MD013 -->

> **Note:** Avoid forcing Dokan uninstallation from custom non-Burn installers
> unless you know no other application on the machine uses Dokan 3.x.

## Silent Install, Repair, Minor Upgrades, and Exit Codes

- **Silent runtime install (MSI):**
  `msiexec /i Dokan_x64.msi /qn /norestart /l*v dokan_install.log`
  (pass `INSTALLDEVFILES=1` on a fresh install to include headers, import libs,
  PDBs, samples, and CMake package configuration files; when Dokan 3.x is
  already installed -- same version or upgrade, since `MajorUpgrade` migrates
  feature states -- also pass
  `ADDLOCAL=DokanDriverFeature,DokanDevFeature,DokanLibBFeature,DokanPDBFeature`
  alongside `INSTALLDEVFILES=1`).
- **Silent bundle install (`DokanSetup.exe`):**
  `DokanSetup.exe /quiet /norestart /log dokan_install.log`
  (pass `DevFilesCheckbox=0` to omit development files, or `InstallFolder=...`
  to customize the install directory; both options are also available in the
  interactive **Options** dialog).
- **Repair:**
  `DokanSetup.exe /repair /quiet /norestart` or
  `msiexec /i Dokan_x64.msi REINSTALL=ALL REINSTALLMODE=omus /qn /norestart`
  (use `REINSTALLMODE=amus` to force replacing all files including an in-use
  `dokan3.sys`, which returns `3010`; avoid `msiexec /f` for silent repairs
  because `/f` ignores `/norestart` and `REBOOT=ReallySuppress` and can trigger
  an unattended reboot `1641`).
- **In-place `3.x` minor/patch upgrades:**
  Running a newer `3.x` `DokanSetup.exe` or `Dokan_x64.msi` / `Dokan_ARM64.msi`
  directly over an existing `3.x` installation performs an atomic MSI
  `MajorUpgrade` (`Schedule="afterInstallInitialize"`). In-place upgrades
  require an increasing 4-part version; installing an equal or lower 4-part
  version (including a rebuilt MSI with a different auto-generated
  `ProductCode` at the same 4-part version) is blocked until the existing build
  is uninstalled. When `dokan3.sys` is loaded before the upgrade, Windows
  Installer updates the on-disk driver files, preserves the `Dokan3` service and
  `ProviderOrder`, and exits with code `3010` (`ERROR_SUCCESS_REBOOT_REQUIRED`)
  so the new driver loads on a single reboot. When `dokan3.sys` is stopped and
  neither `dokan3.sys` nor `dokannp3.dll` is held open by another process (such
  as Explorer/WNet), replacement completes with exit code `0` and no reboot.
- **Common exit codes:**
  - `0` (`ERROR_SUCCESS`) — completed without reboot.
  - `3010` (`ERROR_SUCCESS_REBOOT_REQUIRED`) — completed; reboot required to
    swap or finish removing the loaded kernel driver.
  - `1603` (`ERROR_INSTALL_FAILURE`) — check the install log (common causes:
    pending reboot from an earlier uninstall, downgrade attempt, unsupported
    OS/architecture, or a conflicting non-MSI `Dokan3` service).

## CMake Package Discovery (`find_package(Dokan)`)

When installed with development files (`INSTALLDEVFILES=1`, enabled by default
in `DokanSetup.exe` and via `--params="'/DevFiles'"` in Chocolatey), Dokan 3.x
installs relocatable CMake config files under
`%DokanLibrary3%\lib\cmake\Dokan\` and registers the installation in the CMake
Windows Package Registry (`HKLM\SOFTWARE\Kitware\CMake\Packages\Dokan`, plus
the WOW6432Node view on `x64` for 32-bit CMake / `REGISTRY_VIEW 32` discovery).

```cmake
cmake_minimum_required(VERSION 3.15)
project(my_dokan_fs LANGUAGES C)

find_package(Dokan 3.0 CONFIG REQUIRED)
add_executable(my_dokan_fs main.c)
target_link_libraries(my_dokan_fs PRIVATE Dokan::dokan)
```

- **Targets:** `Dokan::dokan` (native Win32/NT library) and optional
  `Dokan::fuse` (selectable via `COMPONENTS fuse`).
- **Architecture selection:** `DokanConfig.cmake` automatically resolves `x64`,
  `x86` (`-A Win32` on an `x64` SDK), or `ARM64` import libraries and DLLs.
- **Version matching:** `DokanConfigVersion.cmake` enforces `SameMajorVersion`
  for single versions (`3.x` satisfies `find_package(Dokan 3.0)` and rejects
  `2.0` or `4.0`). Version ranges (`3.0...<4.0`, inclusive precision-matched
  upper bounds such as `3.0...3.0`, and cross-major ranges such as `2.0...3.5`)
  are also supported.
- **Explicit prefix override:** Pass `-DCMAKE_PREFIX_PATH=<DokanLibrary-3>` or
  `-DDokan_DIR=<DokanLibrary-3>\lib\cmake\Dokan` when building against an
  unregistered or admin-extracted SDK (`msiexec /a`).
- **Runtime DLL loading:** Prefer loading the MSI-installed `dokan3.dll` from
  `System32`/`SysWOW64` rather than copying `$<TARGET_FILE:Dokan::dokan>` or
  `$<TARGET_RUNTIME_DLLS:...>` next to your production executable (see
  [Application DLL Deployment Recommendation][dll-deploy]).

[dll-deploy]: #application-dll-deployment-recommendation

## Chocolatey Package (`dokany3`)

The `dokany3` Chocolatey package bundles both `Dokan_x64.msi` and
`Dokan_ARM64.msi`, selects the native 64-bit MSI at install time, and installs
the runtime silently (`/qn /norestart`):

```powershell
# Runtime only (default, INSTALLDEVFILES=0)
choco install dokany3

# Runtime + headers, import libraries, PDBs, samples, and CMake config
choco install dokany3 --params="'/DevFiles'"
```

`dokany3` installs side by side with `dokany2`.

## Application DLL Deployment Recommendation

Dokan installs `dokan3.dll` globally into `System32` (and `SysWOW64` on `x64`).
Prefer using the MSI-installed system DLL so in-place `3.x` upgrades keep
`dokan3.dll` and `dokan3.sys` synchronized. `DokanMain` enforces exact equality
on `DOKAN_DRIVER_VERSION` (`sys/public.h`) and returns `DOKAN_VERSION_ERROR` on
mismatch. If an application ships a private `dokan3.dll` next to its executable,
that copy must match the installed driver's `DOKAN_DRIVER_VERSION` and be
updated alongside Dokan releases.
