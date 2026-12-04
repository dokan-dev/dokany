<#
.SYNOPSIS
    Stamps Dokan product and API versions from CHANGELOG.md across the repo.

.DESCRIPTION
    Reads the first 4-part version (Major.Minor.Build.Revision) from the top 10
    lines of CHANGELOG.md and updates:
      - dokan_wix/version.xml  (ProductCode* GUIDs, MajorVersion, BaseVersion, BuildVersion)
      - Resource scripts       (FILEVERSION, PRODUCTVERSION, FileVersion, ProductVersion)
      - Dokan.props            (DOKANAPIVersion, DOKANVersion)
      - dokan/dokan.h          (DOKAN_VERSION, DOKAN_MAJOR_API_VERSION)
      - sys/public.h           (DOKAN_MAJOR_API_VERSION)

    Writes UTF-8 without BOM and preserves each file's existing line endings
    (CRLF vs LF). Supports -WhatIf to preview changes without modifying files.

.EXAMPLE
    .\scripts\set_assembly_version.ps1

.EXAMPLE
    .\scripts\set_assembly_version.ps1 -WhatIf

.EXAMPLE
    .\scripts\set_assembly_version.ps1 -ChangelogPath .\CHANGELOG.md -VersionXmlPath .\dokan_wix\version.xml -RepoRoot .
#>
[CmdletBinding(SupportsShouldProcess = $true)]
param(
    [string]$ChangelogPath = '',
    [string]$VersionXmlPath = '',
    [string]$RepoRoot = '',
    [DateTime]$Timestamp = [DateTime]::Now
)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

# Keep files BOM-free (validate-ci requires pure-ASCII C/C++ sources outside /utf-8 targets).
$script:Utf8NoBom = New-Object System.Text.UTF8Encoding($false)

# Tracked Win32 resource scripts containing VS_VERSION_INFO version fields.
# Keep in sync with `git ls-files '*.rc'` (verified by scripts/ci/test_ci_scripts.sh).
$script:ResourceFiles = @(
    'dokan/dokan.rc',
    'dokan_fuse/src/dokanfuse.rc',
    'dokan_np/dokan_np.rc',
    'sys/dokan.rc'
)

function Resolve-ExistingPath {
    [CmdletBinding()]
    [OutputType([string])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,
        [Parameter(Mandatory = $true)]
        [ValidateSet('Leaf', 'Container')]
        [string]$PathType,
        [Parameter(Mandatory = $true)]
        [string]$Description
    )

    if (-not (Test-Path -LiteralPath $Path -PathType $PathType)) {
        throw "$Description not found: $Path"
    }
    # Resolve against PowerShell's $PWD before calling [System.IO.File] APIs,
    # which otherwise resolve relative paths against [Environment]::CurrentDirectory.
    return (Resolve-Path -LiteralPath $Path).ProviderPath
}

function Get-DokanChangelogVersion {
    [CmdletBinding()]
    [OutputType([version])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path
    )

    $resolvedPath = Resolve-ExistingPath -Path $Path -PathType Leaf -Description 'Changelog file'
    $lines = [System.IO.File]::ReadAllLines($resolvedPath, $script:Utf8NoBom)
    $versionRegex = [regex]'\b[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,5}\.[0-9]{1,5}\b'

    $limit = [Math]::Min(10, $lines.Length)
    for ($i = 0; $i -lt $limit; $i++) {
        if ([string]::IsNullOrEmpty($lines[$i])) {
            continue
        }
        $match = $versionRegex.Match($lines[$i])
        if ($match.Success) {
            return [version]::Parse($match.Value)
        }
    }
    throw "No 4-part version found in the first 10 lines of $resolvedPath"
}

