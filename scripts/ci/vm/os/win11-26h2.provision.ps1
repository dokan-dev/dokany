<#
.SYNOPSIS
    Windows 11 26H2 client-specific provisioning hook.

.DESCRIPTION
    Kept under scripts/ci/vm/os/ so edits only invalidate the win11-26h2 image
    cache key. Supports three phases:
      - DisableNetwork: called from specialize to keep OOBE offline (skipping
        ZDP updates and online Autopilot lookups). Logs only to C:\ci-oobe-net.log
        so bake_image.sh keeps screenshot-based stall detection during OOBE.
      - EnableNetwork: called from the single FirstLogonCommands entry right
        before run_provisioning.cmd to restore the NIC and wait briefly for an
        IPv4 address and default route.
      - Provision (default): called by provision_guest.ps1 before DISM cleanup
        and ReTrim. Asserts hostname, no assigned Autopilot profile in
        AutopilotPolicyCache or AutopilotDDSZTDFile.json, enabled
        Administrator, and activated EnterpriseEval license; disables Smart App
        Control (#1656) and Defender
        cloud lookups; applies conservative client-only storage cleanup; and
        logs read-only storage diagnostics.
#>
param(
    [ValidateSet('DisableNetwork', 'EnableNetwork', 'Provision')]
    [string]$Phase = 'Provision'
)

Set-StrictMode -Version 2
$ErrorActionPreference = 'Stop'

$logFile = 'C:\ci-provisioning.log'
$oobeNetLog = 'C:\ci-oobe-net.log'

function Write-ExtraLog {
    param([string]$Message)
    $line = "[$(Get-Date -Format 'HH:mm:ss')] [win11-26h2] $Message"
    Add-Content -Path $logFile -Value $line
    Write-Output $line
}

function Write-OobeNetLog {
    param([string]$Message)
    $line = "[$(Get-Date -Format 'HH:mm:ss')] [win11-26h2-net] $Message"
    # Best-effort: never let a transient log lock or closed stream abort Setup.
    try {
        Add-Content -Path $oobeNetLog -Value $line -Encoding ASCII -ErrorAction Stop
    } catch {
        $null = $_
    }
    try {
        Write-Output $line
    } catch {
        $null = $_
    }
}

function Invoke-NativeCapture {
    param(
        [Parameter(Mandatory = $true)][string]$FilePath,
        [string[]]$Arguments = @()
    )
    # In PowerShell 5.1, 2>&1 turns native stderr into a terminating error when
    # $ErrorActionPreference is 'Stop'. Reset LASTEXITCODE so a launch failure
    # cannot inherit an earlier command's exit code or trip StrictMode.
    $prevPreference = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    $global:LASTEXITCODE = $null
    try {
        $output = (& $FilePath @Arguments 2>&1 | ForEach-Object { "$_" }) -join "`n"
        $code = if ($null -eq $global:LASTEXITCODE) { 1 } else { [int]$global:LASTEXITCODE }
    } catch {
        $output = $_.Exception.Message
        $code = 1
    } finally {
        $ErrorActionPreference = $prevPreference
    }
    return @{ Output = $output.Trim(); ExitCode = $code }
}

function Get-TargetNetAdapters {
    $errors = @()
    for ($attempt = 1; $attempt -le 3; $attempt++) {
        try {
            $adapters = @(Get-NetAdapter -Physical -ErrorAction Stop)
            if ($adapters.Count -eq 0) {
                $adapters = @(Get-NetAdapter -ErrorAction Stop)
            }
            if ($adapters.Count -gt 0) {
                return @{ Adapters = $adapters; Errors = $errors }
            }
        } catch {
            $errors += "Get-NetAdapter attempt $attempt failed: $($_.Exception.Message)"
        }
        if ($attempt -lt 3) {
            Start-Sleep -Seconds 2
        }
    }
    return @{ Adapters = @(); Errors = $errors }
}

function Write-NetAdapterSummary {
    param([string]$Label)
    try {
        $items = @(Get-NetAdapter -ErrorAction Stop |
            ForEach-Object { "$($_.Name):$($_.Status) ($($_.InterfaceDescription))" })
        Write-OobeNetLog "${Label}: $($items -join '; ')"
    } catch {
        $res = Invoke-NativeCapture -FilePath 'netsh.exe' -Arguments @('interface', 'show', 'interface')
        Write-OobeNetLog "$Label (netsh exit=$($res.ExitCode)): $($res.Output)"
    }
}

function Wait-ForIpv4Connectivity {
    param([int]$TimeoutSeconds = 60)
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        $addrs = @(Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue |
            Where-Object { $_.IPAddress -notlike '127.*' -and $_.IPAddress -notlike '169.254.*' })
        $routes = @(Get-NetRoute -AddressFamily IPv4 -DestinationPrefix '0.0.0.0/0' -ErrorAction SilentlyContinue |
            Where-Object { $_.NextHop -ne '0.0.0.0' })
        if ($addrs.Count -gt 0 -and $routes.Count -gt 0) {
            $ipList = ($addrs | ForEach-Object { $_.IPAddress }) -join ','
            $gwList = ($routes | ForEach-Object { $_.NextHop }) -join ','
            Write-OobeNetLog "IPv4 ready: addr=$ipList gateway=$gwList"
            return
        }
        Start-Sleep -Seconds 2
    }
    Write-OobeNetLog "WARNING: no IPv4 address and default route after ${TimeoutSeconds}s"
}

