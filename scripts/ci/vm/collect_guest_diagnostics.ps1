<#
.SYNOPSIS
    Collects concise guest-side failure diagnostics inside a CI test VM.

.DESCRIPTION
    Staged into C:\ci\ by run_vm_tests.sh and invoked over SSH only when a test shard fails
    (or produces an unexpected MEMORY.DMP). Captures OS/boot metadata, Session-1 trampoline
    file/task state, live test processes, and recent Windows Event Log entries without failing
    the caller if any individual subsystem (such as WMI or a log channel) is unhealthy.
    When invoked with -MissingDumpOnly, emits only C: free space, pagefile, CrashControl and
    Memory Management settings, minidump and DumpStack.log* state, and crash-dump-related
    System and Crashdump/Operational events for missing MEMORY.DMP diagnosis.
#>
param(
    [int]$LookbackMinutes = 60,
    [int]$MaxEvents = 40,
    [switch]$MissingDumpOnly
)

$ErrorActionPreference = 'Continue'
$since = (Get-Date).AddMinutes(-$LookbackMinutes)

function Format-KernelPower41EventData {
    param(
        [Parameter(Mandatory = $true)]$EventRecord
    )
    if ($EventRecord.Id -ne 41 -or $EventRecord.ProviderName -ne 'Microsoft-Windows-Kernel-Power') {
        return ''
    }
    try {
        $xml = [xml]$EventRecord.ToXml()
        # Match by local-name() to handle the default Windows Event XML namespace
        # and avoid StrictMode errors when EventData is absent.
        $nodes = $xml.SelectNodes("/*[local-name()='Event']/*[local-name()='EventData']/*[local-name()='Data']")
        if ($null -eq $nodes) {
            return ''
        }
        $pairs = New-Object 'System.Collections.Generic.List[string]'
        foreach ($node in $nodes) {
            $name = $node.GetAttribute('Name')
            if (-not [string]::IsNullOrWhiteSpace($name)) {
                $val = ($node.InnerText -replace '\r?\n', ' ').Trim()
                $pairs.Add(('{0}={1}' -f $name, $val))
            }
        }
        return ($pairs -join ' ')
    } catch {
        return ('[EventData parse error: {0}]' -f $_.Exception.Message)
    }
}

function Write-FormattedDiagEvent {
    param(
        [Parameter(Mandatory = $true)]$EventRecord
    )
    $ts = if ($null -ne $EventRecord.TimeCreated) { $EventRecord.TimeCreated.ToUniversalTime().ToString('o') } else { '<n/a>' }
    $msg = if ($null -ne $EventRecord.Message) { ($EventRecord.Message -replace '\r?\n', ' ').Trim() } else { '' }
    if ($msg.Length -gt 400) {
        $msg = $msg.Substring(0, 400) + '...'
    }
    Write-Output ("[{0}] Id={1} Level={2} Provider={3} :: {4}" -f $ts, $EventRecord.Id, $EventRecord.LevelDisplayName, $EventRecord.ProviderName, $msg)
    $eventData = Format-KernelPower41EventData -EventRecord $EventRecord
    if (-not [string]::IsNullOrEmpty($eventData)) {
        Write-Output ("  EventData: {0}" -f $eventData)
    }
}

function Format-RegistryValue {
    param(
        [AllowNull()]$Value
    )
    if ($null -eq $Value) {
        return '<unset>'
    }
    if ($Value -is [byte[]]) {
        if ($Value.Length -eq 0) {
            return '<empty>'
        }
        $take = [Math]::Min($Value.Length, 32)
        $hex = ([BitConverter]::ToString($Value, 0, $take) -replace '-', '').ToLowerInvariant()
        if ($Value.Length -gt 32) {
            return ('0x{0}...({1}B)' -f $hex, $Value.Length)
        }
        return ('0x{0}' -f $hex)
    }
    if ($Value -is [System.Array]) {
        if ($Value.Count -eq 0) {
            return '[]'
        }
        $items = @($Value | ForEach-Object { ("$_" -replace '\r?\n', ' ') })
        return ('[{0}]' -f ($items -join '; '))
    }
    return ("$Value" -replace '\r?\n', ' ')
}

