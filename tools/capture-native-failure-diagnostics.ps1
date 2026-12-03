[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [datetime]$StartTime,

    [Parameter(Mandatory = $true)]
    [datetime]$EndTime,

    [Parameter(Mandatory = $true)]
    [string]$ProcessName,

    [Parameter(Mandatory = $true)]
    [string]$OutputPath
)

$ErrorActionPreference = 'Stop'

if ($EndTime -lt $StartTime) {
    throw 'EndTime must not precede StartTime.'
}
if ([string]::IsNullOrWhiteSpace($ProcessName) -or
    [IO.Path]::GetFileName($ProcessName) -ne $ProcessName) {
    throw 'ProcessName must be a file name without a directory.'
}

$queryStart = $StartTime.AddMinutes(-1)
$queryEnd = $EndTime.AddMinutes(1)
$eventQuery = 'ok'
$events = @()
$processPattern = '(?<![\w.-])' + [regex]::Escape($ProcessName) + '(?![\w.-])'

try {
    $events = @(
        Get-WinEvent -FilterHashtable @{
            LogName = 'Application'
            StartTime = $queryStart
            EndTime = $queryEnd
            Id = @(1000, 1001, 1002)
            ProviderName = @('Application Error', 'Windows Error Reporting', 'Application Hang')
        } -ErrorAction Stop |
            Where-Object { $_.Message -match $processPattern } |
            ForEach-Object {
                [ordered]@{
                    time = $_.TimeCreated.ToUniversalTime().ToString('o')
                    provider = $_.ProviderName
                    id = $_.Id
                    level = $_.LevelDisplayName
                    message = $_.Message
                }
            }
    )
    if ($events.Count -eq 0) {
        $eventQuery = 'no_matching_application_events'
    }
} catch {
    if ($_.FullyQualifiedErrorId -like 'NoMatchingEventsFound,*') {
        $eventQuery = 'no_matching_application_events'
    } else {
        $eventQuery = 'failed: ' + $_.Exception.Message
    }
}

$werArtifacts = @()
$artifactScanErrors = @()
$dumpPattern = '^' + [regex]::Escape($ProcessName) + '(?:\.\d+)?\.dmp$'
$reportPattern = '^(?:AppCrash|AppHang|BEX64|BEX)_' +
    [regex]::Escape([IO.Path]::GetFileNameWithoutExtension($ProcessName)) + '(?:\.exe)?_'
$roots = @(
    [pscustomobject]@{
        Path = Join-Path $env:LOCALAPPDATA 'CrashDumps'
        Kind = 'dump_directory'
    },
    [pscustomobject]@{
        Path = Join-Path $env:ProgramData 'Microsoft\Windows\WER\ReportArchive'
        Kind = 'wer_archive'
    },
    [pscustomobject]@{
        Path = Join-Path $env:ProgramData 'Microsoft\Windows\WER\ReportQueue'
        Kind = 'wer_queue'
    },
    [pscustomobject]@{
        Path = Join-Path $env:LOCALAPPDATA 'Microsoft\Windows\WER\ReportArchive'
        Kind = 'wer_user_archive'
    },
    [pscustomobject]@{
        Path = Join-Path $env:LOCALAPPDATA 'Microsoft\Windows\WER\ReportQueue'
        Kind = 'wer_user_queue'
    }
)

foreach ($root in $roots) {
    try {
        if (-not (Test-Path -LiteralPath $root.Path)) {
            continue
        }
        if ($root.Kind -eq 'dump_directory') {
            $items = @(
                Get-ChildItem -LiteralPath $root.Path -File -ErrorAction Stop |
                    Where-Object {
                        $_.Name -match $dumpPattern -and
                        $_.LastWriteTime -ge $queryStart -and
                        $_.LastWriteTime -le $queryEnd
                    }
            )
        } else {
            $items = @(
                Get-ChildItem -LiteralPath $root.Path -Directory -ErrorAction Stop |
                    Where-Object {
                        $_.Name -match $reportPattern -and
                        $_.LastWriteTime -ge $queryStart -and
                        $_.LastWriteTime -le $queryEnd
                    }
            )
        }
        foreach ($item in $items) {
            $werArtifacts += [ordered]@{
                kind = $root.Kind
                name = $item.Name
                lastWriteTime = $item.LastWriteTime.ToUniversalTime().ToString('o')
                sizeBytes = if ($item.PSIsContainer) { $null } else { $item.Length }
            }
        }
    } catch {
        $artifactScanErrors += $root.Path + ': ' + $_.Exception.Message
    }
}

$output = [ordered]@{
    processName = $ProcessName
    acceptanceStart = $StartTime.ToUniversalTime().ToString('o')
    acceptanceEnd = $EndTime.ToUniversalTime().ToString('o')
    queryStart = $queryStart.ToUniversalTime().ToString('o')
    queryEnd = $queryEnd.ToUniversalTime().ToString('o')
    eventQuery = $eventQuery
    applicationEvents = $events
    werArtifacts = $werArtifacts
    artifactScanErrors = $artifactScanErrors
    dumpContentsCopied = $false
}

$parent = Split-Path -Parent $OutputPath
if (-not [string]::IsNullOrWhiteSpace($parent) -and -not (Test-Path -LiteralPath $parent)) {
    New-Item -ItemType Directory -Path $parent -Force | Out-Null
}
$output | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $OutputPath -Encoding UTF8
Write-Output "Failure diagnostics metadata saved: $OutputPath"
