[CmdletBinding()]
param(
    [string]$Installer,
    [string]$PublisherKey = '',
    [string]$Root = '',
    [switch]$Execute,
    [switch]$AllowMachineChanges,
    [string]$Confirmation = '',
    [string]$EvidenceDirectory = '',
    [int]$ServiceTimeoutSeconds = 45,
    [int]$UninstallTimeoutSeconds = 30
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$script:ExpectedServiceName = 'chast-host'
$script:ExpectedAppId = 'chast'
$script:ExpectedRules = @('chast host', 'chast host tcp', 'chast tunnel', 'chast tunnel discovery')
$script:ExpectedConfirmation = 'RUN CHAST H01 ACCEPTANCE'
$script:DefaultTimeoutSeconds = 45

function Resolve-FullPath {
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][string]$Base
    )
    if ([System.IO.Path]::IsPathRooted($Path)) {
        return [System.IO.Path]::GetFullPath($Path)
    }
    return [System.IO.Path]::GetFullPath((Join-Path $Base $Path))
}

function Assert-PositiveTimeout {
    param([int]$Value, [string]$Name)
    if ($Value -lt 5 -or $Value -gt 600) {
        throw "$Name must be from 5 to 600 seconds; got $Value."
    }
}

function Get-FileRecord {
    param([Parameter(Mandatory = $true)][string]$Path)
    $item = Get-Item -LiteralPath $Path -Force -ErrorAction Stop
    if ($item.PSIsContainer -or
        ($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
        throw "Expected a plain file at $Path."
    }
    if ($item.Length -le 0) {
        throw "Refusing an empty file at $Path."
    }
    return [ordered]@{
        Path = $item.FullName
        Size = [long]$item.Length
        SHA256 = (Get-FileHash -LiteralPath $item.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    }
}

function Read-JsonFile {
    param([Parameter(Mandatory = $true)][string]$Path)
    $raw = Get-Content -LiteralPath $Path -Raw -Encoding UTF8 -ErrorAction Stop
    try {
        return $raw | ConvertFrom-Json -ErrorAction Stop
    }
    catch {
        throw "Invalid release JSON at ${Path}: $($_.Exception.Message)"
    }
}

function Read-ManifestInfo {
    param([Parameter(Mandatory = $true)][string]$Path)
    $info = [ordered]@{}
    $lines = @(Get-Content -LiteralPath $Path -Encoding UTF8 -ErrorAction Stop)
    if ($lines.Count -eq 0 -or $lines[0] -cne 'chast-release-manifest-v1') {
        throw "Release manifest $Path does not start with chast-release-manifest-v1."
    }
    $lineNumber = 1
    foreach ($line in $lines[1..($lines.Count - 1)]) {
        $lineNumber++
        $separator = $line.IndexOf('=')
        if ($separator -le 0) {
            throw "Release manifest $Path has an invalid field on line $lineNumber."
        }
        $key = $line.Substring(0, $separator)
        if ($info.Contains($key)) {
            throw "Release manifest $Path repeats field '$key'."
        }
        $info[$key] = $line.Substring($separator + 1)
    }
    return $info
}

function Assert-InstallerEvidence {
    param(
        [Parameter(Mandatory = $true)][string]$InstallerPath,
        [Parameter(Mandatory = $true)][string]$PublisherPublicKey
    )
    $installerRecord = Get-FileRecord $InstallerPath
    $manifestPath = "$InstallerPath.release-manifest"
    $signaturePath = "$manifestPath.sig"
    $manifestRecord = Get-FileRecord $manifestPath
    $signatureRecord = Get-FileRecord $signaturePath
    $manifest = Read-ManifestInfo $manifestPath
    foreach ($field in @('key_id', 'name', 'version', 'size', 'sha256', 'build_id')) {
        if (-not $manifest.Contains($field) -or [string]::IsNullOrWhiteSpace([string]$manifest[$field])) {
            throw "Installer release manifest $manifestPath lacks '$field'."
        }
    }
    if (-not [string]::Equals([string]$manifest['name'], [System.IO.Path]::GetFileName($InstallerPath),
                              [System.StringComparison]::Ordinal)) {
        throw "Installer manifest names '$($manifest['name'])', expected '$([System.IO.Path]::GetFileName($InstallerPath))'."
    }
    if ([long]$manifest['size'] -ne $installerRecord.Size) {
        throw "Installer manifest size does not match the installer bytes."
    }
    if (-not [string]::Equals([string]$manifest['sha256'], $installerRecord.SHA256,
                              [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "Installer manifest SHA-256 does not match the installer bytes."
    }

    $recordPath = $InstallerPath -replace '-setup\.exe$', '-release.json'
    if (-not (Test-Path -LiteralPath $recordPath -PathType Leaf)) {
        throw "Missing adjacent release record: $recordPath"
    }
    $recordSignaturePath = "$recordPath.sig"
    if (-not (Test-Path -LiteralPath $recordSignaturePath -PathType Leaf)) {
        throw "Missing release record signature: $recordSignaturePath"
    }
    $record = Read-JsonFile $recordPath
    if ([string]$record.schema -ne 'chast-release-record-v1') {
        throw "Unsupported release record schema '$($record.schema)'."
    }
    if ([string]::IsNullOrWhiteSpace([string]$record.build_id)) {
        throw 'Release record lacks build_id.'
    }
    $publisherKeyID = [string]$record.publisher_key_id
    if ($publisherKeyID -notmatch '^[0-9a-f]{16}$') {
        throw "Release record publisher_key_id is not 16 lowercase hexadecimal characters."
    }
    if (-not [string]::Equals([string]$record.publisher_public_key, $PublisherPublicKey,
                              [System.StringComparison]::Ordinal)) {
        throw 'The independent publisher key does not match the release record.'
    }
    if ([string]$manifest['key_id'] -ne $publisherKeyID) {
        throw 'Installer manifest key_id does not match the release record.'
    }
    $matchingArtifacts = @($record.artifacts | Where-Object {
        [string]::Equals([string]$_.name, [System.IO.Path]::GetFileName($InstallerPath),
                          [System.StringComparison]::Ordinal)
    })
    if ($matchingArtifacts.Count -ne 1) {
        throw "Release record must list the installer exactly once; found $($matchingArtifacts.Count)."
    }
    $artifact = $matchingArtifacts[0]
    if ([long]$artifact.size -ne $installerRecord.Size -or
        -not [string]::Equals([string]$artifact.sha256, $installerRecord.SHA256,
                              [System.StringComparison]::OrdinalIgnoreCase)) {
        throw 'Release record installer size or SHA-256 does not match the bytes on disk.'
    }
    if (-not [string]::Equals([string]$artifact.manifest, [System.IO.Path]::GetFileName($manifestPath),
                              [System.StringComparison]::Ordinal) -or
        -not [string]::Equals([string]$artifact.signature, [System.IO.Path]::GetFileName($signaturePath),
                              [System.StringComparison]::Ordinal)) {
        throw 'Release record manifest or signature name does not match the adjacent installer sidecars.'
    }
    return [ordered]@{
        Installer = $installerRecord
        Manifest = $manifestRecord
        Signature = $signatureRecord
        ReleaseRecord = Get-FileRecord $recordPath
        ReleaseRecordSignature = Get-FileRecord $recordSignaturePath
        Version = [string]$record.version
        BuildID = [string]$record.build_id
        PublisherKeyID = $publisherKeyID
        PublisherPublicKey = $PublisherPublicKey
        ManifestBuildID = [string]$manifest['build_id']
        ManifestName = [string]$manifest['name']
    }
}

function Get-InstallState {
    param(
        [Parameter(Mandatory = $true)][string]$InstallRoot,
        [Parameter(Mandatory = $true)][string]$MachineSettingsPath,
        [string]$DataRoot = ''
    )
    $errors = [System.Collections.Generic.List[string]]::new()
    $service = $null
    $allServices = @()
    $processes = @()
    $rules = @()
    try {
        $service = Get-CimInstance Win32_Service -Filter "Name='$script:ExpectedServiceName'" -ErrorAction Stop
    }
    catch {
        $errors.Add("Query $script:ExpectedServiceName via SCM: $($_.Exception.Message)")
    }
    try {
        $allServices = @(Get-CimInstance Win32_Service -ErrorAction Stop | Where-Object {
            $_.Name -like 'ChastPortableHelper-*'
        })
    }
    catch {
        $errors.Add("Enumerate temporary helper services via SCM: $($_.Exception.Message)")
    }
    try {
        $processes = @(Get-CimInstance Win32_Process -ErrorAction Stop | Where-Object {
            $_.Name -in @('chast-host.exe', 'chast-service.exe', 'chast_viewer.exe')
        })
    }
    catch {
        $errors.Add("Enumerate product processes: $($_.Exception.Message)")
    }
    try {
        $rules = @(Get-NetFirewallRule -All -ErrorAction Stop | Where-Object {
            $script:ExpectedRules -contains $_.Name -or $script:ExpectedRules -contains $_.DisplayName
        })
    }
    catch {
        $errors.Add("Enumerate product firewall rules: $($_.Exception.Message)")
    }

    $rootExists = Test-Path -LiteralPath $InstallRoot
    $settingsExists = Test-Path -LiteralPath $MachineSettingsPath -PathType Leaf
    $machineStateRoot = if ($DataRoot) { $DataRoot } else { Split-Path -Parent $MachineSettingsPath }
    $stagingRoot = Join-Path $machineStateRoot 'PortableHelper'
    $stagingExists = Test-Path -LiteralPath $stagingRoot
    $stagingCount = 0
    if ($stagingExists) {
        try {
            $stagingCount = @(Get-ChildItem -LiteralPath $stagingRoot -Force -ErrorAction Stop).Count
        }
        catch {
            $errors.Add("Enumerate PortableHelper staging: $($_.Exception.Message)")
        }
    }
    return [ordered]@{
        InstallRoot = $InstallRoot
        InstallRootExists = [bool]$rootExists
        MachineSettings = $MachineSettingsPath
        MachineSettingsExists = [bool]$settingsExists
        StagingRoot = $stagingRoot
        StagingRootExists = [bool]$stagingExists
        StagingEntries = [int]$stagingCount
        Service = $service
        TemporaryServices = @($allServices)
        Processes = @($processes)
        FirewallRules = @($rules)
        QueryErrors = @($errors)
    }
}

function Assert-CleanState {
    param($State, [string]$Phase)
    if ($State.QueryErrors.Count -gt 0) {
        throw "$Phase state query failed: $($State.QueryErrors -join '; ')"
    }
    if ($null -ne $State.Service) {
        throw "$Phase refused: $script:ExpectedServiceName already exists."
    }
    if ($State.TemporaryServices.Count -gt 0) {
        throw "$Phase refused: temporary ChastPortableHelper services exist."
    }
    if ($State.Processes.Count -gt 0) {
        $names = ($State.Processes | ForEach-Object { "$($_.Name)($($_.ProcessId))" }) -join ', '
        throw "$Phase refused: product processes are already running: $names"
    }
    if ($State.FirewallRules.Count -gt 0) {
        $names = ($State.FirewallRules | ForEach-Object { $_.Name }) -join ', '
        throw "$Phase refused: product firewall rules already exist: $names"
    }
    if ($State.InstallRootExists) {
        throw "$Phase refused: install root already exists at $($State.InstallRoot)."
    }
    if ($State.StagingRootExists -and $State.StagingEntries -gt 0) {
        throw "$Phase refused: portable helper staging entries exist at $($State.StagingRoot)."
    }
}

function Get-TrustedPathIssue {
    param([Parameter(Mandatory = $true)][string]$Path)
    $trustedSids = @(
        'S-1-5-18',
        'S-1-5-32-544',
        'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464'
    )
    $writeMask = 0x2 -bor 0x4 -bor 0x10 -bor 0x100 -bor 0x40 -bor 0x10000 -bor
        0x40000 -bor 0x80000 -bor 0x40000000 -bor 0x10000000
    $root = Get-Item -LiteralPath $Path -Force -ErrorAction Stop
    if (-not $root.PSIsContainer) {
        return "Path $Path is not a directory."
    }
    if (($root.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
        return "Path $Path is a reparse point."
    }
    $acl = Get-Acl -LiteralPath $Path -ErrorAction Stop
    try {
        $ownerSid = ([System.Security.Principal.NTAccount]$acl.Owner).Translate(
            [System.Security.Principal.SecurityIdentifier]).Value
    }
    catch {
        return "Path $Path owner '$($acl.Owner)' cannot be resolved to a SID."
    }
    if ($ownerSid -notin $trustedSids) {
        return "Path $Path is owned by $ownerSid."
    }
    foreach ($rule in $acl.Access) {
        if ($rule.AccessControlType -ne [System.Security.AccessControl.AccessControlType]::Allow) {
            continue
        }
        if (([int64]$rule.PropagationFlags -band 2) -ne 0) {
            continue
        }
        if (([int64]$rule.FileSystemRights -band $writeMask) -eq 0) {
            continue
        }
        try {
            $identitySid = $rule.IdentityReference.Translate(
                [System.Security.Principal.SecurityIdentifier]).Value
        }
        catch {
            return "Path $Path has an allow ACE for unresolved identity '$($rule.IdentityReference.Value)'."
        }
        if ($identitySid -notin $trustedSids) {
            return "Path $Path grants write access to $($rule.IdentityReference.Value) ($identitySid)."
        }
    }
    return ''
}

function Get-TrustedAncestorIssue {
    param(
        [Parameter(Mandatory = $true)][string]$Path,
        [Parameter(Mandatory = $true)][string]$TrustedRoot
    )
    $fullPath = [System.IO.Path]::GetFullPath($Path)
    $fullRoot = [System.IO.Path]::GetFullPath($TrustedRoot).TrimEnd(
        [System.IO.Path]::DirectorySeparatorChar,
        [System.IO.Path]::AltDirectorySeparatorChar)
    $comparison = [System.StringComparison]::OrdinalIgnoreCase
    if (-not $fullPath.StartsWith(
            $fullRoot + [System.IO.Path]::DirectorySeparatorChar, $comparison)) {
        return "$fullPath is not below the trusted root $fullRoot."
    }
    $current = $fullRoot
    $rootIssue = Get-TrustedPathIssue $current
    if ($rootIssue) {
        return $rootIssue
    }
    $relative = $fullPath.Substring($fullRoot.Length).TrimStart(
        [System.IO.Path]::DirectorySeparatorChar,
        [System.IO.Path]::AltDirectorySeparatorChar)
    foreach ($segment in ($relative -split '[\\/]')) {
        if ([string]::IsNullOrWhiteSpace($segment)) {
            continue
        }
        if ($segment -eq '..') {
            return "Path $fullPath contains a parent-directory segment."
        }
        $current = Join-Path $current $segment
        if (-not (Test-Path -LiteralPath $current)) {
            continue
        }
        $issue = Get-TrustedPathIssue $current
        if ($issue) {
            return $issue
        }
    }
    return ''
}

function Get-ProgramDataIssue {
    param([Parameter(Mandatory = $true)][string]$Directory)
    if (-not (Test-Path -LiteralPath $Directory)) {
        return ''
    }
    return Get-TrustedPathIssue $Directory
}

function Assert-ProductService {
    param($State)
    if ($null -eq $State.Service) {
        throw "$script:ExpectedServiceName is not registered."
    }
    if ($State.Service.State -ne 'Running') {
        throw "$script:ExpectedServiceName is $($State.Service.State), expected Running."
    }
    $expectedCommand = '"' + (Join-Path $State.InstallRoot 'chast-service.exe') + '" --run'
    if (-not [string]::Equals([string]$State.Service.PathName, $expectedCommand,
                              [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "Service path is '$($State.Service.PathName)', expected '$expectedCommand'."
    }
    if ($State.Service.StartName -notin @('LocalSystem', 'NT AUTHORITY\SYSTEM')) {
        throw "Service account is '$($State.Service.StartName)', expected LocalSystem."
    }
    $report = [ordered]@{
        Name = [string]$State.Service.Name
        State = [string]$State.Service.State
        PathName = [string]$State.Service.PathName
        StartName = [string]$State.Service.StartName
        ProcessId = [int]$State.Service.ProcessId
    }
    return $report
}

function Assert-SystemWorker {
    param([Parameter(Mandatory = $true)][string]$ServiceExe)
    $workers = @(Get-CimInstance Win32_Process -Filter "Name='chast-service.exe'" -ErrorAction Stop |
        Where-Object { $_.CommandLine -match '(?i)(?:^|\s)--worker(?:\s|$)' })
    if ($workers.Count -ne 1) {
        throw "Expected exactly one chast-service.exe --worker; found $($workers.Count)."
    }
    $worker = $workers[0]
    if (-not [string]::Equals([string]$worker.ExecutablePath, $ServiceExe,
                              [System.StringComparison]::OrdinalIgnoreCase)) {
        throw "Worker image is '$($worker.ExecutablePath)', expected '$ServiceExe'."
    }
    if ($worker.SessionId -eq 0) {
        throw 'The worker is in session 0; an interactive session worker was expected.'
    }
    $owner = Invoke-CimMethod -InputObject $worker -MethodName GetOwner -ErrorAction Stop
    if ($owner.ReturnValue -ne 0 -or
        -not [string]::Equals([string]$owner.User, 'SYSTEM', [System.StringComparison]::Ordinal)) {
        throw "Worker owner is '$($owner.Domain)\$($owner.User)', expected SYSTEM."
    }
    $creation = [string]$worker.CreationDate
    return [ordered]@{
        ProcessId = [int]$worker.ProcessId
        SessionId = [int]$worker.SessionId
        Owner = "$($owner.Domain)\$($owner.User)"
        ExecutablePath = [string]$worker.ExecutablePath
        CreationDate = $creation
    }
}

function Get-FirewallRuleSnapshot {
    param([string]$Name)
    $matches = @(Get-NetFirewallRule -All -ErrorAction Stop | Where-Object {
        $_.Name -eq $Name -or $_.DisplayName -eq $Name
    })
    if ($matches.Count -ne 1) {
        throw "Expected exactly one firewall rule '$Name'; found $($matches.Count)."
    }
    $rule = $matches[0]
    $application = Get-NetFirewallApplicationFilter -AssociatedNetFirewallRule $rule -ErrorAction Stop
    $port = Get-NetFirewallPortFilter -AssociatedNetFirewallRule $rule -ErrorAction Stop
    return [ordered]@{
        Name = [string]$rule.Name
        DisplayName = [string]$rule.DisplayName
        Enabled = [bool]$rule.Enabled
        Direction = [string]$rule.Direction
        Action = [string]$rule.Action
        Program = [string]$application.Program
        Protocol = [string]$port.Protocol
        LocalPort = [string]$port.LocalPort
    }
}

function Assert-FirewallRules {
    param([string]$InstallRoot)
    $hostProgram = Join-Path $InstallRoot 'chast-host.exe'
    $tunnelProgram = Join-Path $InstallRoot 'chast-tunnel.exe'
    $rules = [ordered]@{}
    foreach ($name in $script:ExpectedRules) {
        $rule = Get-FirewallRuleSnapshot $name
        if (-not $rule.Enabled -or $rule.Direction -ne 'Inbound' -or $rule.Action -ne 'Allow') {
            throw "Firewall rule '$name' is not enabled inbound allow."
        }
        $expectedProgram = if ($name -like 'chast tunnel*') { $tunnelProgram } else { $hostProgram }
        if (-not [string]::Equals($rule.Program, $expectedProgram,
                                  [System.StringComparison]::OrdinalIgnoreCase)) {
            throw "Firewall rule '$name' targets '$($rule.Program)', expected '$expectedProgram'."
        }
        $rules[$name] = $rule
    }
    return $rules
}

function Wait-ServiceRunning {
    param([int]$TimeoutSeconds)
    $watch = [System.Diagnostics.Stopwatch]::StartNew()
    while ($watch.Elapsed.TotalSeconds -lt $TimeoutSeconds) {
        $service = Get-CimInstance Win32_Service -Filter "Name='$script:ExpectedServiceName'" -ErrorAction Stop
        if ($null -ne $service -and $service.State -eq 'Running') {
            return $service
        }
        Start-Sleep -Milliseconds 400
    }
    throw "$script:ExpectedServiceName did not reach Running within $TimeoutSeconds seconds."
}

function Wait-ServiceAbsent {
    param([int]$TimeoutSeconds)
    $watch = [System.Diagnostics.Stopwatch]::StartNew()
    while ($watch.Elapsed.TotalSeconds -lt $TimeoutSeconds) {
        $service = Get-CimInstance Win32_Service -Filter "Name='$script:ExpectedServiceName'" -ErrorAction Stop
        if ($null -eq $service) {
            return
        }
        Start-Sleep -Milliseconds 400
    }
    throw "$script:ExpectedServiceName still exists after $TimeoutSeconds seconds."
}

function Wait-ServiceStopped {
    param([int]$TimeoutSeconds)
    $watch = [System.Diagnostics.Stopwatch]::StartNew()
    while ($watch.Elapsed.TotalSeconds -lt $TimeoutSeconds) {
        $service = Get-CimInstance Win32_Service -Filter "Name='$script:ExpectedServiceName'" -ErrorAction Stop
        if ($null -ne $service -and $service.State -eq 'Stopped') {
            return $service
        }
        Start-Sleep -Milliseconds 400
    }
    throw "$script:ExpectedServiceName did not reach Stopped within $TimeoutSeconds seconds."
}

function Wait-InstallRootAbsent {
    param([string]$InstallRoot, [int]$TimeoutSeconds)
    $target = [System.IO.Path]::GetFullPath($InstallRoot)
    $watch = [System.Diagnostics.Stopwatch]::StartNew()
    while ($watch.Elapsed.TotalSeconds -lt $TimeoutSeconds) {
        if (-not (Test-Path -LiteralPath $target -ErrorAction Stop)) {
            return
        }
        Start-Sleep -Milliseconds 400
    }
    throw "Install root still exists after $TimeoutSeconds seconds: $target"
}

function Assert-UninstallState {
    param($State)
    if ($State.QueryErrors.Count -gt 0) {
        throw "Post-uninstall state query failed: $($State.QueryErrors -join '; ')"
    }
    if ($State.InstallRootExists) {
        throw "Install root remains after uninstall: $($State.InstallRoot)"
    }
    if ($null -ne $State.Service -or $State.TemporaryServices.Count -gt 0) {
        throw 'A service remains after uninstall.'
    }
    if ($State.FirewallRules.Count -gt 0) {
        throw 'Product firewall rules remain after uninstall.'
    }
    if ($State.StagingRootExists -and $State.StagingEntries -gt 0) {
        throw 'Portable helper staging entries remain after uninstall.'
    }
    if (-not $State.MachineSettingsExists) {
        throw 'Machine settings were unexpectedly removed; the uninstall contract retains them.'
    }
}

function Wait-ProductProcessesGone {
    param([int]$TimeoutSeconds)
    $watch = [System.Diagnostics.Stopwatch]::StartNew()
    while ($watch.Elapsed.TotalSeconds -lt $TimeoutSeconds) {
        $processes = @(Get-CimInstance Win32_Process -ErrorAction Stop | Where-Object {
            $_.Name -in @('chast-host.exe', 'chast-service.exe')
        })
        if ($processes.Count -eq 0) {
            return
        }
        Start-Sleep -Milliseconds 400
    }
    throw 'Product host/service processes remain after uninstall.'
}

function Write-Evidence {
    param($Report, [string]$Directory, [string]$Name)
    if ($Directory) {
        if (-not (Test-Path -LiteralPath $Directory)) {
            New-Item -ItemType Directory -Path $Directory -Force | Out-Null
        }
        $stamp = [DateTime]::UtcNow.ToString('yyyyMMdd-HHmmss')
        $path = Join-Path $Directory ("$Name-$stamp.json")
        $Report | ConvertTo-Json -Depth 12 | Set-Content -LiteralPath $path -Encoding UTF8
        Write-Host "Evidence: $path"
    }
}

function Invoke-H01Acceptance {
    param(
        [string]$InstallerPath,
        [string]$PublisherPublicKey,
        [string]$InstallRoot,
        [string]$ProgramFiles,
        [bool]$ExecuteChanges,
        [string]$EvidenceDir,
        [int]$ServiceTimeout,
        [int]$UninstallTimeout
    )
    Assert-PositiveTimeout $ServiceTimeout 'ServiceTimeoutSeconds'
    Assert-PositiveTimeout $UninstallTimeout 'UninstallTimeoutSeconds'
    if (-not (Test-Path -LiteralPath $InstallerPath -PathType Leaf)) {
        throw "Missing installer: $InstallerPath"
    }
    if ([string]::IsNullOrWhiteSpace($PublisherPublicKey)) {
        throw 'PublisherKey is required; obtain it through an independent channel.'
    }
    if ($ExecuteChanges -and -not $AllowMachineChanges) {
        $report = [ordered]@{
            Schema = 'chast-h01-admin-acceptance-v1'
            StartedUtc = [DateTime]::UtcNow.ToString('o')
            Result = 'PRE_EXECUTION_FAIL'
            Failure = 'Execution requires both -Execute and -AllowMachineChanges.'
            FinishedUtc = [DateTime]::UtcNow.ToString('o')
        }
        Write-Evidence $report $EvidenceDir 'h01-admin-acceptance'
        throw $report.Failure
    }
    $installer = Get-FileRecord $InstallerPath
    $evidence = Assert-InstallerEvidence $InstallerPath $PublisherPublicKey
    $manifestPath = "$InstallerPath.release-manifest"
    $signaturePath = "$manifestPath.sig"

    $verifyArgs = @('--verify-release', '--publisher-key', $PublisherPublicKey)
    Write-Host 'Verifying the installer and its adjacent Ed25519 sidecars...'
    $verifyOutput = @(& $InstallerPath @verifyArgs 2>&1)
    $verifyExit = $LASTEXITCODE
    if ($verifyExit -ne 0) {
        throw "Installer self-check failed with exit code ${verifyExit}: $($verifyOutput -join ' ')"
    }
    Write-Host 'Installer bytes verified by the pinned publisher key.'

    $settingsPath = Join-Path (Join-Path ([System.Environment]::GetFolderPath('CommonApplicationData')) 'chast') 'host.ini'
    $programDataRoot = Join-Path ([System.Environment]::GetFolderPath('CommonApplicationData')) 'chast'
    $state = Get-InstallState $InstallRoot $settingsPath $programDataRoot
    $report = [ordered]@{
        Schema = 'chast-h01-admin-acceptance-v1'
        StartedUtc = [DateTime]::UtcNow.ToString('o')
        Source = $evidence
        InstallerSelfCheck = [ordered]@{
            Passed = $true
            ExitCode = $verifyExit
            Output = @($verifyOutput)
        }
        Baseline = $state
        Checks = [ordered]@{
            InstallerVerified = $true
            ProgramFilesInstalled = $false
            ServiceRegistered = $false
            ServiceIdentity = $false
            WorkerIdentity = $false
            ProgramDataPortableRoot = $false
            FirewallRules = $false
            StopAndRestart = $false
            MachineSettingsRetained = $false
            UninstallCleanup = $false
            PortableHelperResidueClean = $false
        }
        Service = $null
        Workers = @()
        ProgramData = $null
        Firewall = $null
        Failure = $null
        Cleanup = $null
        EnvironmentLimits = @(
            'This script can verify installation, SCM, SYSTEM worker, ProgramData ACL, and service restart.',
            'It verifies release-record metadata and hashes but does not verify the Ed25519 signature of the release record; run chast-publish verify-record first.',
            'It cannot prove real UAC accept/deny/cancel/timeout or secure-desktop behavior without an interactive operator.',
            'Staged helper launch must be separately observed in the host UI and its evidence exported.',
            'Do not treat this script as H01 completion without the UAC and secure-desktop evidence.'
        )
    }
    if (-not $ExecuteChanges) {
        Assert-CleanState $state 'Preflight'
        $pathCheck = Get-TrustedAncestorIssue $InstallRoot $ProgramFiles
        if ($pathCheck) {
            throw "Preflight rejected $($pathCheck)"
        }
        $parent = Split-Path -Parent $InstallRoot
        if (-not (Test-Path -LiteralPath $parent -PathType Container)) {
            throw "Preflight: the parent of install root does not exist: $parent"
        }
        Write-Host 'Preflight PASS; no files, service, firewall rule, or ProgramData state was changed.'
        Write-Host "Installer: $InstallerPath"
        Write-Host "Installer SHA-256: $($installer.SHA256)"
        Write-Host "Release record build_id: $($evidence.BuildID)"
        Write-Host "Installer manifest build_id: $($evidence.ManifestBuildID)"
        Write-Host 'To run the machine-changing phase: add -Execute -AllowMachineChanges and enter the confirmation phrase.'
        $report.Result = 'PREFLIGHT_PASS'
        $report.FinishedUtc = [DateTime]::UtcNow.ToString('o')
        Write-Evidence $report $EvidenceDir 'h01-admin-preflight'
        return $report
    }
    $installAttempted = $false
    $installed = $false
    $failure = $null
    $cleanup = $null
    try {
        $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
        $principal = [Security.Principal.WindowsPrincipal]::new($identity)
        if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
            throw 'Execution requires an elevated PowerShell session.'
        }
        if ((Get-Process -Id $PID).SessionId -eq 0) {
            throw 'Execution must run from an interactive Windows session.'
        }
        if ($Confirmation -cne $script:ExpectedConfirmation) {
            throw "Confirmation phrase mismatch; expected '$script:ExpectedConfirmation'."
        }

        Assert-CleanState $state 'Pre-install'
        $parent = Split-Path -Parent $InstallRoot
        if (-not (Test-Path -LiteralPath $parent -PathType Container)) {
            throw "Install root parent does not exist: $parent"
        }
        $pathCheck = Get-TrustedAncestorIssue $InstallRoot $ProgramFiles
        if ($pathCheck) {
            throw "Pre-install rejected $pathCheck"
        }
        $installArgs = @('--machine', '--service', '--root', $InstallRoot,
                         '--app-id', $script:ExpectedAppId, '--quiet')
        # The plain install path performs its own built-in release verification.
        # Do not pass --verify-release here: that mode exits before installing.
        Write-Host "Installing into $InstallRoot..."
        $installAttempted = $true
        $installOutput = @(& $InstallerPath @installArgs 2>&1)
        $installExit = $LASTEXITCODE
        if ($installExit -ne 0) {
            throw "Machine install failed with exit code ${installExit}: $($installOutput -join ' ')"
        }
        $installed = $true
        $service = Wait-ServiceRunning $ServiceTimeout
        $state = Get-InstallState $InstallRoot $settingsPath $programDataRoot
        $serviceReport = Assert-ProductService $state
        $worker = Assert-SystemWorker (Join-Path $InstallRoot 'chast-service.exe')
        $firewall = Assert-FirewallRules $InstallRoot
        $programDataIssue = Get-ProgramDataIssue $programDataRoot
        if ($programDataIssue) {
            throw "ProgramData check failed: $programDataIssue"
        }
        if (-not $state.MachineSettingsExists) {
            throw "Machine settings are missing: $($state.MachineSettings)"
        }
        $report.Service = $serviceReport
        $report.Workers = @($worker)
        $report.ProgramData = [ordered]@{
            Path = $state.MachineSettings
            SettingsExists = [bool]$state.MachineSettingsExists
            Trusted = [bool](-not $programDataIssue)
        }
        $report.Firewall = $firewall
        $report.Checks.ProgramFilesInstalled = $true
        $report.Checks.ServiceRegistered = $true
        $report.Checks.ServiceIdentity = $true
        $report.Checks.WorkerIdentity = $true
        $report.Checks.ProgramDataPortableRoot = $true
        $report.Checks.FirewallRules = $true

        Stop-Service -Name $script:ExpectedServiceName -ErrorAction Stop
        $null = Wait-ServiceStopped $ServiceTimeout
        $null = Wait-ProductProcessesGone $ServiceTimeout
        Start-Service -Name $script:ExpectedServiceName -ErrorAction Stop
        $null = Wait-ServiceRunning $ServiceTimeout
        $workerAfter = Assert-SystemWorker (Join-Path $InstallRoot 'chast-service.exe')
        if ($workerAfter.ProcessId -eq $worker.ProcessId) {
            throw 'The worker PID did not change after service restart.'
        }
        $report.Checks.StopAndRestart = $true
        $report.Workers = @($worker, $workerAfter)
    }
    catch {
        $failure = $_.Exception.Message
    }
    finally {
        if ($installAttempted) {
            try {
                $uninstaller = Join-Path $InstallRoot 'chast-setup.exe'
                if (-not (Test-Path -LiteralPath $uninstaller -PathType Leaf)) {
                    throw "Installed uninstaller is missing: $uninstaller"
                }
                $inside = [System.IO.Path]::GetFullPath($uninstaller).StartsWith(
                    [System.IO.Path]::GetFullPath($InstallRoot) + [System.IO.Path]::DirectorySeparatorChar,
                    [System.StringComparison]::OrdinalIgnoreCase)
                if (-not $inside) {
                    throw 'Refusing to run an uninstaller outside the install root.'
                }
                Write-Host 'Uninstalling the machine install and verifying cleanup...'
                $uninstallOutput = @(& $uninstaller --uninstall --machine --root $InstallRoot --quiet 2>&1)
                if ($LASTEXITCODE -ne 0) {
                    throw "Uninstall failed with exit code ${LASTEXITCODE}: $($uninstallOutput -join ' ')"
                }
                $null = Wait-ServiceAbsent $UninstallTimeout
                $null = Wait-ProductProcessesGone $UninstallTimeout
                $null = Wait-InstallRootAbsent $InstallRoot $UninstallTimeout
                $final = Get-InstallState $InstallRoot $settingsPath $programDataRoot
                Assert-UninstallState $final
                $report.Checks.MachineSettingsRetained = $true
                $report.Checks.UninstallCleanup = $true
                $report.Checks.PortableHelperResidueClean = $true
                $report.Cleanup = [ordered]@{ Passed = $true; FinalState = $final }
            }
            catch {
                $cleanup = $_.Exception.Message
                $finalState = $null
                $stateQueryError = $null
                try {
                    $finalState = Get-InstallState $InstallRoot $settingsPath $programDataRoot
                }
                catch {
                    $stateQueryError = $_.Exception.Message
                }
                $report.Cleanup = [ordered]@{
                    Passed = $false
                    Error = $cleanup
                    FinalState = $finalState
                    StateQueryError = $stateQueryError
                }
            }
        }
    }
    $report.Failure = $failure
    $report.FinishedUtc = [DateTime]::UtcNow.ToString('o')
    $report.Result = if ($null -eq $failure -and $null -eq $cleanup) { 'PASS' } else {
        if ($installAttempted) { 'EXECUTION_FAIL' } else { 'PRE_EXECUTION_FAIL' }
    }
    Write-Evidence $report $EvidenceDir 'h01-admin-acceptance'
    if ($null -ne $failure) {
        Write-Error "H01 acceptance failed: $failure"
    }
    if ($null -ne $cleanup) {
        Write-Error "H01 cleanup failed: $cleanup"
    }
    return $report
}

$repoRoot = Split-Path -Parent $PSScriptRoot
$resolvedInstaller = if ($Installer) { Resolve-FullPath $Installer $repoRoot } else {
    Get-ChildItem -LiteralPath (Join-Path $repoRoot 'dist') -Filter 'chast-*-setup.exe' -File -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1 | ForEach-Object { $_.FullName }
}
if (-not $resolvedInstaller) {
    throw 'No installer supplied and no dist/chast-*-setup.exe was found.'
}
if ([string]::IsNullOrWhiteSpace($PublisherKey)) {
    throw 'PublisherKey is required; do not accept a key from the installer download directory.'
}
$programFiles = [System.Environment]::GetFolderPath('ProgramFiles')
$resolvedRoot = if ($Root) { Resolve-FullPath $Root $repoRoot } else {
    Join-Path $programFiles 'chast'
}
$resolvedEvidence = if ($EvidenceDirectory) { Resolve-FullPath $EvidenceDirectory $repoRoot } else { '' }

$result = Invoke-H01Acceptance $resolvedInstaller $PublisherKey $resolvedRoot $programFiles `
    ([bool]$Execute) $resolvedEvidence $ServiceTimeoutSeconds $UninstallTimeoutSeconds
$acceptedResults = if ($Execute) { @('PASS') } else { @('PREFLIGHT_PASS') }
if ($result.Result -notin $acceptedResults -or $result.Failure -or
    ($Execute -and -not $result.Cleanup.Passed)) {
    exit 1
}
