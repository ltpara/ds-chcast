# Called by the header input fixture while its isolated viewer owns local-IME
# capture. Uses installed layouts only; the loopback host never injects OS input.
param(
    [Parameter(Mandatory = $true)][IntPtr]$ViewWindow,
    [Parameter(Mandatory = $true)][string]$ArtifactDirectory,
    [Parameter(Mandatory = $true)][string]$TracePath
)

$ErrorActionPreference = 'Stop'
$imeEvidence = [ordered]@{
    scope = 'Real Flutter local-text pipeline and loopback host Unicode dry-run; target-thread layout changes only'
    passed = $false
    steps = @()
}
$imeEvidencePath = Join-Path $ArtifactDirectory 'flutter-local-ime.json'

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class NativeFlutterImeProbe {
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr window, out uint process);
    [DllImport("user32.dll")] static extern IntPtr GetKeyboardLayout(uint thread);
    [DllImport("user32.dll")] static extern int GetKeyboardLayoutList(int count, [Out] IntPtr[] layouts);
    [DllImport("user32.dll")] public static extern short GetKeyState(int key);
    [DllImport("imm32.dll")] public static extern IntPtr ImmGetDefaultIMEWnd(IntPtr window);
    [DllImport("user32.dll", SetLastError=true)] static extern IntPtr SendMessageTimeoutW(
        IntPtr window, uint message, IntPtr wparam, IntPtr lparam, uint flags, uint timeout, out UIntPtr result);
    public static IntPtr Layout(IntPtr window) {
        uint process;
        return GetKeyboardLayout(GetWindowThreadProcessId(window, out process));
    }
    public static IntPtr[] Layouts() {
        var result = new IntPtr[GetKeyboardLayoutList(0, null)];
        GetKeyboardLayoutList(result.Length, result);
        return result;
    }
    public static long Message(IntPtr window, uint message, IntPtr wparam, IntPtr lparam) {
        UIntPtr result;
        if (SendMessageTimeoutW(window, message, wparam, lparam, 2, 2000, out result) == IntPtr.Zero)
            throw new InvalidOperationException("Target IME message failed: " + Marshal.GetLastWin32Error());
        return unchecked((long)result.ToUInt64());
    }
}
'@

function Set-ProbeInputLayout([IntPtr]$Layout) {
    Wait-HeaderInputFocus $ViewWindow
    [void][NativeFlutterImeProbe]::Message($ViewWindow, 0x0050, [IntPtr]::Zero, $Layout)
    $deadline = [DateTime]::UtcNow.AddSeconds(3)
    do {
        if ([NativeFlutterImeProbe]::Layout($ViewWindow) -eq $Layout) { return }
        Start-Sleep -Milliseconds 50
    } while ([DateTime]::UtcNow -lt $deadline)
    throw 'The isolated viewer did not activate the requested installed input layout.'
}

function Send-LocalProbeKey([int]$VirtualKey, [int]$ScanCode) {
    try { [NativeFlutterInputUi]::Key($VirtualKey, $ScanCode, 0) }
    finally { [NativeFlutterInputUi]::Key($VirtualKey, $ScanCode, 2) }
}

function Send-LocalProbeScan([int]$ScanCode) {
    try { [NativeFlutterInputUi]::Key(0, $ScanCode, 8) }
    finally { [NativeFlutterInputUi]::Key(0, $ScanCode, 10) }
}

function Read-LocalInputSequence($Items, [int]$Start) {
    foreach ($item in @($Items | Select-Object -Skip $Start)) {
        if ($item.kind -ne 'injected' -or $item.input_type -ne 1) { continue }
        if (($item.flags -band 4) -ne 0) {
            $action = if (($item.flags -band 2) -ne 0) { 'up' } else { 'down' }
            "u:$($item.scan_code):$action"
        } elseif ($item.scan_code -eq 0x1c) {
            $action = if (($item.flags -band 2) -ne 0) { 'up' } else { 'down' }
            "enter:$action"
        }
    }
}