function Write-RegistryValuesSummary {
    param(
        [Parameter(Mandatory = $true)][string]$Label,
        [Parameter(Mandatory = $true)][string]$Path,
        [string[]]$Names = @(),
        [scriptblock]$GetProps = { param([string]$P) Get-ItemProperty -LiteralPath $P -ErrorAction SilentlyContinue }
    )
    $props = & $GetProps $Path
    if ($null -eq $props) {
        Write-Output ('{0}: (none)' -f $Label)
        return
    }
    $psMeta = @('PSPath', 'PSParentPath', 'PSChildName', 'PSDrive', 'PSProvider')
    $keys = @($Names)
    if ($keys.Count -eq 0) {
        $keys = @($props.PSObject.Properties | Where-Object { $_.Name -notin $psMeta } | Sort-Object Name | ForEach-Object { $_.Name })
    }
    if ($keys.Count -eq 0) {
        Write-Output ('{0}: (empty)' -f $Label)
        return
    }
    $parts = New-Object 'System.Collections.Generic.List[string]'
    foreach ($k in $keys) {
        $prop = $props.PSObject.Properties[$k]
        # Assign inside the branch instead of `$val = if (...)` so PowerShell does
        # not unroll byte[] into object[] or collapse empty arrays to $null.
        $val = $null
        if ($null -ne $prop) {
            $val = $prop.Value
        }
        $parts.Add(('{0}={1}' -f $k, (Format-RegistryValue -Value $val)))
    }
    Write-Output ('{0}: {1}' -f $Label, ($parts -join ' '))
}

function Read-BoundedTextFile {
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [int]$MaxBytes = 65536,
        [int]$MaxLines = 60,
        [int]$MaxLineChars = 300
    )
    $share = [System.IO.FileShare]([System.IO.FileShare]::ReadWrite -bor [System.IO.FileShare]::Delete)
    $fs = [System.IO.File]::Open($Path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, $share)
    $fileLen = [int64]0
    $total = 0
    $buf = $null
    try {
        $fileLen = $fs.Length
        if ($fileLen -eq 0) {
            return @('  (empty)')
        }
        $toRead = [int][Math]::Min($fileLen, [int64]$MaxBytes)
        $buf = New-Object byte[] $toRead
        while ($total -lt $toRead) {
            $n = $fs.Read($buf, $total, $toRead - $total)
            if ($n -le 0) { break }
            $total += $n
        }
    } finally {
        $fs.Dispose()
    }
    $text = if ($total -ge 2 -and $buf[0] -eq 0xFF -and $buf[1] -eq 0xFE) {
        $evenLen = ($total - 2) -band -2
        [System.Text.Encoding]::Unicode.GetString($buf, 2, $evenLen)
    } else {
        [System.Text.Encoding]::UTF8.GetString($buf, 0, $total) -replace "^\uFEFF", ''
    }
    # DumpStack.log files may be preallocated and NUL-padded past the last line.
    $lines = @(($text -replace "`0", '') -split '\r?\n' | Where-Object { $_.Trim().Length -gt 0 })
    $out = New-Object 'System.Collections.Generic.List[string]'
    if ($fileLen -gt $MaxBytes) {
        $out.Add(('  ... (read first {0} of {1} bytes)' -f $total, $fileLen))
    }
    if ($lines.Count -eq 0) {
        $out.Add('  (no non-empty text lines)')
        return $out.ToArray()
    }
    if ($lines.Count -gt $MaxLines) {
        $out.Add(('  ... (showing last {0} of {1} lines read)' -f $MaxLines, $lines.Count))
        $lines = @($lines | Select-Object -Last $MaxLines)
    }
    foreach ($line in $lines) {
        $trimmed = if ($line.Length -gt $MaxLineChars) { $line.Substring(0, $MaxLineChars) + '...' } else { $line }
        $out.Add(('  {0}' -f $trimmed))
    }
    return $out.ToArray()
}

