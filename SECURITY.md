# Security Policy

## Supported Versions

| Version | Supported | Notes |
| --- | --- | --- |
| `3.0.x` (`master`, upcoming) | Yes | Active development; 64-bit Windows 10+ / Windows Server 2016+ |
| `2.3.x` (latest release) | Yes | Security fixes |
| `< 2.3` | No | Upgrade to the latest release |

## Reporting a Vulnerability

Because Dokany includes a Windows kernel-mode filesystem driver (`dokan3.sys` /
`dokan2.sys`), **please do not report security vulnerabilities in public GitHub
issues or discussions.**

Instead, report vulnerabilities privately through
[GitHub Private Vulnerability Reporting](https://github.com/dokan-dev/dokany/security/advisories/new).

To help us triage and fix the issue quickly, please include:

- Affected Dokany version and component (`sys`, `dokan`, `dokan_np`, `dokan_fuse`, `dokan_wix`, or samples).
- Windows version and CPU architecture (`x64` / `ARM64` / `WOW64`).
- Clear reproduction steps or a minimal proof of concept.
- Crash dump or WinDbg `!analyze -v` output if the issue triggers a bugcheck (BSOD).
- Brief assessment of the security impact (e.g., local privilege escalation, kernel pool corruption, arbitrary file access, denial of service).

Dokany is maintained by volunteers on a best-effort basis. We will acknowledge
reports as soon as possible, work with you to validate and prepare a fix, and
coordinate disclosure once patched binaries are available.
