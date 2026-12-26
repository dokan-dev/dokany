<#
.SYNOPSIS
    Windows Server 2016 provisioning hook for crash-dump capture.

.DESCRIPTION
    Kept under scripts/ci/vm/os/ so edits only invalidate the server2016 image
    cache key. Called by provision_guest.ps1 before DISM cleanup and ReTrim.
    Sets CrashControl DisplayDisabled=1, EnableLogFile=1, and DumpLogLevel=1
    as REG_DWORD values and verifies them on readback. Leaves
    ClearPageFileAtShutdown=1 from provision_guest.ps1 intact so bake shutdown
    zeroes the pagefile for compaction; runtime scripts reset it to 0.
#>
Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

$logFile = 'C:\ci-provisioning.log'

function Write-ExtraLog {
    param([string]$Message)
    $line = "[$(Get-Date -Format 'HH:mm:ss')] [server2016] $Message"
    Add-Content -Path $logFile -Value $line
    Write-Output $line
}

function Invoke-CrashControlConfiguration {
    $ccPath = 'HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl'
    # Build 14393.693 boots in 24-bpp SeaBIOS VBE and enables a 32-bpp display
    # at bugcheck time, so nt!BgpGxConvertRectangle overruns the QR-code buffer
    # before IoWriteCrashDump runs (#1658). winload.exe reads DisplayDisabled
    # at boot, and the kernel clears the bugcheck screen to black instead.
    # Remove once the image includes the BgpGxConvertRectangleEx fix or leaves
    # 24-bpp VBE mode.
    # crashdmp.sys on 14393 accepts DumpLogLevel 0 (8 KiB), 1 (12 KiB, extra
    # timing), or 0xFFFFFFFF (32 KiB); values 2..0xFFFFFFFE clamp to 0.
    $settings = [ordered]@{
        DisplayDisabled = 1
        EnableLogFile   = 1
        DumpLogLevel    = 1
    }
    foreach ($entry in $settings.GetEnumerator()) {
        Set-ItemProperty -LiteralPath $ccPath -Name $entry.Key -Type DWord -Value $entry.Value -ErrorAction Stop
    }
    $props = Get-ItemProperty -LiteralPath $ccPath -ErrorAction Stop
    if ($null -eq $props) {
        throw "CrashControl readback returned no properties at $ccPath"
    }
    $readback = New-Object 'System.Collections.Generic.List[string]'
    foreach ($entry in $settings.GetEnumerator()) {
        $prop = $props.PSObject.Properties[$entry.Key]
        if ($null -eq $prop -or $prop.Value -isnot [int] -or $prop.Value -ne $entry.Value) {
            $actual = if ($null -eq $prop) {
                '<missing>'
            } elseif ($null -eq $prop.Value) {
                '<null>'
            } else {
                "$($prop.Value) ($($prop.Value.GetType().Name))"
            }
            throw "CrashControl\$($entry.Key) readback mismatch: expected $($entry.Value) (Int32), got $actual"
        }
        $readback.Add(('{0}={1}' -f $entry.Key, $prop.Value))
    }
    Write-ExtraLog ('Configured CrashControl: {0}' -f ($readback -join ' '))
}

try {
    Invoke-CrashControlConfiguration
    exit 0
} catch {
    Write-ExtraLog "FAILED: $($_.Exception.Message)"
    Write-ExtraLog ($_.ScriptStackTrace | Out-String)
    exit 1
}
