# Exercise the acceptance wait against recorded/synthetic window states only.
# This test does not create windows, change focus, or inject input.
$ErrorActionPreference = 'Stop'
$source = Join-Path $PSScriptRoot 'native-flutter-header-input.ps1'
$parseErrors = $null
$tokens = $null
$ast = [Management.Automation.Language.Parser]::ParseFile($source, [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count) { throw ($parseErrors | Out-String) }
$function = $ast.Find({ param($node)
    $node -is [Management.Automation.Language.FunctionDefinitionAst] -and
    $node.Name -eq 'Wait-HeaderInputFocus'
}, $false)
if ($null -eq $function) { throw 'Focus wait function not found.' }
. ([scriptblock]::Create($function.Extent.Text))

$TabHost = [IntPtr]100
$expected = [IntPtr]101
$ProcessId = 42
function New-State([long]$Foreground, [long]$Focus = 101, [long]$Parent = 100,
                   [uint32]$Owner = 42, [string]$Style = '5001000B') {
    @{
        foreground = @{ Window = $Foreground; Parent = $Parent; Root = 100
            ProcessId = $Owner; ThreadId = 7; Style = $Style; Exists = $true }
        expected = @{ Window = 101; Root = 100 }
        host = @{ Window = 100; ThreadId = 7 }
        actual_focus = $Focus
    }
}
function Get-HeaderFocusSnapshot([IntPtr]$Expected) {
    $state = $script:states[[Math]::Min($script:reads, $script:states.Count - 1)]
    ++$script:reads
    return $state
}
function Test-Wait([string]$Name, [object[]]$Sequence, [bool]$AfterUia,
                   [bool]$ShouldPass, [int]$MinimumReads = 1, [int]$MaximumReads = 100) {
    $script:states = $Sequence
    $script:reads = 0
    $evidence = [ordered]@{ focus_settling = @() }
    $errorMessage = $null
    try { Wait-HeaderInputFocus $expected -AfterUiaSetFocus:$AfterUia }
    catch { $errorMessage = $_.Exception.Message }
    if (($null -eq $errorMessage) -ne $ShouldPass -or
        $script:reads -lt $MinimumReads -or $script:reads -gt $MaximumReads) {
        throw "$Name failed: reads=$script:reads error=$errorMessage"
    }
    if (-not $ShouldPass -and -not $evidence.Contains('focus_failure')) {
        throw "$Name did not retain failure evidence."
    }
    Write-Output "PASS: $Name"
}

Test-Wait 'settled host needs two samples after UIA' @((New-State 100)) $true $true 2 2
Test-Wait 'requested child settles to host and exact focus' @((New-State 101 102), (New-State 100)) $true $true 3 3
Test-Wait 'delayed child transition resets stable samples' @((New-State 100), (New-State 101 102), (New-State 100)) $true $true 4 4
Test-Wait 'another process fails immediately' @((New-State 999 101 0 99), (New-State 100)) $true $false 1 1
Test-Wait 'sibling window fails immediately' @((New-State 102), (New-State 100)) $true $false 1 1
Test-Wait 'requested HWND with wrong parent fails' @((New-State 101 101 999)) $true $false 1 1
Test-Wait 'requested HWND without child style fails' @((New-State 101 101 100 42 '1001000B')) $true $false 1 1
Test-Wait 'child without UIA allowance fails immediately' @((New-State 101), (New-State 100)) $false $false 1 1
Test-Wait 'child that never settles times out' @((New-State 101)) $true $false 2
Test-Wait 'wrong focus that never settles times out' @((New-State 100 102)) $true $false 2
Test-Wait 'ordinary input retains strict check' @((New-State 100)) $false $true 1 1
