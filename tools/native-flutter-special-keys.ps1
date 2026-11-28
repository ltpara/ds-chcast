# Selected Flutter session only; parent fixture uses a loopback dry-run host.
# Click toolbar menu items, never inject their OS shortcut into this computer.
param(
    [Parameter(Mandatory = $true)][IntPtr]$SessionWindow,
    [Parameter(Mandatory = $true)][IntPtr]$ViewWindow,
    [Parameter(Mandatory = $true)][int]$Width,
    [Parameter(Mandatory = $true)][string]$ArtifactDirectory,
    [Parameter(Mandatory = $true)][string]$TracePath
)

$ErrorActionPreference = 'Stop'
$chordEvidence = [ordered]@{
    scope = 'Real Flutter toolbar chords; loopback host dry-run, no remote OS input'
    passed = $false
    steps = @()
}
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class NativeSpecialKeysProbe {
    [DllImport("user32.dll")] public static extern uint GetDpiForWindow(IntPtr window);
}
'@

$cases = @(
    @{ Name = 'win'; Index = 0; Expected = @('227:down:8', '227:up:0') },
    @{ Name = 'alt_tab'; Index = 1; Expected = @('226:down:4', '43:down:4', '43:up:4', '226:up:0') },
    @{ Name = 'alt_f4'; Index = 2; Expected = @('226:down:4', '61:down:4', '61:up:4', '226:up:0') },
    @{ Name = 'task_manager'; Index = 3; Expected = @('224:down:1', '225:down:3', '41:down:3', '41:up:3', '225:up:1', '224:up:0') }
)
try {
    foreach ($case in $cases) {
        if ([NativeFlutterInputUi]::GetForegroundWindow() -ne $SessionWindow) {
            throw 'Special-key fixture lost the isolated viewer foreground.'
        }
        Show-Toolbar $SessionWindow $ViewWindow $Width $ArtifactDirectory
        $control = Wait-ToolbarRemoteControlState $ViewWindow $true
        $rect = New-Object NativeFlutterInputUi+Rect
        if (-not [NativeFlutterInputUi]::GetWindowRect($ViewWindow, [ref]$rect)) {
            throw 'Cannot locate the selected render view.'
        }
        $scale = [NativeSpecialKeysProbe]::GetDpiForWindow($ViewWindow) / 96.0
        # Five 32-DIP controls from the located input toggle to special keys.
        $x = $rect.Left + $control.ClientX + [int][Math]::Round(160 * $scale)
        $y = $rect.Top + $control.ClientY
        Send-PhysicalClick $x $y
        Start-Sleep -Milliseconds 250
        Capture-Window $SessionWindow (Join-Path $ArtifactDirectory "flutter-special-$($case.Name)-menu.png")
        $start = @(Read-TraceEvents $TracePath).Count
        $step = [ordered]@{ name = $case.Name; trace_start = $start; expected = $case.Expected; passed = $false }
        $chordEvidence.steps += $step
        # Menu starts below the 32-DIP button, has 8-DIP padding and 44-DIP rows.
        $menuX = $x + [int][Math]::Round(40 * $scale)
        $menuY = $y + [int][Math]::Round((16 + 8 + 22 + 44 * $case.Index) * $scale)
        Send-PhysicalClick $menuX $menuY
        $null = Wait-Trace { param($items)
            @($items | Select-Object -Skip $start | Where-Object { $_.kind -eq 'key' }).Count -ge $case.Expected.Count
        } 8 "toolbar $($case.Name) key sequence"
        Start-Sleep -Milliseconds 200
        $events = @((Read-TraceEvents $TracePath) | Select-Object -Skip $start)
        $step.trace_end = $start + $events.Count
        $step.actual = @($events | Where-Object { $_.kind -eq 'key' } | ForEach-Object {
            # Caps/Num/Scroll lock bits are unrelated to a synthetic chord.
            "$($_.hid_usage):$($_.action):$([int]$_.modifiers -band 255)"
        })
        if (($step.actual -join '|') -cne ($case.Expected -join '|')) {
            throw "Toolbar $($case.Name) emitted an incorrect or duplicate chord."
        }
        if (@($events | Where-Object { $_.kind -eq 'legacy_key' }).Count -ne 0) {
            throw 'Special-key menu emitted unexpected Legacy keys.'
        }
        if ([NativeFlutterInputUi]::GetForegroundWindow() -ne $SessionWindow) {
            throw 'A remote toolbar chord affected local OS foreground.'
        }
        $step.passed = $true
        Capture-Window $SessionWindow (Join-Path $ArtifactDirectory "flutter-special-$($case.Name)-done.png")
    }
    $chordEvidence.passed = $true
    Write-Output 'Verified Win, Alt+Tab, Alt+F4 and Ctrl+Shift+Esc toolbar chords against the dry-run host trace.'
} catch {
    $chordEvidence.error = $_.Exception.Message
    $chordEvidence.stack = $_.ScriptStackTrace
    throw
} finally {
    $chordEvidence | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $ArtifactDirectory 'flutter-special-keys.json') -Encoding UTF8
}