function Update-VersionXml {
    [CmdletBinding(SupportsShouldProcess = $true)]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,
        [Parameter(Mandatory = $true)]
        [version]$ProductVersion,
        [Parameter(Mandatory = $true)]
        [DateTime]$Now
    )

    $resolvedPath = Resolve-ExistingPath -Path $Path -PathType Leaf -Description 'Version XML file'
    $raw = [System.IO.File]::ReadAllText($resolvedPath, $script:Utf8NoBom)
    $newline = if ($raw.Contains("`r`n")) { "`r`n" } else { "`n" }
    $hasTrailingNewline = $raw.EndsWith("`n")

    $lines = $raw -split "\r?\n"
    if ($hasTrailingNewline -and $lines.Length -gt 0 -and $lines[$lines.Length - 1] -eq '') {
        $lines = @($lines[0..($lines.Length - 2)])
    }

    # ProductCode GUID layout: {XXXXXXXX-XXXX-MMmm-BBBB-yyMMddHHmmss}
    # Preserves each architecture's 8-4 prefix and stamps hex Major/Minor/Build + local-time yyMMddHHmmss digits.
    $dateDigits = $Now.ToString('yyMMddHHmmss', [System.Globalization.CultureInfo]::InvariantCulture)
    $guidSuffix = '{0:X2}{1:X2}-{2:X4}-{3}' -f $ProductVersion.Major, $ProductVersion.Minor, $ProductVersion.Build, $dateDigits
    $baseVersion = "$($ProductVersion.Major).$($ProductVersion.Minor).$($ProductVersion.Build)"
    $buildPadded = $ProductVersion.Revision.ToString('0000', [System.Globalization.CultureInfo]::InvariantCulture)

    $ignoreCase = [System.Text.RegularExpressions.RegexOptions]::IgnoreCase
    $productCodeRx = [regex]::new('^(\s*<\?define\s+ProductCode(?:X86|X64|ARM64)="\{[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-)[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}(\}"\s*\?>\s*)$', $ignoreCase)
    $majorRx = [regex]::new('^(\s*<\?define\s+MajorVersion=")[^"]*("\s*\?>\s*)$', $ignoreCase)
    $baseRx = [regex]::new('^(\s*<\?define\s+BaseVersion=")[^"]*("\s*\?>\s*)$', $ignoreCase)
    $buildRx = [regex]::new('^(\s*<\?define\s+BuildVersion=")[^"]*("\s*\?>\s*)$', $ignoreCase)

    $productCodeCount = 0
    $sawMajor = $false
    $sawBase = $false
    $sawBuild = $false

    for ($i = 0; $i -lt $lines.Length; $i++) {
        $line = $lines[$i]
        if ($productCodeRx.IsMatch($line)) {
            $lines[$i] = $productCodeRx.Replace($line, ('${1}' + $guidSuffix + '${2}'), 1)
            $productCodeCount++
        } elseif ($majorRx.IsMatch($line)) {
            $lines[$i] = $majorRx.Replace($line, ('${1}' + $ProductVersion.Major + '${2}'), 1)
            $sawMajor = $true
        } elseif ($baseRx.IsMatch($line)) {
            $lines[$i] = $baseRx.Replace($line, ('${1}' + $baseVersion + '${2}'), 1)
            $sawBase = $true
        } elseif ($buildRx.IsMatch($line)) {
            $lines[$i] = $buildRx.Replace($line, ('${1}' + $buildPadded + '${2}'), 1)
            $sawBuild = $true
        }
    }

    if ($productCodeCount -eq 0 -or -not $sawMajor -or -not $sawBase -or -not $sawBuild) {
        throw "Version XML '$resolvedPath' is missing required defines (ProductCode*=$productCodeCount, MajorVersion=$sawMajor, BaseVersion=$sawBase, BuildVersion=$sawBuild)."
    }

    $output = ($lines -join $newline) + $(if ($hasTrailingNewline) { $newline } else { '' })
    if ($PSCmdlet.ShouldProcess($resolvedPath, 'Update WiX version defines')) {
        Write-Output "Updated WiX version defines: $resolvedPath"
        [System.IO.File]::WriteAllText($resolvedPath, $output, $script:Utf8NoBom)
    }
}

function Update-VersionedFile {
    [CmdletBinding(SupportsShouldProcess = $true)]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,
        [Parameter(Mandatory = $true)]
        [hashtable[]]$Replacements,
        [string]$LogMessage = ''
    )

    $resolvedPath = Resolve-ExistingPath -Path $Path -PathType Leaf -Description 'Versioned file'
    $original = [System.IO.File]::ReadAllText($resolvedPath, $script:Utf8NoBom)
    $updated = $original

    foreach ($rule in $Replacements) {
        $rx = [regex]$rule.Pattern
        if (-not $rx.IsMatch($updated)) {
            throw "Expected pattern '$($rule.Pattern)' not found in $resolvedPath"
        }
        $updated = $rx.Replace($updated, [string]$rule.Replacement)
    }

    if ($updated -cne $original -and $PSCmdlet.ShouldProcess($resolvedPath, 'Stamp version strings')) {
        if (-not [string]::IsNullOrEmpty($LogMessage)) {
            Write-Output $LogMessage
        }
        [System.IO.File]::WriteAllText($resolvedPath, $updated, $script:Utf8NoBom)
    }
}

