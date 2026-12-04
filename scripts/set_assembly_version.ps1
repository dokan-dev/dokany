<#
.SYNOPSIS
    Stamps Dokan product and API versions from CHANGELOG.md into version.xml,
    resource scripts (*.rc), Dokan.props, dokan/dokan.h, and sys/public.h.

.DESCRIPTION
    Pure PowerShell replacement for dokan_wix\SetAssemblyVersion.sln so CI and
    release builds do not spend ~6s compiling a C# helper just to run regex
    substitutions. Preserves UTF-8 without BOM and each file's existing line
    ending style (CRLF vs LF).
#>
[CmdletBinding(SupportsShouldProcess = $true)]
param(
    [Parameter(Mandatory = $true)]
    [string]$ChangelogPath,
    [Parameter(Mandatory = $true)]
    [string]$VersionXmlPath,
    [Parameter(Mandatory = $true)]
    [string]$RepoRoot,
    [DateTime]$Timestamp = [DateTime]::Now
)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

$script:Utf8NoBom = New-Object System.Text.UTF8Encoding($false)
$script:ExcludedDirNames = @(
    '.git',
    '.sonar',
    '.vs',
    'ARM',
    'ARM64',
    'Debug',
    'Release',
    'Win32',
    'bin',
    'build',
    'bw-output',
    'fstools',
    'obj',
    'packages',
    'spdlog',
    'tests',
    'x64'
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

function Get-DokanRcFilePath {
    [CmdletBinding()]
    [OutputType([string[]])]
    param(
        [Parameter(Mandatory = $true)]
        [string]$RootPath
    )

    $resolvedRoot = Resolve-ExistingPath -Path $RootPath -PathType Container -Description 'Repository root directory'

    $excluded = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($name in $script:ExcludedDirNames) {
        [void]$excluded.Add($name)
    }

    $results = New-Object 'System.Collections.Generic.List[string]'
    $queue = New-Object 'System.Collections.Generic.Queue[string]'
    $queue.Enqueue($resolvedRoot)

    while ($queue.Count -gt 0) {
        $dir = $queue.Dequeue()
        foreach ($file in [System.IO.Directory]::GetFiles($dir, '*.rc')) {
            $results.Add($file)
        }
        foreach ($subDir in [System.IO.Directory]::GetDirectories($dir)) {
            $leaf = [System.IO.Path]::GetFileName($subDir)
            if (-not $excluded.Contains($leaf)) {
                $queue.Enqueue($subDir)
            }
        }
    }

    $results.Sort([System.StringComparer]::Ordinal)
    return ,$results.ToArray()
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

    $dateString = $Now.ToString('yyMMddHHmmss', [System.Globalization.CultureInfo]::InvariantCulture)
    $guidTail = '{0:X2}{1:X2}-{2:X4}-{3}' -f $ProductVersion.Major, $ProductVersion.Minor, $ProductVersion.Build, $dateString
    $productCodePattern = [regex]::new(
        '^(\s*<\?define\s+ProductCode(?:X86|X64|ARM64)="\{[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-)[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}(\}"\s*\?>\s*)$',
        [System.Text.RegularExpressions.RegexOptions]::IgnoreCase
    )
    $majorPattern = [regex]::new('^(\s*<\?define\s+MajorVersion=")[^"]*("\s*\?>\s*)$', [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)
    $basePattern = [regex]::new('^(\s*<\?define\s+BaseVersion=")[^"]*("\s*\?>\s*)$', [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)
    $buildPattern = [regex]::new('^(\s*<\?define\s+BuildVersion=")[^"]*("\s*\?>\s*)$', [System.Text.RegularExpressions.RegexOptions]::IgnoreCase)

    $productCodeCount = 0
    $sawMajor = $false
    $sawBase = $false
    $sawBuild = $false

    for ($i = 0; $i -lt $lines.Length; $i++) {
        $line = $lines[$i]
        if ($productCodePattern.IsMatch($line)) {
            $lines[$i] = $productCodePattern.Replace($line, ('${1}' + $guidTail + '${2}'), 1)
            $productCodeCount++
        } elseif ($majorPattern.IsMatch($line)) {
            $lines[$i] = $majorPattern.Replace($line, ('${1}' + $ProductVersion.Major + '${2}'), 1)
            $sawMajor = $true
        } elseif ($basePattern.IsMatch($line)) {
            $baseStr = "$($ProductVersion.Major).$($ProductVersion.Minor).$($ProductVersion.Build)"
            $lines[$i] = $basePattern.Replace($line, ('${1}' + $baseStr + '${2}'), 1)
            $sawBase = $true
        } elseif ($buildPattern.IsMatch($line)) {
            $buildStr = $ProductVersion.Revision.ToString('0000', [System.Globalization.CultureInfo]::InvariantCulture)
            $lines[$i] = $buildPattern.Replace($line, ('${1}' + $buildStr + '${2}'), 1)
            $sawBuild = $true
        }
    }

    if ($productCodeCount -eq 0 -or -not $sawMajor -or -not $sawBase -or -not $sawBuild) {
        throw "Version XML '$resolvedPath' is missing required defines (ProductCode*=$productCodeCount, MajorVersion=$sawMajor, BaseVersion=$sawBase, BuildVersion=$sawBuild)."
    }

    $output = ($lines -join $newline) + $(if ($hasTrailingNewline) { $newline } else { '' })
    if ($PSCmdlet.ShouldProcess($resolvedPath, 'Update WiX version defines')) {
        Write-Output "Modifying Version xml file: $resolvedPath"
        [System.IO.File]::WriteAllText($resolvedPath, $output, $script:Utf8NoBom)
    }
}

function Update-RegexTextFile {
    [CmdletBinding(SupportsShouldProcess = $true)]
    param(
        [Parameter(Mandatory = $true)]
        [string]$Path,
        [Parameter(Mandatory = $true)]
        [hashtable[]]$Replacements,
        [switch]$RequireAllMatched,
        [string]$LogMessage = ''
    )

    $resolvedPath = Resolve-ExistingPath -Path $Path -PathType Leaf -Description 'Expected file'

    $original = [System.IO.File]::ReadAllText($resolvedPath, $script:Utf8NoBom)
    $updated = $original
    foreach ($rule in $Replacements) {
        $rx = [regex]$rule.Pattern
        if ($RequireAllMatched -and -not $rx.IsMatch($updated)) {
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

$resolvedRepoRoot = Resolve-ExistingPath -Path $RepoRoot -PathType Container -Description 'Repository root directory'
$productVersion = Get-DokanChangelogVersion -Path $ChangelogPath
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

Update-VersionXml -Path $VersionXmlPath -ProductVersion $productVersion -Now $Timestamp

$rcFiles = Get-DokanRcFilePath -RootPath $resolvedRepoRoot
if ($rcFiles.Count -eq 0) {
    throw "No .rc files found under $resolvedRepoRoot"
}
Write-Output 'Update version in RC Files'
foreach ($rcFile in $rcFiles) {
    Update-RegexTextFile -Path $rcFile -LogMessage "RC File $rcFile version updated." -Replacements @(
        @{ Pattern = '[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+'; Replacement = $versionDot },
        @{ Pattern = '[0-9]+,[0-9]+,[0-9]+,[0-9]+'; Replacement = $versionComma }
    )
}

Write-Output 'Update build VS define versions'
Update-RegexTextFile -Path (Join-Path $resolvedRepoRoot 'Dokan.props') -RequireAllMatched -Replacements @(
    @{ Pattern = '<DOKANAPIVersion>[0-9]+</DOKANAPIVersion>'; Replacement = "<DOKANAPIVersion>$($productVersion.Major)</DOKANAPIVersion>" },
    @{ Pattern = '<DOKANVersion>[0-9]+\.[0-9]+\.[0-9]+</DOKANVersion>'; Replacement = "<DOKANVersion>$baseVersion</DOKANVersion>" }
)

Write-Output 'Update Dokan header define version'
$dokanMajorMacro = "#define DOKAN_MAJOR_API_VERSION L`"$($productVersion.Major)`""
Update-RegexTextFile -Path ([System.IO.Path]::Combine($resolvedRepoRoot, 'dokan', 'dokan.h')) -RequireAllMatched -Replacements @(
    @{ Pattern = '#define DOKAN_VERSION [0-9]{3}'; Replacement = "#define DOKAN_VERSION $dokanVersionInt" },
    @{ Pattern = '#define DOKAN_MAJOR_API_VERSION L"[0-9]+"'; Replacement = $dokanMajorMacro }
)

Write-Output 'Update Public header define version'
Update-RegexTextFile -Path ([System.IO.Path]::Combine($resolvedRepoRoot, 'sys', 'public.h')) -RequireAllMatched -Replacements @(
    @{ Pattern = '#define DOKAN_MAJOR_API_VERSION L"[0-9]+"'; Replacement = $dokanMajorMacro }
)