function Invoke-OobeNetworkToggle {
    param([Parameter(Mandatory = $true)][bool]$Enabled)
    $cfg = if ($Enabled) {
        @{ Phase = 'EnableNetwork'; Action = 'enable'; Admin = 'enabled'; Cmdlet = 'Enable-NetAdapter' }
    } else {
        @{ Phase = 'DisableNetwork'; Action = 'disable'; Admin = 'disabled'; Cmdlet = 'Disable-NetAdapter' }
    }
    Write-OobeNetLog "$($cfg.Phase) start (COMPUTERNAME=$env:COMPUTERNAME)"
    if ($Enabled) {
        try {
            $apPre = Get-AutopilotCacheSnapshot
            $apPreText = Format-AutopilotCacheSummary -Exists $apPre.Exists -Values $apPre.Values -SubKeyNames $apPre.SubKeyNames
            Write-OobeNetLog "AutopilotPolicyCache (pre-enable): $apPreText"
        } catch {
            Write-OobeNetLog "WARNING: pre-enable AutopilotPolicyCache read failed: $($_.Exception.Message)"
        }
    }
    $lookup = Get-TargetNetAdapters
    foreach ($err in $lookup.Errors) {
        Write-OobeNetLog $err
    }
    $changedAny = $false
    foreach ($adapter in $lookup.Adapters) {
        try {
            & $cfg.Cmdlet -Name $adapter.Name -Confirm:$false -ErrorAction Stop
            Write-OobeNetLog "$($cfg.Cmdlet) succeeded for '$($adapter.Name)'"
            $changedAny = $true
        } catch {
            Write-OobeNetLog "WARNING: $($cfg.Cmdlet) '$($adapter.Name)' failed: $($_.Exception.Message)"
        }
    }
    if (-not $changedAny) {
        $res = Invoke-NativeCapture -FilePath 'netsh.exe' -Arguments @('interface', 'set', 'interface', 'name=Ethernet', "admin=$($cfg.Admin)")
        Write-OobeNetLog "Fallback netsh $($cfg.Action) exit=$($res.ExitCode): $($res.Output)"
    }
    if ($Enabled) {
        Wait-ForIpv4Connectivity -TimeoutSeconds 60
    }
    Write-NetAdapterSummary -Label "Adapters after $($cfg.Action)"
}

function Assert-ComputerName {
    param(
        [string]$EnvName,
        [string]$ActiveName,
        [string]$PendingName,
        [string]$Expected = 'DOKAN-CI'
    )
    if ($EnvName -ine $Expected -or $ActiveName -ine $Expected -or $PendingName -ine $Expected) {
        throw "Unexpected computer name (expected '$Expected'): env='$EnvName' active='$ActiveName' pending='$PendingName'"
    }
}

function Test-IsZeroInteger {
    param([object]$Value)
    return (($Value -is [int] -or $Value -is [long] -or $Value -is [uint32]) -and [int64]$Value -eq 0)
}

function Test-IsEmptyZeroTouchField {
    param(
        [string]$Name,
        [object]$Value
    )
    if ($Name -ceq 'CloudAssignedTenantUpn' -or $Name -ceq 'CloudAssignedTenantDomain') {
        return ($Value -is [string] -and $Value -eq '')
    }
    if ($Name -ceq 'ForcedEnrollment') {
        return (Test-IsZeroInteger -Value $Value)
    }
    return $false
}

function ConvertFrom-JsonObjectOrNull {
    param([string]$Text)
    if (-not $Text.StartsWith('{')) { return $null }
    try {
        $parsed = $Text | ConvertFrom-Json -ErrorAction Stop
    } catch {
        return $null
    }
    if ($parsed -isnot [System.Management.Automation.PSCustomObject]) { return $null }
    return $parsed
}

function Test-IsEmptyAadServerData {
    param([object]$Value)
    if ($Value -isnot [string]) { return $false }
    $trimmed = $Value.Trim()
    if ($trimmed -eq '' -or $trimmed -match '^\{\s*\}$') { return $true }
    $outer = ConvertFrom-JsonObjectOrNull -Text $trimmed
    if ($null -eq $outer) { return $false }
    $outerProps = @($outer.PSObject.Properties)
    if ($outerProps.Count -ne 1 -or $outerProps[0].Name -cne 'ZeroTouchConfig') { return $false }
    $ztc = $outerProps[0].Value
    if ($ztc -isnot [System.Management.Automation.PSCustomObject]) { return $false }
    foreach ($prop in @($ztc.PSObject.Properties)) {
        if (-not (Test-IsEmptyZeroTouchField -Name $prop.Name -Value $prop.Value)) {
            return $false
        }
    }
    return $true
}