function Get-UnicodeSequence([string]$Text) {
    foreach ($unit in $Text.ToCharArray()) {
        "u:$([int]$unit):down"
        "u:$([int]$unit):up"
    }
}

function Assert-LocalInputSequence([string]$Name, [int]$Start, [string[]]$Expected) {
    $step = [ordered]@{ name = $Name; expected = $Expected; actual = @(); events = @() }
    $imeEvidence.steps += $step
    $deadline = [DateTime]::UtcNow.AddSeconds(5)
    do {
        $items = @(Read-TraceEvents $TracePath)
        $actual = @(Read-LocalInputSequence $items $Start)
        if ($actual.Count -ge $Expected.Count) { break }
        Start-Sleep -Milliseconds 50
    } while ([DateTime]::UtcNow -lt $deadline)
    # Include delayed duplicate commits in the same bounded observation window.
    Start-Sleep -Milliseconds 200
    $items = @(Read-TraceEvents $TracePath)
    $step.actual = @(Read-LocalInputSequence $items $Start)
    $step.events = @($items | Select-Object -Skip $Start)
    if (($step.actual -join '|') -cne ($Expected -join '|')) {
        throw "$Name input order/content mismatch: expected $($Expected -join ','), got $($step.actual -join ',')."
    }
    $allowsEnter = $Expected -contains 'enter:down'
    $unexpectedKeys = @($step.events | Where-Object {
        $_.kind -eq 'legacy_key' -or ($_.kind -eq 'key' -and
            -not ($_.hid_usage -ge 0xe0 -and $_.hid_usage -le 0xe7) -and
            -not ($allowsEnter -and $_.hid_usage -eq 0x28))
    })
    if ($unexpectedKeys.Count -ne 0) { throw "$Name forwarded an unexpected physical/legacy key." }
    $step.passed = $true
}

