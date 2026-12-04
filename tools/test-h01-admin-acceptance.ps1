[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$scriptPath = Join-Path $PSScriptRoot 'h01-admin-acceptance.ps1'
$tokens = $null
$errors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($scriptPath, [ref]$tokens, [ref]$errors)
if ($errors.Count -ne 0) {
    throw "PowerShell parse failed: $($errors[0].Message)"
}
$defined = @($ast.FindAll({
    param($node)
    $node -is [System.Management.Automation.Language.FunctionDefinitionAst]
}, $true) | ForEach-Object { $_.Name })
foreach ($required in @(
    'Resolve-FullPath', 'Get-FileRecord', 'Read-JsonFile', 'Read-ManifestInfo',
    'Assert-InstallerEvidence', 'Get-InstallState', 'Assert-CleanState',
    'Assert-ProductService', 'Assert-SystemWorker', 'Assert-FirewallRules',
    'Wait-ServiceRunning', 'Wait-ServiceAbsent', 'Wait-ServiceStopped',
    'Wait-InstallRootAbsent', 'Assert-UninstallState',
    'Get-TrustedPathIssue', 'Get-TrustedAncestorIssue', 'Invoke-H01Acceptance'
)) {
    if ($required -notin $defined) {
        throw "Missing required function: $required"
    }
}

$testRoot = Join-Path ([System.IO.Path]::GetTempPath()) ("chast-h01-test-" + [Guid]::NewGuid().ToString('N'))
try {
    New-Item -ItemType Directory -Path $testRoot -Force | Out-Null
    $release = Join-Path $testRoot 'chast-0.1.0-release.json'
    [ordered]@{
        schema = 'chast-release-record-v1'
        version = '0.1.0'
        build_id = 'host-build-123'
        publisher_key_id = '0123456789abcdef'
        publisher_public_key = 'A' + ('b' * 42)
        artifacts = @(
            [ordered]@{
                name = 'chast-0.1.0-setup.exe'
                size = 4
                sha256 = ('a' * 64)
                manifest = 'chast-0.1.0-setup.exe.release-manifest'
                signature = 'chast-0.1.0-setup.exe.release-manifest.sig'
            }
        )
    } | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $release -Encoding UTF8
    "$release.sig" | ForEach-Object {
        'not-a-real-signature' | Set-Content -LiteralPath $_ -Encoding UTF8
    }
    $manifest = Join-Path $testRoot 'chast-0.1.0-setup.exe.release-manifest'
    @(
        'chast-release-manifest-v1',
        'key_id=0123456789abcdef',
        'name=chast-0.1.0-setup.exe',
        'version=0.1.0',
        'size=4',
        ('sha256=' + ('a' * 64)),
        'build_id=installer-build-456'
    ) -join "`n" | Set-Content -LiteralPath $manifest -Encoding UTF8 -NoNewline
    $signature = Join-Path $testRoot 'chast-0.1.0-setup.exe.release-manifest.sig'
    'not-a-real-signature' | Set-Content -LiteralPath $signature -Encoding UTF8
    $installer = Join-Path $testRoot 'chast-0.1.0-setup.exe'
    [System.IO.File]::WriteAllBytes($installer, [byte[]](1, 2, 3, 4))

    $ast = [System.Management.Automation.Language.Parser]::ParseFile($scriptPath, [ref]$tokens, [ref]$errors)
    $functions = @($ast.FindAll({
        param($node)
        $node -is [System.Management.Automation.Language.FunctionDefinitionAst]
    }, $true))
    $sandbox = [scriptblock]::Create(($functions | ForEach-Object { $_.Extent.Text }) -join "`n")
    . $sandbox

    $hash = (Get-FileHash -LiteralPath $installer -Algorithm SHA256).Hash.ToLowerInvariant()
    (Get-Content -LiteralPath $release -Raw) -replace ('a' * 64), $hash |
        Set-Content -LiteralPath $release -Encoding UTF8
    (Get-Content -LiteralPath $manifest -Raw) -replace ('a' * 64), $hash |
        Set-Content -LiteralPath $manifest -Encoding UTF8 -NoNewline
    $validRelease = Get-Content -LiteralPath $release -Raw
    $publicKey = 'A' + ('b' * 42)
    $evidence = Assert-InstallerEvidence $installer $publicKey
    if ($evidence.BuildID -ne 'host-build-123' -or
        $evidence.ManifestBuildID -ne 'installer-build-456') {
        throw 'Release build identity fields were not kept distinct.'
    }
    if ($evidence.Installer.SHA256 -ne $hash) {
        throw 'Installer hash was not captured.'
    }

    $releaseObject = Get-Content -LiteralPath $release -Raw | ConvertFrom-Json
    $releaseObject.artifacts[0].sha256 = ('0' * 64)
    $releaseObject | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $release -Encoding UTF8
    $rejected = $false
    try {
        $null = Assert-InstallerEvidence $installer $publicKey
    }
    catch {
        $rejected = $_.Exception.Message -match 'SHA-256|size'
    }
    if (-not $rejected) {
        throw 'A release record with a mismatched installer hash was not rejected.'
    }

    $recordLines = @(
        'chast-release-manifest-v1',
        'key_id=0123456789abcdef',
        'name=chast-0.1.0-setup.exe',
        'version=0.1.0',
        'size=4',
        ('sha256=' + $hash),
        'build_id=installer-build-456'
    ) -join "`n"
    $recordLines | Set-Content -LiteralPath $manifest -Encoding UTF8 -NoNewline
    $parsed = Read-ManifestInfo $manifest
    if ($parsed['build_id'] -ne 'installer-build-456' -or $parsed['key_id'] -ne '0123456789abcdef') {
        throw 'The real manifest format was not parsed correctly.'
    }

    $malformed = 'schema=chast-release-manifest-v1' + "`n" +
        'key_id=0123456789abcdef' + "`n"
    $malformed | Set-Content -LiteralPath $manifest -Encoding UTF8 -NoNewline
    $rejected = $false
    try {
        $null = Read-ManifestInfo $manifest
    }
    catch {
        $rejected = $_.Exception.Message -match 'does not start with'
    }
    if (-not $rejected) {
        throw 'A manifest without the required magic first line was not rejected.'
    }

    $recordLines | Set-Content -LiteralPath $manifest -Encoding UTF8 -NoNewline
    $validRelease | Set-Content -LiteralPath $release -Encoding UTF8
    $trustedRoot = Join-Path $testRoot 'Program Files'
    $safeRoot = Join-Path $trustedRoot 'chast'
    New-Item -ItemType Directory -Path $safeRoot -Force | Out-Null
    $outside = Join-Path $testRoot 'outside-chast'
    if (-not (Get-TrustedAncestorIssue $outside $trustedRoot)) {
        throw 'An install root outside Program Files was accepted.'
    }
    $safeChain = @($trustedRoot, $safeRoot)
    foreach ($directory in $safeChain) {
        if (-not (Test-Path -LiteralPath $directory -PathType Container)) {
            throw "The test ancestor chain is not a directory: $directory"
        }
    }
    $link = Join-Path $trustedRoot 'linked'
    $created = New-Item -ItemType Junction -Path $link -Target $testRoot -ErrorAction SilentlyContinue
    if ($created) {
        $throughLink = Join-Path $link 'outside-chast'
        if (-not (Get-TrustedAncestorIssue $throughLink $trustedRoot)) {
            throw 'A path crossing a directory reparse point was accepted.'
        }
        [System.IO.Directory]::Delete($link, $false)
    }

    $guardEvidence = Join-Path $testRoot 'guard-evidence'
    $global:AllowMachineChanges = $null
    $global:Confirmation = 'WRONG CONFIRMATION'
    try {
        $null = Invoke-H01Acceptance $installer $publicKey $safeRoot $trustedRoot `
            $true $guardEvidence 5 5
        throw 'Execution without -AllowMachineChanges was not rejected.'
    }
    catch {
        if ($_.Exception.Message -ne
            'Execution requires both -Execute and -AllowMachineChanges.') {
            throw
        }
        $guardFiles = @(Get-ChildItem -LiteralPath $guardEvidence -Filter '*.json' -ErrorAction Stop)
        if ($guardFiles.Count -ne 1) {
            throw "The pre-execution rejection did not write exactly one evidence file; found $($guardFiles.Count)."
        }
        $guardReport = Get-Content -LiteralPath $guardFiles[0].FullName -Raw | ConvertFrom-Json
        if ($guardReport.Result -ne 'PRE_EXECUTION_FAIL' -or
            $guardReport.Failure -ne 'Execution requires both -Execute and -AllowMachineChanges.') {
            throw 'The pre-execution rejection evidence has the wrong result classification.'
        }
    }
    $remainingState = @{
        QueryErrors = @()
        InstallRoot = $safeRoot
        InstallRootExists = $true
        Service = $null
        TemporaryServices = @()
        FirewallRules = @()
        StagingRootExists = $false
        StagingEntries = 0
        MachineSettingsExists = $true
    }
    $rejected = $false
    try {
        Assert-UninstallState $remainingState
    }
    catch {
        $rejected = $_.Exception.Message -match 'Install root remains after uninstall'
    }
    if (-not $rejected) {
        throw 'A remaining install directory was accepted as successful cleanup.'
    }
    $remainingState.InstallRootExists = $false
    Assert-UninstallState $remainingState

    & {
        $script:rootPolls = 0
        function Test-Path {
            param($LiteralPath, $ErrorAction)
            $script:rootPolls++
            return $script:rootPolls -lt 2
        }
        Wait-InstallRootAbsent $safeRoot 2
        if ($script:rootPolls -ne 2) {
            throw 'Delayed directory removal was not awaited.'
        }
    }
    & {
        function Test-Path {
            param($LiteralPath, $ErrorAction)
            return $true
        }
        $rejected = $false
        try {
            Wait-InstallRootAbsent $safeRoot 1
        }
        catch {
            $rejected = $_.Exception.Message -match 'Install root still exists after'
        }
        if (-not $rejected) {
            throw 'Directory removal timeout was accepted as successful cleanup.'
        }
    }
    Write-Host 'H01 acceptance helper tests PASS.'
}
finally {
    $link = Join-Path $testRoot 'Program Files\linked'
    if (Test-Path -LiteralPath $link) {
        [System.IO.Directory]::Delete($link, $false)
    }
    if (Test-Path -LiteralPath $testRoot) {
        $resolvedTestRoot = [System.IO.Path]::GetFullPath($testRoot)
        $resolvedTempRoot = [System.IO.Path]::GetFullPath([System.IO.Path]::GetTempPath()).TrimEnd('\', '/')
        if (-not $resolvedTestRoot.StartsWith($resolvedTempRoot + [System.IO.Path]::DirectorySeparatorChar,
                                             [StringComparison]::OrdinalIgnoreCase)) {
            throw 'Refusing test cleanup outside the temporary directory.'
        }
        Remove-Item -LiteralPath $resolvedTestRoot -Recurse -Force
    }
}