function Write-MinidumpDirListing {
    param(
        [string[]]$MinidumpDirs = @('C:\Windows\Minidump'),
        [int]$MaxMinidumps = 10
    )
    $seen = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)
    foreach ($rawDir in $MinidumpDirs) {
        if ([string]::IsNullOrWhiteSpace($rawDir)) { continue }
        $dir = $rawDir.Trim()
        if ($dir.Length -gt 3) { $dir = $dir.TrimEnd('\', '/') }
        if (-not $seen.Add($dir)) { continue }
        $dumps = @(Get-ChildItem -LiteralPath $dir -Force -File -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTimeUtc -Descending |
            Select-Object -First $MaxMinidumps)
        if ($dumps.Count -eq 0) {
            Write-Output ('MinidumpDir {0}: (none)' -f $dir)
            continue
        }
        foreach ($d in $dumps) {
            Write-Output ('Minidump: {0} Size={1} LastWriteUtc={2}' -f $d.FullName, $d.Length, $d.LastWriteTimeUtc.ToString('o'))
        }
    }
}

function Write-DumpStackLogs {
    param(
        [string]$DumpStackDir = 'C:\',
        [string]$DumpStackFilter = 'DumpStack.log*',
        [int]$MaxLogLines = 60
    )
    # Use -LiteralPath with -Filter instead of a wildcard -Path: Windows
    # PowerShell 5.1 drops the kernel-locked C:\DumpStack.log.tmp with
    # ItemNotFound when expanding -Path 'C:\DumpStack.log*'.
    $logs = @(Get-ChildItem -LiteralPath $DumpStackDir -Filter $DumpStackFilter -Force -File -ErrorAction SilentlyContinue | Sort-Object Name)
    if ($logs.Count -eq 0) {
        Write-Output 'DumpStack: (none)'
        return
    }
    foreach ($f in $logs) {
        Write-Output ('DumpStack: {0} Size={1} LastWriteUtc={2}' -f $f.FullName, $f.Length, $f.LastWriteTimeUtc.ToString('o'))
        try {
            foreach ($line in @(Read-BoundedTextFile -Path $f.FullName -MaxLines $MaxLogLines)) {
                Write-Output $line
            }
        } catch {
            Write-Output ('  [unreadable: {0}]' -f $_.Exception.Message)
        }
    }
}

function Write-CrashDumpSystemEvents {
    param(
        [string[]]$Providers = @('volmgr', 'Save Dump', 'Microsoft-Windows-WER-SystemErrorReporting', 'Microsoft-Windows-Kernel-Power'),
        [int]$MaxEvents = 25,
        [scriptblock]$QueryEvents = {
            param([string]$LogName, [string]$XPath, [int]$Limit)
            Get-WinEvent -LogName $LogName -FilterXPath $XPath -MaxEvents $Limit -ErrorAction Stop
        }
    )
    # Use -FilterXPath instead of -FilterHashtable: in Windows PowerShell 5.1 an
    # unregistered ProviderName produces an empty <QueryList></QueryList> and
    # throws a statement-terminating EventLogException past SilentlyContinue.
    $rawEvents = New-Object 'System.Collections.Generic.List[object]'
    foreach ($prov in $Providers) {
        $xpath = "*[System[Provider[@Name='$prov']]]"
        try {
            foreach ($ev in @(& $QueryEvents 'System' $xpath $MaxEvents)) {
                if ($null -ne $ev) {
                    $rawEvents.Add($ev)
                }
            }
        } catch {
            if ($_.FullyQualifiedErrorId -like 'NoMatchingEventsFound*') {
                continue
            }
            Write-Output ('[event query error] Provider={0}: {1}' -f $prov, $_.Exception.Message)
        }
    }
    $events = @($rawEvents | Sort-Object TimeCreated -Descending | Select-Object -First $MaxEvents)
    if ($events.Count -eq 0) {
        Write-Output 'Crash-dump System events: (none)'
        return
    }
    foreach ($ev in $events) {
        Write-FormattedDiagEvent -EventRecord $ev
    }
}

function Get-CrashdumpChannelEvents {
    param(
        [Parameter(Mandatory = $true)][string]$Name,
        [Parameter(Mandatory = $true)][int]$Limit,
        [bool]$Oldest = $false
    )
    if ($Oldest) {
        # Analytical and Debug channels are forward-only; Get-WinEvent requires
        # -Oldest. Keep the last $Limit entries and reverse for newest-first.
        $tail = @(Get-WinEvent -LogName $Name -Oldest -ErrorAction Stop | Select-Object -Last $Limit)
        [array]::Reverse($tail)
        return $tail
    }
    return @(Get-WinEvent -LogName $Name -MaxEvents $Limit -ErrorAction Stop)
}

function Write-CrashdumpOperationalEvents {
    param(
        [string]$LogName = 'Microsoft-Windows-Crashdump/Operational',
        [int]$MaxEvents = 15,
        [scriptblock]$GetLogInfo = { param([string]$Name) Get-WinEvent -ListLog $Name -ErrorAction Stop },
        [scriptblock]$QueryEvents = {
            param([string]$Name, [int]$Limit, [bool]$Oldest = $false)
            Get-CrashdumpChannelEvents -Name $Name -Limit $Limit -Oldest $Oldest
        }
    )
    $info = $null
    try {
        $info = & $GetLogInfo $LogName
    } catch {
        if ($_.FullyQualifiedErrorId -like 'NoMatchingLogsFound*' -or $_.Exception.GetType().Name -eq 'EventLogNotFoundException') {
            Write-Output ('{0}: (not present)' -f $LogName)
        } else {
            Write-Output ('{0}: (unavailable: {1})' -f $LogName, $_.Exception.Message)
        }
        return
    }
    if ($null -eq $info) {
        Write-Output ('{0}: (not present)' -f $LogName)
        return
    }
    if (-not $info.IsEnabled) {
        Write-Output ('{0}: (disabled)' -f $LogName)
        return
    }
    $logTypeProp = $info.PSObject.Properties['LogType']
    $oldest = ($null -ne $logTypeProp) -and ([string]$logTypeProp.Value -in @('Analytical', 'Debug'))
    $events = @()
    try {
        $events = @(& $QueryEvents $LogName $MaxEvents $oldest | Where-Object { $null -ne $_ })
    } catch {
        if ($_.FullyQualifiedErrorId -like 'NoMatchingEventsFound*') {
            Write-Output ('{0}: (none)' -f $LogName)
        } else {
            Write-Output ('{0}: (query error: {1})' -f $LogName, $_.Exception.Message)
        }
        return
    }
    if ($events.Count -eq 0) {
        Write-Output ('{0}: (none)' -f $LogName)
        return
    }
    Write-Output ('{0}: ({1} event(s))' -f $LogName, $events.Count)
    foreach ($ev in $events) {
        Write-FormattedDiagEvent -EventRecord $ev
    }
}

function Write-MissingDumpDiagnostics {
    $drive = Get-PSDrive -Name C -ErrorAction SilentlyContinue
    if ($null -ne $drive) {
        Write-Output ('C: FreeBytes={0} UsedBytes={1}' -f $drive.Free, $drive.Used)
    }
    $pf = @(Get-CimInstance -ClassName Win32_PageFileUsage -ErrorAction SilentlyContinue)
    if ($pf.Count -eq 0) {
        Write-Output 'PageFileUsage: (none)'
    } else {
        foreach ($p in $pf) {
            Write-Output ('PageFile: {0} AllocatedMB={1} PeakMB={2}' -f $p.Name, $p.AllocatedBaseSize, $p.PeakUsage)
        }
    }
    $ccPath = 'HKLM:\SYSTEM\CurrentControlSet\Control\CrashControl'
    $cc = Get-ItemProperty -LiteralPath $ccPath -ErrorAction SilentlyContinue
    $ccNames = @(
        'CrashDumpEnabled', 'AutoReboot', 'AlwaysKeepMemoryDump', 'DumpFile',
        'LogEvent', 'Overwrite', 'MinidumpDir', 'DedicatedDumpFile',
        'DumpFilters', 'IgnorePagefileSize', 'EnableLogFile', 'DumpLogLevel',
        'DisplayDisabled', 'NMICrashDump', 'LastCrashTime'
    )
    Write-RegistryValuesSummary -Label 'CrashControl' -Path $ccPath -Names $ccNames -GetProps { $cc }
    Write-RegistryValuesSummary -Label 'CrashControl\LastCrashdump' -Path "$ccPath\LastCrashdump"
    $mmPath = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager\Memory Management'
    Write-RegistryValuesSummary -Label 'MemoryManagement' -Path $mmPath -Names @('PagingFiles', 'ExistingPageFiles', 'ClearPageFileAtShutdown')

    $minidumpDirs = @('C:\Windows\Minidump')
    if ($null -ne $cc -and $null -ne $cc.PSObject.Properties['MinidumpDir'] -and -not [string]::IsNullOrWhiteSpace([string]$cc.MinidumpDir)) {
        $minidumpDirs += [Environment]::ExpandEnvironmentVariables([string]$cc.MinidumpDir)
    }
    Write-MinidumpDirListing -MinidumpDirs $minidumpDirs
    Write-DumpStackLogs
    Write-CrashDumpSystemEvents
    Write-CrashdumpOperationalEvents
}

if ($MissingDumpOnly) {
    Write-MissingDumpDiagnostics
    return
}

function Write-DiagSection {
    param(
        [Parameter(Mandatory = $true)][string]$Title,
        [Parameter(Mandatory = $true)][scriptblock]$Body
    )
    Write-Output ''
    Write-Output "=== $Title ==="
    try {
        & $Body
    } catch {
        Write-Output "[collection error] $($_.Exception.Message)"
    }
}

function Write-DiagEvents {
    param(
        [Parameter(Mandatory = $true)][string]$LogName,
        [int[]]$Levels = @(),
        [int]$Limit = 40
    )
    Write-DiagSection -Title "EventLog: $LogName" -Body {
        $logInfo = Get-WinEvent -ListLog $LogName -ErrorAction SilentlyContinue
        if ($null -ne $logInfo -and -not $logInfo.IsEnabled) {
            Write-Output '(event log channel is disabled)'
            return
        }
        $filter = @{ LogName = $LogName; StartTime = $since }
        if ($null -ne $Levels -and $Levels.Count -gt 0) {
            $filter['Level'] = $Levels
        }
        $events = @(Get-WinEvent -FilterHashtable $filter -MaxEvents $Limit -ErrorAction SilentlyContinue)
        if ($events.Count -eq 0) {
            Write-Output "(no matching events in last ${LookbackMinutes}m)"
            return
        }
        foreach ($ev in $events) {
            Write-FormattedDiagEvent -EventRecord $ev
        }
    }
}

Write-DiagSection -Title 'System Info' -Body {
    Write-Output "Guest UTC: $([DateTime]::UtcNow.ToString('o'))"
    $cv = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion' -ErrorAction SilentlyContinue
    if ($null -ne $cv) {
        Write-Output "OS: $($cv.ProductName) ($($cv.CurrentBuildNumber).$($cv.UBR))"
    }
    $os = Get-CimInstance -ClassName Win32_OperatingSystem -ErrorAction SilentlyContinue
    if ($null -ne $os -and $null -ne $os.LastBootUpTime) {
        Write-Output "LastBootUpTime: $($os.LastBootUpTime.ToUniversalTime().ToString('o'))"
    }
}

Write-DiagSection -Title 'Trampoline State' -Body {
    $files = @(Get-ChildItem -Path 'C:\ci\guest_tests*' -ErrorAction SilentlyContinue)
    if ($files.Count -eq 0) {
        Write-Output 'C:\ci\guest_tests*: (none)'
    } else {
        foreach ($f in $files) {
            Write-Output ("File: {0} Size={1} LastWriteUtc={2}" -f $f.Name, $f.Length, $f.LastWriteTimeUtc.ToString('o'))
        }
    }
    foreach ($path in @('C:\ci\guest_tests.pid', 'C:\ci\guest_tests.exit')) {
        if (Test-Path -LiteralPath $path -PathType Leaf) {
            $raw = Get-Content -LiteralPath $path -Raw -ErrorAction SilentlyContinue
            $val = if ($null -ne $raw) { $raw.Trim() } else { '<empty>' }
            Write-Output "$path = $val"
        }
    }
    Get-Service -Name 'Schedule', 'Winmgmt' -ErrorAction SilentlyContinue |
        ForEach-Object { Write-Output "Service $($_.Name): $($_.Status)" }
    try {
        $task = Get-ScheduledTask -TaskName 'DokanCITests' -ErrorAction Stop
        $info = Get-ScheduledTaskInfo -TaskName 'DokanCITests' -ErrorAction SilentlyContinue
        $lastResult = if ($null -ne $info) { $info.LastTaskResult } else { '<unavailable>' }
        $lastRun = if ($null -ne $info) { $info.LastRunTime } else { '<unavailable>' }
        Write-Output "Task DokanCITests: State=$($task.State) LastRunTime=$lastRun LastTaskResult=$lastResult"
    } catch {
        if ($null -ne $_.CategoryInfo -and $_.CategoryInfo.Category -eq [System.Management.Automation.ErrorCategory]::ObjectNotFound) {
            Write-Output 'Task DokanCITests: (not registered)'
        } else {
            Write-Output "Task DokanCITests: $($_.Exception.Message)"
        }
    }
}

Write-DiagSection -Title 'Live Test Processes' -Body {
    $names = @('powershell', 'pwsh', 'cmd', 'ifstest', 'mirror', 'memfs', 'dokan_fstest', 'fsx', 'DokanSetup', 'msiexec', 'WmiPrvSE')
    $procs = @(Get-Process -Name $names -ErrorAction SilentlyContinue | Sort-Object SessionId, ProcessName, Id)
    if ($procs.Count -eq 0) {
        Write-Output '(none)'
        return
    }
    $cmdMap = @{}
    try {
        Get-CimInstance -ClassName Win32_Process -ErrorAction SilentlyContinue |
            ForEach-Object { $cmdMap[[int]$_.ProcessId] = $_.CommandLine }
    } catch {
        $cmdMap = @{}
    }
    foreach ($p in $procs) {
        $startUtc = try {
            $p.StartTime.ToUniversalTime().ToString('o')
        } catch {
            '<n/a>'
        }
        $cmd = if ($cmdMap.ContainsKey($p.Id) -and $null -ne $cmdMap[$p.Id]) { [string]$cmdMap[$p.Id] } else { '' }
        if ($cmd.Length -gt 240) {
            $cmd = $cmd.Substring(0, 240) + '...'
        }
        $wsMb = [math]::Round($p.WorkingSet64 / 1MB, 1)
        Write-Output ("PID={0} Sess={1} Name={2} StartUtc={3} WS={4}MB Cmd={5}" -f $p.Id, $p.SessionId, $p.ProcessName, $startUtc, $wsMb, $cmd)
    }
}

Write-DiagEvents -LogName 'System' -Levels @(1, 2, 3) -Limit $MaxEvents
Write-DiagEvents -LogName 'Application' -Levels @(1, 2, 3) -Limit $MaxEvents
Write-DiagEvents -LogName 'Microsoft-Windows-TaskScheduler/Operational' -Levels @() -Limit ($MaxEvents + 10)
Write-DiagEvents -LogName 'Microsoft-Windows-WMI-Activity/Operational' -Levels @(1, 2, 3) -Limit $MaxEvents