$originalLayout = [NativeFlutterImeProbe]::Layout($ViewWindow)
$imeEvidence.original_layout = $originalLayout.ToInt64()
$testFailed = $false
$imeWindow = [IntPtr]::Zero
$imeOriginalOpen = $null
$imeOriginalConversion = $null
try {
    $layouts = @([NativeFlutterImeProbe]::Layouts())
    $imeEvidence.installed_layouts = @($layouts | ForEach-Object { $_.ToInt64() })
    $usLayout = @($layouts | Where-Object { ($_.ToInt64() -band 0xffff) -eq 0x0409 })
    if ($usLayout.Count -eq 0) { throw 'US layout is not installed; no layout was added.' }
    Set-ProbeInputLayout $usLayout[0]
    Start-Sleep -Milliseconds 150
    $caps = ([NativeFlutterImeProbe]::GetKeyState(0x14) -band 1) -ne 0
    $imeEvidence.caps_lock_preserved = $caps

    $imeEvidence.stage = 'fast Latin/Enter order'
    $start = @(Read-TraceEvents $TracePath).Count
    Send-LocalProbeKey 0x42 0x30
    Send-LocalProbeKey 0x0D 0x1c
    Send-LocalProbeKey 0x43 0x2e
    $before = if ($caps) { 'B' } else { 'b' }
    $after = if ($caps) { 'C' } else { 'c' }
    $expected = @(Get-UnicodeSequence $before) + @('enter:down', 'enter:up') + @(Get-UnicodeSequence $after)
    Assert-LocalInputSequence 'fast Latin/Enter order' $start $expected
    $imeEvidence.latin_order_verified = $true

    $imeEvidence.stage = 'Unicode supplementary character'
    $start = @(Read-TraceEvents $TracePath).Count
    $text = [string][char]0x4f60 + [char]0x597d + [char]0xd83d + [char]0xde42
    foreach ($unit in $text.ToCharArray()) {
        try { [NativeFlutterInputUi]::Key(0, [int]$unit, 4) }
        finally { [NativeFlutterInputUi]::Key(0, [int]$unit, 6) }
    }
    Assert-LocalInputSequence 'Unicode supplementary character' $start @(Get-UnicodeSequence $text)
    $imeEvidence.unicode_verified = $true

    $imeEvidence.stage = 'German layout and AltGr/dead key'
    $germanLayout = @($layouts | Where-Object { ($_.ToInt64() -band 0xffff) -eq 0x0407 })
    if ($germanLayout.Count -eq 0) { throw 'German input layout is not installed; no layout was added.' }
    Set-ProbeInputLayout $germanLayout[0]
    Start-Sleep -Milliseconds 150
    $start = @(Read-TraceEvents $TracePath).Count
    Send-LocalProbeScan 0x15
    Send-LocalProbeScan 0x2c
    $germanText = if ($caps) { 'ZY' } else { 'zy' }
    Assert-LocalInputSequence 'German physical positions' $start @(Get-UnicodeSequence $germanText)
    $start = @(Read-TraceEvents $TracePath).Count
    try {
        [NativeFlutterInputUi]::Key(0, 0x38, 9)
        Send-LocalProbeScan 0x10
    } finally {
        [NativeFlutterInputUi]::Key(0, 0x38, 11)
    }
    Assert-LocalInputSequence 'German AltGr text' $start @(Get-UnicodeSequence '@')
    $start = @(Read-TraceEvents $TracePath).Count
    Send-LocalProbeScan 0x0d
    Assert-LocalInputSequence 'German dead key stays local' $start @()
    Send-LocalProbeScan 0x12
    $accent = if ($caps) { [string][char]0x00c9 } else { [string][char]0x00e9 }
    Assert-LocalInputSequence 'German dead key composition' $start @(Get-UnicodeSequence $accent)
    $imeEvidence.german_layout_verified = $true

    $imeEvidence.stage = 'Chinese IME setup'
    if ($caps) { throw 'Chinese composition acceptance requires Caps Lock off; the fixture did not change it.' }
    $chineseLayout = @($layouts | Where-Object { ($_.ToInt64() -band 0xffff) -eq 0x0804 })
    if ($chineseLayout.Count -eq 0) { throw 'Chinese input layout is not installed; no layout was added.' }
    Set-ProbeInputLayout $chineseLayout[0]
    Start-Sleep -Milliseconds 200
    $imeWindow = [NativeFlutterImeProbe]::ImmGetDefaultIMEWnd($ViewWindow)
    if ($imeWindow -eq [IntPtr]::Zero) { throw 'The isolated viewer has no default IME window.' }
    $imeOriginalOpen = [NativeFlutterImeProbe]::Message($imeWindow, 0x0283, [IntPtr]5, [IntPtr]::Zero)
    $imeOriginalConversion = [NativeFlutterImeProbe]::Message($imeWindow, 0x0283, [IntPtr]1, [IntPtr]::Zero)
    $imeEvidence.ime_original_open = $imeOriginalOpen
    $imeEvidence.ime_original_conversion = $imeOriginalConversion
    [void][NativeFlutterImeProbe]::Message($imeWindow, 0x0283, [IntPtr]6, [IntPtr]1)
    [void][NativeFlutterImeProbe]::Message($imeWindow, 0x0283, [IntPtr]2, [IntPtr]1)
    Start-Sleep -Milliseconds 200
    $imeEvidence.ime_open = [NativeFlutterImeProbe]::Message($imeWindow, 0x0283, [IntPtr]5, [IntPtr]::Zero)
    $imeEvidence.ime_conversion = [NativeFlutterImeProbe]::Message($imeWindow, 0x0283, [IntPtr]1, [IntPtr]::Zero)
    if ($imeEvidence.ime_open -eq 0 -or ($imeEvidence.ime_conversion -band 1) -eq 0) {
        throw 'The viewer IME did not enter native composition mode.'
    }
    $imeEvidence.stage = 'Chinese IME confirmation'
    $start = @(Read-TraceEvents $TracePath).Count
    foreach ($key in @(@(0x4e,0x31), @(0x49,0x17), @(0x48,0x23), @(0x41,0x1e), @(0x4f,0x18))) {
        Send-LocalProbeKey $key[0] $key[1]
        Start-Sleep -Milliseconds 60
    }
    Assert-LocalInputSequence 'Chinese preedit stays local' $start @()
    Send-LocalProbeKey 0x20 0x39
    Assert-LocalInputSequence 'Chinese confirmation once' $start @(Get-UnicodeSequence ([string][char]0x4f60 + [char]0x597d))

    $imeEvidence.stage = 'fast IME Enter confirmation'
    $start = @(Read-TraceEvents $TracePath).Count
    Send-LocalProbeKey 0x4e 0x31
    Send-LocalProbeKey 0x49 0x17
    Send-LocalProbeKey 0x0d 0x1c
    Assert-LocalInputSequence 'fast IME Enter confirmation' $start @(Get-UnicodeSequence 'ni')
    $imeEvidence.chinese_ime_verified = $true

    $imeEvidence.stage = 'IME focus cancellation'
    $start = @(Read-TraceEvents $TracePath).Count
    Send-LocalProbeKey 0x4e 0x31
    Send-LocalProbeKey 0x49 0x17
    Assert-LocalInputSequence 'pending IME text stays local' $start @()
    $selection.Current.GetSelection()[0].SetFocus()
    Wait-HeaderInputFocus $Tabs
    Assert-LocalInputSequence 'focus cancellation does not commit' $start @()
    Send-HeaderInputTab $false $buttonHandle
    Send-HeaderInputTab $false $ViewWindow
    Start-Sleep -Milliseconds 200
    Set-ProbeInputLayout $usLayout[0]
    $start = @(Read-TraceEvents $TracePath).Count
    Send-LocalProbeKey 0x43 0x2e
    Assert-LocalInputSequence 'text resumes after cancellation' $start @(Get-UnicodeSequence $after)
    $imeEvidence.ime_cancel_verified = $true
    $imeEvidence.passed = $true
} catch {
    $testFailed = $true
    $imeEvidence.error = $_.Exception.Message
    $imeEvidence.stack = $_.ScriptStackTrace
    throw
} finally {
    try {
        if ($imeWindow -ne [IntPtr]::Zero -and $null -ne $imeOriginalOpen -and $null -ne $imeOriginalConversion) {
            Set-ProbeInputLayout $chineseLayout[0]
            [void][NativeFlutterImeProbe]::Message($imeWindow, 0x0283, [IntPtr]2, [IntPtr]$imeOriginalConversion)
            [void][NativeFlutterImeProbe]::Message($imeWindow, 0x0283, [IntPtr]6, [IntPtr]$imeOriginalOpen)
            $restoredOpen = [NativeFlutterImeProbe]::Message($imeWindow, 0x0283, [IntPtr]5, [IntPtr]::Zero)
            $restoredConversion = [NativeFlutterImeProbe]::Message($imeWindow, 0x0283, [IntPtr]1, [IntPtr]::Zero)
            $imeEvidence.ime_settings_restored = $restoredOpen -eq $imeOriginalOpen -and $restoredConversion -eq $imeOriginalConversion
            if (-not $imeEvidence.ime_settings_restored) { throw 'The isolated viewer IME settings did not restore.' }
        }
        Set-ProbeInputLayout $originalLayout
        $imeEvidence.layout_restored = [NativeFlutterImeProbe]::Layout($ViewWindow) -eq $originalLayout
    } catch {
        $imeEvidence.passed = $false
        $imeEvidence.layout_restore_error = $_.Exception.Message
        if (-not $testFailed) { throw }
    } finally {
        $imeEvidence | ConvertTo-Json -Depth 7 | Set-Content -LiteralPath $imeEvidencePath -Encoding UTF8
    }
}