# --- Main ---

$effectiveRoot = if ([string]::IsNullOrWhiteSpace($RepoRoot)) { Split-Path -Parent $PSScriptRoot } else { $RepoRoot }
$resolvedRepoRoot = Resolve-ExistingPath -Path $effectiveRoot -PathType Container -Description 'Repository root directory'
$effectiveChangelog = if ([string]::IsNullOrWhiteSpace($ChangelogPath)) { Join-Path $resolvedRepoRoot 'CHANGELOG.md' } else { $ChangelogPath }
$effectiveVersionXml = if ([string]::IsNullOrWhiteSpace($VersionXmlPath)) { [System.IO.Path]::Combine($resolvedRepoRoot, 'dokan_wix', 'version.xml') } else { $VersionXmlPath }

$productVersion = Get-DokanChangelogVersion -Path $effectiveChangelog

# DOKAN_VERSION is a 3-digit integer (Major*100 + Minor*10 + Build), and
# PE/MSI revision numbers are 16-bit unsigned integers (0..65535).
if ($productVersion.Major -lt 0 -or $productVersion.Major -gt 9 -or
    $productVersion.Minor -lt 0 -or $productVersion.Minor -gt 9 -or
    $productVersion.Build -lt 0 -or $productVersion.Build -gt 9 -or
    $productVersion.Revision -lt 0 -or $productVersion.Revision -gt 65535) {
    throw "Version '$productVersion' is outside supported Dokan bounds (Major/Minor/Build 0..9, Revision 0..65535)."
}

$revPadded = $productVersion.Revision.ToString('0000', [System.Globalization.CultureInfo]::InvariantCulture)
$versionDot = "$($productVersion.Major).$($productVersion.Minor).$($productVersion.Build).$revPadded"
$versionComma = "$($productVersion.Major),$($productVersion.Minor),$($productVersion.Build),$revPadded"
$baseVersion = "$($productVersion.Major).$($productVersion.Minor).$($productVersion.Build)"
$dokanVersionInt = "$($productVersion.Major)$($productVersion.Minor)$($productVersion.Build)"
$dokanMajorMacro = "#define DOKAN_MAJOR_API_VERSION L`"$($productVersion.Major)`""

Update-VersionXml -Path $effectiveVersionXml -ProductVersion $productVersion -Now $Timestamp

foreach ($relRc in $script:ResourceFiles) {
    $rcPath = Join-Path $resolvedRepoRoot $relRc
    Update-VersionedFile -Path $rcPath -LogMessage "Updated RC version: $relRc" -Replacements @(
        @{ Pattern = '[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+'; Replacement = $versionDot },
        @{ Pattern = '[0-9]+,[0-9]+,[0-9]+,[0-9]+'; Replacement = $versionComma }
    )
}

Update-VersionedFile -Path (Join-Path $resolvedRepoRoot 'Dokan.props') -LogMessage 'Updated Dokan.props' -Replacements @(
    @{ Pattern = '<DOKANAPIVersion>[0-9]+</DOKANAPIVersion>'; Replacement = "<DOKANAPIVersion>$($productVersion.Major)</DOKANAPIVersion>" },
    @{ Pattern = '<DOKANVersion>[0-9]+\.[0-9]+\.[0-9]+</DOKANVersion>'; Replacement = "<DOKANVersion>$baseVersion</DOKANVersion>" }
)

Update-VersionedFile -Path ([System.IO.Path]::Combine($resolvedRepoRoot, 'dokan', 'dokan.h')) -LogMessage 'Updated dokan/dokan.h' -Replacements @(
    @{ Pattern = '#define DOKAN_VERSION [0-9]{3}'; Replacement = "#define DOKAN_VERSION $dokanVersionInt" },
    @{ Pattern = '#define DOKAN_MAJOR_API_VERSION L"[0-9]+"'; Replacement = $dokanMajorMacro }
)

Update-VersionedFile -Path ([System.IO.Path]::Combine($resolvedRepoRoot, 'sys', 'public.h')) -LogMessage 'Updated sys/public.h' -Replacements @(
    @{ Pattern = '#define DOKAN_MAJOR_API_VERSION L"[0-9]+"'; Replacement = $dokanMajorMacro }
)
