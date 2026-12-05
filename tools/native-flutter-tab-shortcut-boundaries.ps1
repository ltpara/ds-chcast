# Runs inside native-flutter-home-connect.ps1 and shares its isolated HWND and
# input helpers. The ordinary multi-window fixture does not grant remote input.
param(
    [Parameter(Mandatory = $true)][int]$ProcessId,
    [Parameter(Mandatory = $true)][IntPtr]$HomeWindow,
    [Parameter(Mandatory = $true)][string]$ArtifactDirectory,
    [switch]$SingleTab
)

$ErrorActionPreference = 'Stop'
$suffix = if ($SingleTab) { 'single' } else { 'deactivation' }
$evidencePath = Join-Path $ArtifactDirectory "flutter-tab-shortcut-$suffix.json"
$tracePath = Join-Path $ArtifactDirectory 'session-tabs.tsv'
$evidence = [ordered]@{
    scope = 'Real Flutter loopback; local Ctrl+Tab/Shift+Ctrl+Tab and queued repeat; remote input disabled'
    passed = $false
    steps = @()
}

function Read-ShortcutBoundaryTrace {
    foreach ($line in Get-Content -LiteralPath $tracePath) {
        $fields = $line.Split("`t")
        if ($fields.Length -ge 7 -and $fields[0] -eq 'runner' -and
            ($fields[1].StartsWith('session-tab-shortcut-') -or
             $fields[1] -eq 'navigation-key-dispatched')) {
            [pscustomobject]@{
                event = $fields[1]
                window = [long]$fields[4]
                message = [int]$fields[5]
                detail = [int]$fields[6]
            }
        }
    }
}

function Assert-BoundaryKeyDispatch($Trace, [bool]$Reverse, [bool]$IncludeInitial) {
    $dispatch = @($Trace | Where-Object event -eq 'navigation-key-dispatched')
    $repeat = @($dispatch | Where-Object { $_.message -eq 0x0100 -and $_.detail -eq 0x10009 })
    $tabUp = @($dispatch | Where-Object { $_.message -eq 0x0101 -and $_.detail -eq 9 })
    $controlUp = @($dispatch | Where-Object { $_.message -eq 0x0101 -and $_.detail -eq 17 })
    $shiftUp = @($dispatch | Where-Object { $_.message -eq 0x0101 -and $_.detail -eq 16 })
    if ($repeat.Count -ne 1 -or $tabUp.Count -ne 1 -or $controlUp.Count -ne 1 -or
        $shiftUp.Count -ne [int]$Reverse -or
        @($Trace | Where-Object event -eq 'session-tab-shortcut-keyup-swallowed').Count -ne 0) {
        throw 'Unowned shortcut repeat/releases did not reach normal message dispatch exactly once.'
    }
    if ($IncludeInitial -and
        @($dispatch | Where-Object { $_.message -eq 0x0100 -and $_.detail -eq 9 }).Count -ne 1) {
        throw 'The initial single-tab Ctrl+Tab was intercepted.'
    }
}

function Wait-ShortcutBoundaryFocus([IntPtr]$HostWindow) {
    $deadline = [DateTime]::UtcNow.AddSeconds(3)
    do {
        $focus = [FlutterHomeInput]::FocusedWindow($HostWindow)
        $foreground = [FlutterHomeInput]::GetForegroundWindow()
        if ($foreground -eq $HostWindow -and $focus -ne [IntPtr]::Zero -and
            ($focus -eq $HostWindow -or [FlutterHomeInput]::IsChild($HostWindow, $focus)) -and
            [FlutterHomeInput]::IsWindowVisible($focus)) {
            return [ordered]@{ foreground = $foreground.ToInt64(); focus = $focus.ToInt64() }
        }
        Start-Sleep -Milliseconds 20
    } while ([DateTime]::UtcNow -lt $deadline)
    throw "The shortcut fixture has no visible owned keyboard focus: foreground=$foreground, host=$HostWindow, focus=$focus."
}

