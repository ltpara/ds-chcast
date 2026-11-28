# Runs after the header fixture, with control enabled on the selected session.
# Enter synthetic draft text through Windows; leave the user's clipboard intact.
param(
    [Parameter(Mandatory = $true)][IntPtr]$SessionWindow,
    [Parameter(Mandatory = $true)][IntPtr]$ViewWindow,
    [Parameter(Mandatory = $true)][int]$Width,
    [Parameter(Mandatory = $true)][string]$ArtifactDirectory,
    [Parameter(Mandatory = $true)][string]$TracePath
)

$ErrorActionPreference = 'Stop'
$textEvidence = [ordered]@{
    scope = 'Real Flutter send-text dialog, synthetic Unicode draft, host dry-run; system clipboard untouched'
    passed = $false
}
$evidencePath = Join-Path $ArtifactDirectory 'flutter-send-text.json'
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class NativeSendTextProbe {
    [DllImport("user32.dll")] public static extern uint GetDpiForWindow(IntPtr window);
}
'@

function Tap-SendTextKey([int]$VirtualKey, [int]$ScanCode) {
    try { [NativeFlutterInputUi]::Key($VirtualKey, $ScanCode, 0) }
    finally { [NativeFlutterInputUi]::Key($VirtualKey, $ScanCode, 2) }
}

function Open-SendTextDraft([string]$Name) {
    if ([NativeFlutterInputUi]::GetForegroundWindow() -ne $SessionWindow) {
        throw 'Send-text fixture lost the isolated session foreground.'
    }
    Show-Toolbar $SessionWindow $ViewWindow $Width $ArtifactDirectory
    $control = Wait-ToolbarRemoteControlState $ViewWindow $true
    $rect = New-Object NativeFlutterInputUi+Rect
    if (-not [NativeFlutterInputUi]::GetWindowRect($ViewWindow, [ref]$rect)) {
        throw 'Could not locate the selected render view.'
    }
    # The current toolbar has seven 32-DIP controls from input toggle to text.
    # Its input toggle is located by UIA/rendered pixels in the parent fixture.
    $scale = [NativeSendTextProbe]::GetDpiForWindow($ViewWindow) / 96.0
    $x = $rect.Left + $control.ClientX + [int][Math]::Round(224 * $scale)
    $y = $rect.Top + $control.ClientY
    Send-PhysicalClick $x $y
    Start-Sleep -Milliseconds 300
    Capture-Window $SessionWindow (Join-Path $ArtifactDirectory "flutter-send-text-$Name-open.png")
}

function Enter-SendTextDraft([string]$Text) {
    foreach ($unit in $Text.ToCharArray()) {
        if ($unit -eq [char]10) { Tap-SendTextKey 0x0d 0x1c; continue }
        try { [NativeFlutterInputUi]::Key(0, [int]$unit, 4) }
        finally { [NativeFlutterInputUi]::Key(0, [int]$unit, 6) }
    }
    Start-Sleep -Milliseconds 200
}

function Assert-NoDraftInput([int]$Start, [string]$Stage) {
    $events = @((Read-TraceEvents $TracePath) | Select-Object -Skip $Start)
    $keys = @($events | Where-Object {
        $_.kind -eq 'key' -or $_.kind -eq 'legacy_key' -or
        ($_.kind -eq 'injected' -and $_.input_type -eq 1)
    })
    if ($keys.Count -ne 0) { throw "Draft $Stage leaked keyboard input before confirmation." }
    return $events.Count
}

try {
    $draft = '  ' + [string][char]0x4f60 + [char]0x597d + [char]0xd83d + [char]0xde42 + "`nZ  "
    $textEvidence.stage = 'cancel draft'
    Open-SendTextDraft 'cancel'
    $start = @(Read-TraceEvents $TracePath).Count
    $textEvidence.cancel_trace_start = $start
    Enter-SendTextDraft $draft
    Capture-Window $SessionWindow (Join-Path $ArtifactDirectory 'flutter-send-text-cancel-preview.png')
    $textEvidence.preview_event_count = Assert-NoDraftInput $start 'preview'
    Tap-SendTextKey 0x1b 0x01
    Start-Sleep -Milliseconds 300
    $textEvidence.cancel_event_count = Assert-NoDraftInput $start 'cancellation'
    $textEvidence.cancel_trace_end = $start + $textEvidence.cancel_event_count
    $textEvidence.cancel_verified = $true

    $textEvidence.stage = 'confirm draft'
    Open-SendTextDraft 'confirm'
    $start = @(Read-TraceEvents $TracePath).Count
    $textEvidence.confirm_trace_start = $start
    Enter-SendTextDraft $draft
    $textEvidence.confirm_preview_event_count = Assert-NoDraftInput $start 'preview'
    # Text field -> explicit clipboard button -> Cancel -> Send.
    for ($i = 0; $i -lt 3; ++$i) {
        Tap-SendTextKey 0x09 0x0f
        Start-Sleep -Milliseconds 60
    }
    Capture-Window $SessionWindow (Join-Path $ArtifactDirectory 'flutter-send-text-before-confirm.png')
    $textEvidence.confirm_preview_trace_end = $start + (Assert-NoDraftInput $start 'confirmation focus navigation')
    Tap-SendTextKey 0x0d 0x1c
    $null = Wait-Trace { param($items)
        @($items | Select-Object -Skip $start | Where-Object {
            $_.kind -eq 'injected' -and $_.input_type -eq 1
        }).Count -ge $draft.Length * 2
    } 8 'send-text Unicode/linebreak injection trace'
    Start-Sleep -Milliseconds 200
    $events = @((Read-TraceEvents $TracePath) | Select-Object -Skip $start)
    $textEvidence.confirm_trace_end = $start + $events.Count
    $textEvidence.send_events = $events
    $actual = @($events | Where-Object { $_.kind -eq 'injected' -and $_.input_type -eq 1 } | ForEach-Object {
        "$($_.virtual_key):$($_.scan_code):$($_.flags)"
    })
    $expected = @(foreach ($unit in $draft.ToCharArray()) {
        if ($unit -eq [char]10) { '13:0:0'; '13:0:2' }
        else { "0:$([int]$unit):4"; "0:$([int]$unit):6" }
    })
    $textEvidence.expected = $expected
    $textEvidence.actual = $actual
    if (($actual -join '|') -cne ($expected -join '|')) {
        throw 'Confirmed send-text draft changed content, whitespace, linebreaks, or duplicated input.'
    }
    if (@($events | Where-Object { $_.kind -eq 'key' -or $_.kind -eq 'legacy_key' }).Count -ne 0) {
        throw 'Dialog confirmation also forwarded physical/legacy key events.'
    }
    Capture-Window $SessionWindow (Join-Path $ArtifactDirectory 'flutter-send-text-after-confirm.png')
    $textEvidence.send_verified = $true
    $textEvidence.passed = $true
    Write-Output 'Verified send-text preview/cancel isolation and exact Unicode/linebreak/whitespace confirmation to the dry-run host.'
} catch {
    $textEvidence.error = $_.Exception.Message
    $textEvidence.stack = $_.ScriptStackTrace
    throw
} finally {
    $textEvidence | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $evidencePath -Encoding UTF8
}