function Test-IsUnassignedAutopilotPolicyField {
    param(
        [string]$Name,
        [object]$Value
    )
    # Windows 11 writes local/request metadata with an empty ZeroTouchConfig
    # when offline, and adds ErrorCode=807 / ZtdDeviceIsNotRegistered once DDS
    # confirms the device is unregistered. Reject other error codes (such as
    # 806/808/809 for registered devices), every tenant, device, MDM, or
    # profile-assignment field, and any unknown future field.
    $metaStrings = @(
        'AutopilotCorrelationVector',
        'AutopilotServiceCorrelationId',
        'PolicyDownloadCorrelationVector'
    )
    $metaDates = @(
        'AutopilotCreationDate',
        'PolicyDownloadDate'
    )
    $metaInts = @(
        'AutopilotUpdateTimeout',
        'TagDownloadDisposition',
        'TagDownloadFailureCode'
    )
    if ($Name -cin $metaStrings) { return ($Value -is [string]) }
    # PS 5.1 keeps ISO-8601 JSON strings as [string]; PS 7 parses them as [datetime].
    if ($Name -cin $metaDates) { return ($Value -is [string] -or $Value -is [datetime]) }
    if ($Name -cin $metaInts) { return ($Value -is [int] -or $Value -is [long]) }
    if ($Name -ceq 'AutopilotMode') { return (Test-IsZeroInteger -Value $Value) }
    if ($Name -ceq 'ErrorCode') {
        return (($Value -is [int] -or $Value -is [long]) -and [int64]$Value -eq 807)
    }
    if ($Name -ceq 'ErrorReason') {
        return ($Value -is [string] -and $Value -ceq 'ZtdDeviceIsNotRegistered')
    }
    if ($Name -ceq 'CloudAssignedAadServerData') { return (Test-IsEmptyAadServerData -Value $Value) }
    return $false
}

function Test-IsUnassignedAutopilotPolicyJson {
    param([object]$Value)
    if ($Value -isnot [string]) { return $false }
    $trimmed = $Value.Trim()
    if ($trimmed -eq '' -or $trimmed -match '^\{\s*\}$') { return $true }
    $obj = ConvertFrom-JsonObjectOrNull -Text $trimmed
    if ($null -eq $obj) { return $false }
    foreach ($prop in @($obj.PSObject.Properties)) {
        if (-not (Test-IsUnassignedAutopilotPolicyField -Name $prop.Name -Value $prop.Value)) {
            return $false
        }
    }
    return $true
}

function Format-AutopilotJsonField {
    param(
        [string]$Name,
        [object]$Value
    )
    if ($null -eq $Value) { return "$Name=null" }
    if ($Value -is [bool] -or $Value -is [int] -or $Value -is [long]) { return "$Name=$Value" }
    if ($Name -ceq 'CloudAssignedAadServerData' -and $Value -is [string]) {
        return "$Name=<str:$($Value.Length),emptyZtc=$(Test-IsEmptyAadServerData -Value $Value)>"
    }
    if ($Name -ceq 'ErrorReason' -and $Value -is [string] -and $Value -ceq 'ZtdDeviceIsNotRegistered') {
        return "$Name=ZtdDeviceIsNotRegistered"
    }
    if ($Value -is [string]) { return "$Name=<str:$($Value.Length)>" }
    return "$Name=<$($Value.GetType().Name)>"
}

function Format-PolicyJsonSummary {
    param([object]$Value)
    if ($null -eq $Value) { return '<null>' }
    if ($Value -isnot [string]) { return "<$($Value.GetType().Name)>" }
    $trimmed = $Value.Trim()
    if ($trimmed -eq '') { return 'empty' }
    if ($trimmed -match '^\{\s*\}$') { return '{}' }
    try {
        $obj = $trimmed | ConvertFrom-Json -ErrorAction Stop
    } catch {
        return "non-json(len=$($Value.Length))"
    }
    if (-not $trimmed.StartsWith('{') -or $obj -isnot [System.Management.Automation.PSCustomObject]) {
        return "json-non-object(len=$($Value.Length))"
    }
    # Omit arbitrary string values (keeping only the fixed
    # ZtdDeviceIsNotRegistered sentinel) so a third-party tenant name or ID is
    # never logged.
    $fields = @($obj.PSObject.Properties | Sort-Object Name |
        ForEach-Object { Format-AutopilotJsonField -Name $_.Name -Value $_.Value })
    return "json-object(len=$($Value.Length), fields=[$($fields -join ', ')])"
}

function Test-IsEmptyAutopilotCacheValue {
    param(
        [AllowEmptyString()][string]$Name,
        [object]$Value
    )
    if ($Name -ieq 'ProfileAvailable') {
        return (Test-IsZeroInteger -Value $Value)
    }
    if ($Name -ieq 'PolicyJsonCache') {
        return (Test-IsUnassignedAutopilotPolicyJson -Value $Value)
    }
    return $false
}

function Format-AutopilotCacheSummary {
    param(
        [bool]$Exists,
        [hashtable]$Values = @{},
        [string[]]$SubKeyNames = @()
    )
    if (-not $Exists) { return 'absent' }
    $parts = @()
    foreach ($name in @($Values.Keys | Sort-Object)) {
        $val = $Values[$name]
        if ($name -ieq 'ProfileAvailable') {
            $rendered = if ($null -eq $val) {
                '<null>'
            } elseif ($val -is [int] -or $val -is [long] -or $val -is [uint32]) {
                "$val($($val.GetType().Name))"
            } else {
                "<$($val.GetType().Name)>"
            }
            $parts += "ProfileAvailable=$rendered"
        } elseif ($name -ieq 'PolicyJsonCache') {
            $parts += "PolicyJsonCache=$(Format-PolicyJsonSummary -Value $val)"
        } elseif ($name -eq '') {
            $parts += '(Default)'
        } else {
            $parts += $name
        }
    }
    return "present values=[$($parts -join ', ')] subkeys=[$($SubKeyNames -join ', ')]"
}