$before = Get-SessionTabState
$previousForeground = [FlutterHomeInput]::GetForegroundWindow()
try {
    $expectedCount = if ($SingleTab) { 1 } else { 2 }
    if ($before.Count -ne $expectedCount -or $before.VisibleSessionWindows -ne 1) {
        throw "Shortcut boundary verification requires $expectedCount session(s)."
    }
    if (-not [FlutterHomeInput]::BringToForeground($before.Host)) {
        throw 'Could not foreground the isolated session host.'
    }
    foreach ($reverse in @($false, $true)) {
        # Foreground activation can precede the first Flutter content focus.
        # Observe the actual HWND before injecting physical keyboard events;
        # a targeted PostMessage alone does not prove those events arrived.
        $focusBefore = Wait-ShortcutBoundaryFocus $before.Host
        $traceStart = @(Read-ShortcutBoundaryTrace).Count
        if ($SingleTab) {
            Send-SessionTabShortcut $reverse
            Start-Sleep -Milliseconds 120
            $after = Wait-ForSelectedSessionTab $before.Selected $before.Count
            $trace = @(Read-ShortcutBoundaryTrace | Select-Object -Skip $traceStart)
            $evidence.steps += [ordered]@{ reverse = $reverse; focus_before = $focusBefore; after = $after; trace = $trace }
            Assert-BoundaryKeyDispatch $trace $reverse $true
            continue
        }

        $nextIndex = ($before.Selected + 1) % $before.Count
        try {
            [FlutterHomeInput]::keybd_event(0x11, 0, 0, [UIntPtr]::Zero)
            if ($reverse) { [FlutterHomeInput]::keybd_event(0x10, 0, 0, [UIntPtr]::Zero) }
            [FlutterHomeInput]::keybd_event(0x09, 0, 0, [UIntPtr]::Zero)
            $selected = Wait-ForSelectedSessionTab $nextIndex $before.Count
            if (-not [FlutterHomeInput]::BringToForeground($HomeWindow)) {
                throw 'Could not deactivate the tab host while Ctrl+Tab was held.'
            }
            if (-not [FlutterHomeInput]::BringToForeground($before.Host)) {
                throw 'Could not restore the tab host before the old key releases.'
            }
            if (-not [FlutterHomeInput]::PostMessageW($before.Host, 0x0100,
                [IntPtr]0x09, [IntPtr]::new(0x40000001))) {
                throw 'Could not post the held shortcut repeat after activation.'
            }
            Start-Sleep -Milliseconds 60
        } finally {
            [FlutterHomeInput]::keybd_event(0x09, 0, 2, [UIntPtr]::Zero)
            if ($reverse) { [FlutterHomeInput]::keybd_event(0x10, 0, 2, [UIntPtr]::Zero) }
            [FlutterHomeInput]::keybd_event(0x11, 0, 2, [UIntPtr]::Zero)
        }
        Start-Sleep -Milliseconds 120
        $after = Wait-ForSelectedSessionTab $nextIndex $before.Count
        $trace = @(Read-ShortcutBoundaryTrace | Select-Object -Skip $traceStart)
        $evidence.steps += [ordered]@{ reverse = $reverse; focus_before = $focusBefore; after = $after; trace = $trace }
        Assert-BoundaryKeyDispatch $trace $reverse $false
        $cancelled = @($trace | Where-Object event -eq 'session-tab-shortcut-cancelled')
        $expectedMask = if ($reverse) { 7 } else { 3 }
        if ($cancelled.Count -ne 1 -or $cancelled[0].message -ne 0x0006 -or
            $cancelled[0].detail -ne $expectedMask) {
            throw 'Synchronous WM_ACTIVATE did not clear the complete held shortcut mask.'
        }

        # A new gesture must still switch normally and consume its own releases.
        $traceStart = @(Read-ShortcutBoundaryTrace).Count
        Send-SessionTabShortcut (-not $reverse)
        $restored = Wait-ForSelectedSessionTab $before.Selected $before.Count
        Start-Sleep -Milliseconds 120
        $trace = @(Read-ShortcutBoundaryTrace | Select-Object -Skip $traceStart)
        $releases = @($trace | Where-Object event -eq 'session-tab-shortcut-keyup-swallowed')
        $expectedReleaseCount = if ($reverse) { 2 } else { 3 }
        if ($releases.Count -ne $expectedReleaseCount -or
            @($trace | Where-Object { $_.event -eq 'navigation-key-dispatched' -and
                ($_.detail -eq 0x10009 -or $_.message -eq 0x0101) }).Count -ne 0) {
            throw 'The fresh shortcut did not consume exactly its own repeat/releases.'
        }
        $evidence.steps += [ordered]@{ fresh_gesture = $true; after = $restored; trace = $trace }
    }
    $evidence.passed = $true
    Write-Output "Verified shortcut $suffix boundaries in both directions using actual message dispatch trace."
} catch {
    $evidence.error = $_.Exception.Message
    throw
} finally {
    $evidence | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $evidencePath -Encoding UTF8
    if ($previousForeground -ne [IntPtr]::Zero -and $previousForeground -ne $before.Host) {
        [void][FlutterHomeInput]::BringToForeground($previousForeground)
    }
}
