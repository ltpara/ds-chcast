# Fault injection is confined to a newly launched native fixture process.
# Dumps, when tested, are local and stored under a protected per-run ACL.
[CmdletBinding()]
param([string]$BuildDirectory = 'build')

$ErrorActionPreference = 'Stop'
$repoRoot = [IO.Path]::GetFullPath((Split-Path -Parent $PSScriptRoot))
if (-not [IO.Path]::IsPathRooted($BuildDirectory)) { $BuildDirectory = Join-Path $repoRoot $BuildDirectory }
$buildRoot = (Resolve-Path -LiteralPath $BuildDirectory).Path
$runRoot = Join-Path $repoRoot ('build\process-diagnostics-' + (Get-Date -Format 'yyyyMMdd-HHmmss') + '-' + [Guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Path $runRoot | Out-Null
$oldFixture = [Environment]::GetEnvironmentVariable('CHAST_TEST_CRASH_FIXTURE', 'Process')
$oldArtifacts = [Environment]::GetEnvironmentVariable('CHAST_TEST_DIAGNOSTIC_ARTIFACTS', 'Process')
Push-Location $repoRoot
try {
    & cmake --build $buildRoot --config Release --target chast-crash-fixture --parallel 4 *> (Join-Path $runRoot 'build.log')
    if ($LASTEXITCODE -ne 0) { throw "Crash fixture build failed; see $runRoot\build.log" }
    $env:CHAST_TEST_CRASH_FIXTURE = Join-Path $buildRoot 'Release\chast-crash-fixture.exe'
    $env:CHAST_TEST_DIAGNOSTIC_ARTIFACTS = $runRoot
    Set-Location (Join-Path $repoRoot 'server')
    & go test ./internal/processdiag -v -count=1 -timeout 3m *> (Join-Path $runRoot 'tests.log')
    $testExit = $LASTEXITCODE
    Get-Content -LiteralPath (Join-Path $runRoot 'tests.log')
    if ($testExit -ne 0) { throw "Process diagnostics tests failed; see $runRoot" }
    Write-Output "Process diagnostics fault injection passed. Artifacts: $runRoot"
} finally {
    [Environment]::SetEnvironmentVariable('CHAST_TEST_CRASH_FIXTURE', $oldFixture, 'Process')
    [Environment]::SetEnvironmentVariable('CHAST_TEST_DIAGNOSTIC_ARTIFACTS', $oldArtifacts, 'Process')
    Pop-Location
}