function Get-AutopilotCacheSnapshot {
    $apPath = 'HKLM:\SOFTWARE\Microsoft\Provisioning\AutopilotPolicyCache'
    if (-not (Test-Path -LiteralPath $apPath)) {
        return @{ Exists = $false; Values = @{}; SubKeyNames = @() }
    }
    $apKey = Get-Item -LiteralPath $apPath -ErrorAction Stop
    try {
        $values = @{}
        $opts = [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames
        foreach ($name in @($apKey.GetValueNames())) {
            $values[$name] = $apKey.GetValue($name, $null, $opts)
        }
        return @{
            Exists      = $true
            Values      = $values
            SubKeyNames = @($apKey.GetSubKeyNames())
        }
    } finally {
        $apKey.Close()
    }
}

function Get-UnexpectedAutopilotCacheKeys {
    param([hashtable]$Values = @{})
    $bad = @()
    foreach ($name in @($Values.Keys | Sort-Object)) {
        if (-not (Test-IsEmptyAutopilotCacheValue -Name $name -Value $Values[$name])) {
            $bad += if ($name -eq '') { '(Default)' } else { $name }
        }
    }
    return $bad
}

function Assert-NoAutopilotProfile {
    param(
        [bool]$Exists,
        [hashtable]$Values = @{},
        [string[]]$SubKeyNames = @(),
        [bool]$DdsFileExists = $false,
        [object]$DdsFileContent = $null
    )
    # Windows 11 writes ProfileAvailable=0 plus an unassigned metadata-only
    # PolicyJsonCache (empty ZeroTouchConfig) during offline OOBE, and records
    # ErrorCode=807 / ZtdDeviceIsNotRegistered in both PolicyJsonCache and
    # AutopilotDDSZTDFile.json when online DDS finds no registration. Reject
    # any assigned profile, other DDS error code, unexpected registry value,
    # or subkey.
    $unexpected = @()
    $subs = @()
    if ($Exists) {
        $subs = @($SubKeyNames)
        $unexpected += @(Get-UnexpectedAutopilotCacheKeys -Values $Values)
    }
    $ddsText = if ($null -eq $DdsFileContent) { '' } else { $DdsFileContent }
    if ($DdsFileExists -and -not (Test-IsUnassignedAutopilotPolicyJson -Value $ddsText)) {
        $unexpected += 'AutopilotDDSZTDFile.json'
    }
    if ($unexpected.Count -eq 0 -and $subs.Count -eq 0) {
        return
    }
    $summary = Format-AutopilotCacheSummary -Exists $Exists -Values $Values -SubKeyNames $subs
    $ddsSummary = if ($DdsFileExists) { Format-PolicyJsonSummary -Value $DdsFileContent } else { 'absent' }
    throw "Autopilot profile check failed (offending=[$($unexpected -join ', ')]): cache=$summary dds=$ddsSummary"
}

function ConvertFrom-CiToolJson {
    param(
        [string]$Label,
        [int]$ExitCode,
        [string]$Output
    )
    if ($ExitCode -ne 0) {
        throw "$Label failed with exit code ${ExitCode}: $Output"
    }
    if ([string]::IsNullOrWhiteSpace($Output)) {
        throw "$Label returned empty output."
    }
    $parsed = $Output | ConvertFrom-Json -ErrorAction Stop
    if ($null -eq $parsed -or -not ($parsed -is [System.Management.Automation.PSCustomObject])) {
        throw "$Label returned unexpected JSON: $Output"
    }
    $opProp = $parsed.PSObject.Properties['OperationResult']
    if ($null -eq $opProp -or $null -eq $opProp.Value) {
        throw "$Label output missing OperationResult: $Output"
    }
    if (-not ($opProp.Value -is [int] -or $opProp.Value -is [long]) -or [int64]$opProp.Value -ne 0) {
        throw "$Label reported OperationResult=$($opProp.Value): $Output"
    }
    return $parsed
}

function Test-IsSmartAppControlPolicy {
    param([Parameter(Mandatory = $true)][object]$Policy)
    $sacBaseIds = @(
        '0283ac0f-fff1-49ae-ada1-8a933130cad6',
        '1283ac0f-fff1-49ae-ada1-8a933130cad6'
    )
    $nameProp = $Policy.PSObject.Properties['FriendlyName']
    $baseProp = $Policy.PSObject.Properties['BasePolicyID']
    $name = if ($null -ne $nameProp) { [string]$nameProp.Value } else { '' }
    $baseId = if ($null -ne $baseProp) { [string]$baseProp.Value } else { '' }
    return ($name -like 'VerifiedAndReputable*' -or $baseId -in $sacBaseIds)
}

function Test-IsPolicyActive {
    param([Parameter(Mandatory = $true)][object]$Policy)
    $enfProp = $Policy.PSObject.Properties['IsEnforced']
    $authProp = $Policy.PSObject.Properties['IsAuthorized']
    if ($null -eq $enfProp -or $enfProp.Value -isnot [bool] -or
        $null -eq $authProp -or $authProp.Value -isnot [bool]) {
        throw "CiTool.exe policy $(Format-PolicyLabel -Policy $Policy) missing boolean IsEnforced/IsAuthorized."
    }
    return ($enfProp.Value -or $authProp.Value)
}

function Format-PolicyLabel {
    param([Parameter(Mandatory = $true)][object]$Policy)
    $idProp = $Policy.PSObject.Properties['PolicyID']
    $nameProp = $Policy.PSObject.Properties['FriendlyName']
    $id = if ($null -ne $idProp) { [string]$idProp.Value } else { '<unknown>' }
    $name = if ($null -ne $nameProp) { [string]$nameProp.Value } else { '<unknown>' }
    return "$id ($name)"
}

function Assert-SmartAppControlPoliciesInactive {
    param(
        [int]$ExitCode,
        [string]$Output
    )
    $parsed = ConvertFrom-CiToolJson -Label 'CiTool.exe -lp -json' -ExitCode $ExitCode -Output $Output
    $polProp = $parsed.PSObject.Properties['Policies']
    if ($null -eq $polProp -or $polProp.Value -isnot [System.Array]) {
        throw "CiTool.exe -lp -json output missing Policies array: $Output"
    }
    $active = @()
    foreach ($pol in @($polProp.Value)) {
        if ($null -eq $pol -or -not (Test-IsSmartAppControlPolicy -Policy $pol)) {
            continue
        }
        if (Test-IsPolicyActive -Policy $pol) {
            $active += Format-PolicyLabel -Policy $pol
        }
    }
    if ($active.Count -gt 0) {
        throw "Smart App Control policies remain active: $($active -join ', ')"
    }
}

function Test-WindowsEvaluationLicensed {
    param([object[]]$Products = @())
    foreach ($prod in @($Products)) {
        if ($null -eq $prod) { continue }
        $nameProp = $prod.PSObject.Properties['Name']
        $statusProp = $prod.PSObject.Properties['LicenseStatus']
        if ($null -eq $nameProp -or $null -eq $statusProp -or $null -eq $statusProp.Value) {
            continue
        }
        if ([string]$nameProp.Value -like 'Windows*EnterpriseEval*' -and [int]$statusProp.Value -eq 1) {
            return $true
        }
    }
    return $false
}

function Write-OobeDiagnostics {
    if (Test-Path -LiteralPath $oobeNetLog -PathType Leaf) {
        foreach ($line in @(Get-Content -LiteralPath $oobeNetLog -ErrorAction SilentlyContinue)) {
            Write-ExtraLog "oobe-net: $line"
        }
        Remove-Item -LiteralPath $oobeNetLog -Force -ErrorAction SilentlyContinue
    } else {
        Write-ExtraLog "WARNING: $oobeNetLog not found; specialize DisableNetwork may not have run."
    }
    $unattendLog = 'C:\Windows\Panther\UnattendGC\setupact.log'
    if (Test-Path -LiteralPath $unattendLog -PathType Leaf) {
        $hits = @(Select-String -LiteralPath $unattendLog -Pattern 'CZDPTask|Connectivity changed' -ErrorAction SilentlyContinue |
            Select-Object -First 25)
        Write-ExtraLog "OOBE ZDP/connectivity lines in UnattendGC\setupact.log: $($hits.Count)"
        foreach ($hit in $hits) {
            Write-ExtraLog "  setupact: $($hit.Line.Trim())"
        }
    }
}

function Write-AutopilotEventSummary {
    $logName = 'Microsoft-Windows-ModernDeployment-Diagnostics-Provider/Autopilot'
    try {
        # Log timestamps, IDs, and levels only (omit Message to avoid printing
        # any third-party tenant identifiers into public CI logs).
        $events = @(Get-WinEvent -LogName $logName -MaxEvents 15 -ErrorAction Stop)
        Write-ExtraLog "Autopilot recent events ($($events.Count)):"
        foreach ($ev in $events) {
            Write-ExtraLog "  event: $($ev.TimeCreated.ToUniversalTime().ToString('o')) id=$($ev.Id) level=$($ev.LevelDisplayName)"
        }
    } catch {
        Write-ExtraLog "Autopilot event log query skipped: $($_.Exception.Message)"
    }
}

function Invoke-GuestIdentityCheck {
    $activeKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\ComputerName\ActiveComputerName'
    $pendingKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\ComputerName\ComputerName'
    $activeName = [string](Get-ItemProperty -LiteralPath $activeKey -Name 'ComputerName' -ErrorAction Stop).ComputerName
    $pendingName = [string](Get-ItemProperty -LiteralPath $pendingKey -Name 'ComputerName' -ErrorAction Stop).ComputerName
    Write-ExtraLog "ComputerName: env='$env:COMPUTERNAME' active='$activeName' pending='$pendingName'"
    Assert-ComputerName -EnvName $env:COMPUTERNAME -ActiveName $activeName -PendingName $pendingName -Expected 'DOKAN-CI'

    $ddsPath = 'C:\Windows\ServiceState\wmansvc\AutopilotDDSZTDFile.json'
    $ddsExists = Test-Path -LiteralPath $ddsPath -PathType Leaf
    $ddsRaw = $null
    if ($ddsExists) {
        $ddsItem = Get-Item -LiteralPath $ddsPath -Force -ErrorAction Stop
        $ddsRaw = Get-Content -LiteralPath $ddsPath -Raw -ErrorAction Stop
        Write-ExtraLog "AutopilotDDSZTDFile.json: present bytes=$($ddsItem.Length) $(Format-PolicyJsonSummary -Value $ddsRaw)"
    } else {
        Write-ExtraLog 'AutopilotDDSZTDFile.json: absent'
    }

    $ap = Get-AutopilotCacheSnapshot
    $apSummary = Format-AutopilotCacheSummary -Exists $ap.Exists -Values $ap.Values -SubKeyNames $ap.SubKeyNames
    Write-ExtraLog "AutopilotPolicyCache: $apSummary"
    try {
        Assert-NoAutopilotProfile -Exists $ap.Exists -Values $ap.Values -SubKeyNames $ap.SubKeyNames -DdsFileExists $ddsExists -DdsFileContent $ddsRaw
    } catch {
        Write-AutopilotEventSummary
        throw
    }
}

function Invoke-DisableSmartAppControl {
    # With testsigning on, Smart App Control Eval loads a test supplemental
    # policy with FilePath rules that fails SEC_IMAGE with 0xC0000034 on
    # non-MountManager local mounts (#1656), and stalls first launches on
    # offline test VMs (restrict=on). Pass -json so CiTool does not block on
    # "Press Enter to Continue".
    $ciKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\CI\Policy'
    $before = (Get-ItemProperty -LiteralPath $ciKey -Name 'VerifiedAndReputablePolicyState' -ErrorAction SilentlyContinue)
    $beforeVal = if ($null -ne $before) { $before.VerifiedAndReputablePolicyState } else { '<unset>' }
    Write-ExtraLog "VerifiedAndReputablePolicyState before=$beforeVal"

    Set-ItemProperty -LiteralPath $ciKey -Name 'VerifiedAndReputablePolicyState' -Type DWord -Value 0 -ErrorAction Stop
    $ciTool = 'C:\Windows\System32\CiTool.exe'
    $refresh = Invoke-NativeCapture -FilePath $ciTool -Arguments @('-r', '-json')
    Write-ExtraLog "CiTool -r -json exit=$($refresh.ExitCode): $($refresh.Output)"
    [void](ConvertFrom-CiToolJson -Label 'CiTool.exe -r -json' -ExitCode $refresh.ExitCode -Output $refresh.Output)

    $afterVal = (Get-ItemProperty -LiteralPath $ciKey -Name 'VerifiedAndReputablePolicyState' -ErrorAction Stop).VerifiedAndReputablePolicyState
    Write-ExtraLog "VerifiedAndReputablePolicyState after=$afterVal"
    if ([int]$afterVal -ne 0) {
        throw "VerifiedAndReputablePolicyState reverted to $afterVal after CiTool refresh."
    }

    $listRes = Invoke-NativeCapture -FilePath $ciTool -Arguments @('-lp', '-json')
    Assert-SmartAppControlPoliciesInactive -ExitCode $listRes.ExitCode -Output $listRes.Output
    Write-ExtraLog 'Confirmed all VerifiedAndReputable* Code Integrity policies are inactive.'
}

function Invoke-DefenderCloudDisable {
    if (-not (Get-Command Set-MpPreference -ErrorAction SilentlyContinue)) {
        Write-ExtraLog 'Defender cmdlets not present; skipping cloud preference update.'
        return
    }
    # Test VMs run offline (restrict=on), so disable cloud lookups (0) and
    # sample uploads (2 = never send) while leaving local scanning and
    # C:\Program Files\Dokan intact.
    try {
        Set-MpPreference -MAPSReporting 0 -ErrorAction Stop
    } catch {
        Write-ExtraLog "WARNING: Set-MpPreference -MAPSReporting 0 failed: $($_.Exception.Message)"
    }
    try {
        Set-MpPreference -SubmitSamplesConsent 2 -ErrorAction Stop
    } catch {
        Write-ExtraLog "WARNING: Set-MpPreference -SubmitSamplesConsent 2 failed: $($_.Exception.Message)"
    }
    try {
        $pref = Get-MpPreference -ErrorAction Stop
        $excls = @($pref.ExclusionPath | Where-Object { -not [string]::IsNullOrWhiteSpace($_) })
        Write-ExtraLog "Defender prefs: MAPSReporting=$($pref.MAPSReporting) SubmitSamplesConsent=$($pref.SubmitSamplesConsent) ExclusionPath=$($excls -join ', ')"
    } catch {
        Write-ExtraLog "WARNING: Get-MpPreference failed: $($_.Exception.Message)"
    }
    if (Get-Command Get-MpComputerStatus -ErrorAction SilentlyContinue) {
        try {
            $st = Get-MpComputerStatus -ErrorAction Stop
            $sacProp = $st.PSObject.Properties['SmartAppControlState']
            $sac = if ($null -ne $sacProp) { $sacProp.Value } else { '<unknown>' }
            Write-ExtraLog "Defender status: SmartAppControlState=$sac IsTamperProtected=$($st.IsTamperProtected) RealTimeProtectionEnabled=$($st.RealTimeProtectionEnabled)"
        } catch {
            Write-ExtraLog "WARNING: Get-MpComputerStatus failed: $($_.Exception.Message)"
        }
    }
}

function Write-LicensingProducts {
    param([object[]]$Products = @())
    foreach ($lic in @($Products)) {
        $days = [math]::Round(($lic.GracePeriodRemaining / 1440.0), 1)
        Write-ExtraLog "License: $($lic.Name) status=$($lic.LicenseStatus) graceRemaining=${days}d ($($lic.GracePeriodRemaining)m)"
    }
}

function Invoke-EvaluationLicenseCheck {
    $lics = @(Get-CimInstance -ClassName SoftwareLicensingProduct -Filter 'PartialProductKey IS NOT NULL' -ErrorAction Stop)
    Write-LicensingProducts -Products $lics
    if (Test-WindowsEvaluationLicensed -Products $lics) {
        return
    }
    # Use cscript.exe (non-modal) with a 60s script timeout so activation never
    # opens a GUI dialog or hangs the bake.
    $slmgr = 'C:\Windows\System32\slmgr.vbs'
    for ($attempt = 1; $attempt -le 3; $attempt++) {
        Write-ExtraLog "Triggering evaluation activation (attempt $attempt/3)..."
        $ato = Invoke-NativeCapture -FilePath 'cscript.exe' -Arguments @('//nologo', '//T:60', $slmgr, '/ato')
        Write-ExtraLog "slmgr /ato exit=$($ato.ExitCode): $($ato.Output)"
        Start-Sleep -Seconds (5 * $attempt)
        $lics = @(Get-CimInstance -ClassName SoftwareLicensingProduct -Filter 'PartialProductKey IS NOT NULL' -ErrorAction Stop)
        Write-LicensingProducts -Products $lics
        if (Test-WindowsEvaluationLicensed -Products $lics) {
            return
        }
    }
    $summary = ($lics | ForEach-Object { "$($_.Name)=$($_.LicenseStatus)" }) -join '; '
    throw "Windows evaluation license did not reach LicenseStatus=1 after 3 attempts ($summary)."
}

function Get-DirectoryChildrenSafe {
    param([Parameter(Mandatory = $true)][string]$Path)
    try {
        $dir = New-Object System.IO.DirectoryInfo($Path)
        return @{
            Ok    = $true
            Files = @($dir.GetFiles())
            Dirs  = @($dir.GetDirectories())
        }
    } catch {
        return @{ Ok = $false; Files = @(); Dirs = @() }
    }
}

function Get-DirectorySizeSummary {
    param([Parameter(Mandatory = $true)][string]$Path)
    if (-not (Test-Path -LiteralPath $Path -PathType Container)) {
        return @{ Exists = $false; Bytes = [int64]0; Files = [int64]0; Skipped = 0 }
    }
    $stack = New-Object 'System.Collections.Generic.Stack[string]'
    $stack.Push($Path)
    [int64]$bytes = 0
    [int64]$files = 0
    $skipped = 0
    $reparse = [System.IO.FileAttributes]::ReparsePoint
    while ($stack.Count -gt 0) {
        $children = Get-DirectoryChildrenSafe -Path $stack.Pop()
        if (-not $children.Ok) {
            $skipped++
            continue
        }
        # Count file reparse points (CompactOS/WOF files set ReparsePoint);
        # skip only directory reparse points to avoid traversing junctions.
        foreach ($file in $children.Files) {
            $bytes += $file.Length
            $files++
        }
        foreach ($sub in $children.Dirs) {
            if (($sub.Attributes -band $reparse) -eq 0) {
                $stack.Push($sub.FullName)
            }
        }
    }
    return @{ Exists = $true; Bytes = $bytes; Files = $files; Skipped = $skipped }
}

function Format-DriveLetter {
    param([object]$Letter)
    if ($null -eq $Letter) { return '-' }
    $text = [string]$Letter
    # Get-Partition and Get-Volume return a NUL char when no letter is assigned.
    if ([string]::IsNullOrWhiteSpace($text) -or $text[0] -eq [char]0) { return '-' }
    return $text
}

function Write-StorageDiagnostics {
    Write-ExtraLog 'Storage diagnostics (read-only, pre-DISM cleanup and pre-powercfg):'
    try {
        foreach ($part in @(Get-Partition -ErrorAction Stop | Sort-Object DiskNumber, PartitionNumber)) {
            $mib = [math]::Round(($part.Size / 1MB), 1)
            $drv = Format-DriveLetter -Letter $part.DriveLetter
            Write-ExtraLog "  Partition disk=$($part.DiskNumber) num=$($part.PartitionNumber) drive='$drv' type='$($part.Type)' size=${mib} MiB"
        }
        foreach ($vol in @(Get-Volume -ErrorAction Stop)) {
            $sz = [math]::Round(($vol.Size / 1MB), 1)
            $rem = [math]::Round(($vol.SizeRemaining / 1MB), 1)
            $drv = Format-DriveLetter -Letter $vol.DriveLetter
            Write-ExtraLog "  Volume drive='$drv' label='$($vol.FileSystemLabel)' fs='$($vol.FileSystemType)' size=${sz} MiB free=${rem} MiB"
        }
    } catch {
        Write-ExtraLog "WARNING: partition/volume query failed: $($_.Exception.Message)"
    }

    $compact = Invoke-NativeCapture -FilePath 'compact.exe' -Arguments @('/compactos:query')
    Write-ExtraLog "compact /compactos:query (exit=$($compact.ExitCode)): $($compact.Output)"
    $reagent = Invoke-NativeCapture -FilePath 'reagentc.exe' -Arguments @('/info')
    Write-ExtraLog "reagentc /info (exit=$($reagent.ExitCode)): $($reagent.Output)"
    $compStore = Invoke-NativeCapture -FilePath 'dism.exe' -Arguments @('/Online', '/Cleanup-Image', '/AnalyzeComponentStore')
    Write-ExtraLog "DISM /AnalyzeComponentStore (exit=$($compStore.ExitCode)): $($compStore.Output)"

    foreach ($rootFile in @(Get-ChildItem -LiteralPath 'C:\' -Force -File -ErrorAction SilentlyContinue)) {
        $mib = [math]::Round(($rootFile.Length / 1MB), 1)
        Write-ExtraLog "  RootFile $($rootFile.FullName) logical=${mib} MiB"
    }

    # Omit C:\Windows\WinSxS here because hardlinks overcount; DISM above
    # reports its actual footprint.
    $dirs = @(
        'C:\Program Files',
        'C:\Program Files\WindowsApps',
        'C:\Program Files (x86)',
        'C:\Program Files (x86)\Microsoft',
        'C:\Program Files (x86)\Windows Kits',
        'C:\ProgramData',
        'C:\Users',
        'C:\Recovery',
        'C:\Windows\Installer',
        'C:\Windows\SoftwareDistribution',
        'C:\Windows\System32',
        'C:\Windows\System32\DriverStore',
        'C:\Windows\System32\Recovery',
        'C:\Windows\SysWOW64',
        'C:\Windows\SystemApps',
        'C:\Windows\assembly',
        'C:\Windows\Microsoft.NET',
        'C:\Windows\Fonts',
        'C:\Windows\Panther',
        'C:\Windows\Temp'
    )
    foreach ($dir in $dirs) {
        $sum = Get-DirectorySizeSummary -Path $dir
        if ($sum.Exists) {
            $mib = [math]::Round(($sum.Bytes / 1MB), 1)
            Write-ExtraLog "  Dir $dir logical=${mib} MiB files=$($sum.Files) skipped=$($sum.Skipped)"
        }
    }

    try {
        $appx = @(Get-AppxProvisionedPackage -Online -ErrorAction Stop | Sort-Object DisplayName)
        $names = ($appx | ForEach-Object { $_.DisplayName }) -join ', '
        Write-ExtraLog "  Provisioned AppX ($($appx.Count)): $names"
    } catch {
        Write-ExtraLog "WARNING: Get-AppxProvisionedPackage failed: $($_.Exception.Message)"
    }
}

function Invoke-ClientStorageCleanup {
    # Windows Update is disabled in CI images, so disable Reserved Storage to
    # avoid keeping ~7 GB reserved for feature/quality updates.
    $rsBefore = Invoke-NativeCapture -FilePath 'dism.exe' -Arguments @('/Online', '/Get-ReservedStorageState')
    Write-ExtraLog "ReservedStorage before (exit=$($rsBefore.ExitCode)): $($rsBefore.Output)"
    if ($rsBefore.ExitCode -eq 0 -and $rsBefore.Output -match 'Reserved storage is enabled') {
        $rsSet = Invoke-NativeCapture -FilePath 'dism.exe' -Arguments @('/Online', '/Set-ReservedStorageState', '/State:Disabled')
        Write-ExtraLog "ReservedStorage disable (exit=$($rsSet.ExitCode)): $($rsSet.Output)"
        $rsAfter = Invoke-NativeCapture -FilePath 'dism.exe' -Arguments @('/Online', '/Get-ReservedStorageState')
        Write-ExtraLog "ReservedStorage after (exit=$($rsAfter.ExitCode)): $($rsAfter.Output)"
    }

    if (Get-Command Delete-DeliveryOptimizationCache -ErrorAction SilentlyContinue) {
        try {
            Delete-DeliveryOptimizationCache -Force -ErrorAction Stop | Out-Null
            Write-ExtraLog 'Cleared Delivery Optimization cache.'
        } catch {
            Write-ExtraLog "WARNING: Delete-DeliveryOptimizationCache failed: $($_.Exception.Message)"
        }
    }
    $doCache = 'C:\Windows\ServiceProfiles\NetworkService\AppData\Local\Microsoft\Windows\DeliveryOptimization\Cache\*'
    Remove-Item -Path $doCache -Recurse -Force -ErrorAction SilentlyContinue
}

function Invoke-ProvisionPhase {
    Write-OobeDiagnostics

    & net.exe user Administrator /active:yes | Out-Null
    if ($LASTEXITCODE -ne 0) {
        throw "net user Administrator /active:yes failed: $LASTEXITCODE"
    }
    $adminUser = Get-LocalUser -Name 'Administrator'
    Write-ExtraLog "Administrator Enabled=$($adminUser.Enabled)"
    if (-not $adminUser.Enabled) {
        throw 'Built-in Administrator account is still disabled.'
    }

    # Log desktop shell and Search state without disabling them so client-OS
    # behavior stays faithful during IFSTest and driver-unload checks.
    $wsearch = Get-Service -Name 'WSearch' -ErrorAction SilentlyContinue
    if ($null -ne $wsearch) {
        Write-ExtraLog "WSearch Status=$($wsearch.Status) StartType=$($wsearch.StartType)"
    }
    $shellProcs = @(Get-Process -Name 'explorer', 'sihost' -ErrorAction SilentlyContinue |
        ForEach-Object { "$($_.ProcessName)(pid=$($_.Id),session=$($_.SessionId))" })
    Write-ExtraLog "Shell processes: $($shellProcs -join ', ')"

    Invoke-DisableSmartAppControl
    Invoke-DefenderCloudDisable
    Invoke-EvaluationLicenseCheck
    Invoke-ClientStorageCleanup

    try {
        Write-StorageDiagnostics
    } catch {
        Write-ExtraLog "WARNING: storage diagnostics failed: $($_.Exception.Message)"
    }

    # Check hostname and Autopilot cache last so any delayed post-logon lookup
    # while the NIC is up is also caught before the bake succeeds.
    Invoke-GuestIdentityCheck
}

if ($Phase -eq 'DisableNetwork' -or $Phase -eq 'EnableNetwork') {
    # Never fail Windows Setup with a modal error or block the chained
    # run_provisioning.cmd (which powers off QEMU on failure).
    try {
        Invoke-OobeNetworkToggle -Enabled ($Phase -eq 'EnableNetwork')
    } catch {
        Write-OobeNetLog "WARNING: $Phase failed: $($_.Exception.Message)"
    }
    exit 0
}

try {
    Invoke-ProvisionPhase
    exit 0
} catch {
    Write-ExtraLog "FAILED: $($_.Exception.Message)"
    Write-ExtraLog ($_.ScriptStackTrace | Out-String)
    exit 1
}
