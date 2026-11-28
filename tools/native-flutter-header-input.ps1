# Runs inside native-flutter-input.ps1 after remote control is enabled, using
# its input and trace helpers. The loopback host is explicitly in input dry-run.
param(
    [Parameter(Mandatory = $true)][int]$ProcessId,
    [Parameter(Mandatory = $true)][IntPtr]$TabHost,
    [Parameter(Mandatory = $true)][IntPtr]$Tabs,
    [Parameter(Mandatory = $true)][IntPtr]$ViewWindow,
    [Parameter(Mandatory = $true)][string]$ArtifactDirectory,
    [Parameter(Mandatory = $true)][string]$TracePath
)

$ErrorActionPreference = 'Stop'
$evidencePath = Join-Path $ArtifactDirectory 'flutter-header-input-isolation.json'
$evidence = [ordered]@{
    scope = 'Real Flutter keyboard capture, loopback host input dry-run; no remote OS input injection'
    passed = $false
    steps = @()
    focus_observations = @()
    focus_settling = @()
}

function Get-HeaderFocusSnapshot([IntPtr]$Expected) {
    $foreground = [NativeFlutterInputUi]::GetForegroundWindow()
    [ordered]@{
        at_utc = [DateTime]::UtcNow.ToString('o')
        foreground = [NativeFlutterInputUi]::DescribeWindow($foreground)
        expected = [NativeFlutterInputUi]::DescribeWindow($Expected)
        host = [NativeFlutterInputUi]::DescribeWindow($TabHost)
        actual_focus = [NativeFlutterInputUi]::FocusedWindow($TabHost).ToInt64()
    }
}

function Wait-HeaderInputFocus([IntPtr]$Expected, [switch]$AfterUiaSetFocus) {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $stableSamples = 0
    $limitMs = if ($AfterUiaSetFocus) { 500 } else { 3000 }
    do {
        $state = Get-HeaderFocusSnapshot $Expected
        $foreground = $state.foreground.Window
        if ($foreground -ne $TabHost.ToInt64()) {
            # UIA may return before its child-button foreground transition has
            # finished. Only the exact requested child in this host may settle;
            # another window (including a sibling in this process) still fails.
            $expectedChild = $AfterUiaSetFocus -and $state.foreground.Exists -and
                $foreground -eq $Expected.ToInt64() -and
                $state.foreground.Parent -eq $TabHost.ToInt64() -and
                $state.foreground.Root -eq $TabHost.ToInt64() -and
                $state.foreground.ProcessId -eq $ProcessId -and
                $state.foreground.ThreadId -eq $state.host.ThreadId -and
                ([Convert]::ToUInt32($state.foreground.Style, 16) -band 0x40000000) -ne 0
            if ($expectedChild -and $timer.ElapsedMilliseconds -lt $limitMs) {
                $evidence.focus_settling += $state
                $stableSamples = 0
                Start-Sleep -Milliseconds 25
                continue
            }
            $evidence.focus_failure = [ordered]@{
                expected_host = $TabHost.ToInt64()
                foreground = $foreground
                foreground_root = $state.foreground.Root
                expected_focus = $Expected.ToInt64()
                expected_focus_root = $state.expected.Root
                actual_focus = $state.actual_focus
                after_uia_set_focus = [bool]$AfterUiaSetFocus
                elapsed_ms = $timer.ElapsedMilliseconds
                state = $state
            }
            throw 'The isolated viewer lost foreground during header input verification.'
        }
        if ($state.actual_focus -eq $Expected.ToInt64()) {
            ++$stableSamples
            if (-not $AfterUiaSetFocus -or $stableSamples -ge 2) { return }
        } else { $stableSamples = 0 }
        Start-Sleep -Milliseconds 25
    } while ($timer.ElapsedMilliseconds -lt $limitMs)
    $evidence.focus_failure = [ordered]@{
        expected_host = $TabHost.ToInt64(); expected_focus = $Expected.ToInt64()
        after_uia_set_focus = [bool]$AfterUiaSetFocus
        elapsed_ms = $timer.ElapsedMilliseconds; state = $state
    }
    throw "Expected stable input focus on HWND $Expected; found $($state.actual_focus)."
}

function Set-HeaderUiaFocus($Element, [IntPtr]$Expected) {
    if ([NativeFlutterInputUi]::GetForegroundWindow() -ne $TabHost) {
        throw 'The isolated host must already own foreground before UIA SetFocus.'
    }
    $Element.SetFocus()
    Wait-HeaderInputFocus $Expected -AfterUiaSetFocus
}

function Send-HeaderInputProbe {
    Wait-HeaderInputFocus $ViewWindow
    $traceBefore = @(Read-TraceEvents $TracePath)
    $downBefore = @($traceBefore | Where-Object { $_.kind -eq 'key' -and $_.hid_usage -eq 5 -and $_.action -eq 'down' }).Count
    $upBefore = @($traceBefore | Where-Object { $_.kind -eq 'key' -and $_.hid_usage -eq 5 -and $_.action -eq 'up' }).Count
    try {
        [NativeFlutterInputUi]::Key(0x42, 0x30, 0)
        Start-Sleep -Milliseconds 60
    } finally {
        [NativeFlutterInputUi]::Key(0x42, 0x30, 2)
    }
    $received = @(Wait-Trace { param($items)
        @($items | Where-Object { $_.kind -eq 'key' -and $_.hid_usage -eq 5 -and $_.action -eq 'down' }).Count -gt $downBefore -and
        @($items | Where-Object { $_.kind -eq 'key' -and $_.hid_usage -eq 5 -and $_.action -eq 'up' }).Count -gt $upBefore
    } 8 'B down/up around local header traversal')
    return $received.Count
}

function Send-HeaderInputTab([bool]$Reverse, [IntPtr]$Expected) {
    $focusBefore = [NativeFlutterInputUi]::FocusedWindow($TabHost)
    $tabReleased = $false
    try {
        if ($Reverse) { [NativeFlutterInputUi]::Key(0xA0, 0x2A, 0) }
        [NativeFlutterInputUi]::Key(0x09, 0x0F, 0)
        Start-Sleep -Milliseconds 80
        if ($Expected -eq $ViewWindow) { Wait-HeaderInputFocus $focusBefore }
        else { Wait-HeaderInputFocus $Expected }
        [NativeFlutterInputUi]::Key(0x09, 0x0F, 2)
        $tabReleased = $true
        if ($Reverse -and $Expected -eq $ViewWindow) {
            Start-Sleep -Milliseconds 60
            Wait-HeaderInputFocus $focusBefore
        }
    } finally {
        if (-not $tabReleased) { [NativeFlutterInputUi]::Key(0x09, 0x0F, 2) }
        if ($Reverse) { [NativeFlutterInputUi]::Key(0xA0, 0x2A, 2) }
    }
    Wait-HeaderInputFocus $Expected
    $evidence.steps += [ordered]@{
        reverse = $Reverse
        focus_before = $focusBefore.ToInt64()
        focus_after = $Expected.ToInt64()
    }
}

function Send-LocalContentBoundaryTab {
    Wait-HeaderInputFocus $ViewWindow
    # The preceding reverse header traversal selects the last local Flutter
    # control. Wait for its method-channel focus update before pressing Tab.
    Start-Sleep -Milliseconds 200
    try {
        [NativeFlutterInputUi]::Key(0x09, 0x0F, 0)
        Start-Sleep -Milliseconds 80
    } finally {
        [NativeFlutterInputUi]::Key(0x09, 0x0F, 2)
    }
    Wait-HeaderInputFocus $Tabs
    $evidence.local_content_boundary_return_verified = $true
}

function Send-RemoteContentTabProbe {
    Wait-HeaderInputFocus $ViewWindow
    $before = @((Read-TraceEvents $TracePath) | Where-Object { $_.kind -eq 'key' -and $_.hid_usage -eq 43 })
    try {
        [NativeFlutterInputUi]::Key(0x09, 0x0F, 0)
        Start-Sleep -Milliseconds 80
    } finally {
        [NativeFlutterInputUi]::Key(0x09, 0x0F, 2)
    }
    $received = @(Wait-Trace { param($items)
        $tabs = @($items | Where-Object { $_.kind -eq 'key' -and $_.hid_usage -eq 43 } | Select-Object -Skip $before.Count)
        $tabs.Count -eq 2 -and $tabs[0].action -eq 'down' -and $tabs[1].action -eq 'up'
    } 8 'remote Tab down/up while the session view owns keyboard capture')
    Wait-HeaderInputFocus $ViewWindow
    $evidence.remote_content_tab_events = @($received | Where-Object { $_.kind -eq 'key' -and $_.hid_usage -eq 43 } | Select-Object -Skip $before.Count)
    $evidence.remote_content_tab_preserved = $true
}

function Test-HeaderTabShortcuts {
    $evidence.header_shortcuts = @()
    $repetitions = 1
    if ($env:CHAST_NATIVE_HEADER_FOCUS_REPETITIONS) {
        $repetitions = [int]$env:CHAST_NATIVE_HEADER_FOCUS_REPETITIONS
        if ($repetitions -lt 1 -or $repetitions -gt 8) { throw 'Header focus repetitions must be 1..8.' }
    }
    $evidence.header_focus_repetitions = $repetitions
    for ($repetition = 0; $repetition -lt $repetitions; ++$repetition) {
        foreach ($origin in @('tabs', 'new_connection')) {
            foreach ($reverse in @($false, $true)) {
                $evidence.focus_observations += [ordered]@{
                    stage = 'before'; repetition = $repetition; origin = $origin; reverse = $reverse
                    state = Get-HeaderFocusSnapshot $(if ($origin -eq 'tabs') { $Tabs } else { $buttonHandle })
                }
                if ($origin -eq 'tabs') {
                    $expectedFocus = $Tabs
                    Set-HeaderUiaFocus ($selection.Current.GetSelection()[0]) $expectedFocus
                } else {
                    $expectedFocus = $buttonHandle
                    Set-HeaderUiaFocus $button $expectedFocus
                }
                $evidence.focus_observations += [ordered]@{
                    stage = 'after'; repetition = $repetition; origin = $origin; reverse = $reverse
                    state = Get-HeaderFocusSnapshot $expectedFocus
                }
                Wait-HeaderInputFocus $expectedFocus
                $stateBefore = [NativeFlutterInputUi]::FindSessionTabs($ProcessId)
                if ($stateBefore.Count -ne 2) { throw 'Header shortcut probe requires two sessions.' }
                $visibleBefore = @([NativeFlutterInputUi]::FindSessionWindows($TabHost) | Where-Object {
                    [NativeFlutterInputUi]::IsWindowVisible([IntPtr]$_)
                })
                $traceBefore = @(Read-TraceEvents $TracePath).Count
                $expectedSelected = ($stateBefore.Selected + 1) % $stateBefore.Count
                $step = [ordered]@{
                    repetition = $repetition; origin = $origin; reverse = $reverse
                    selected_before = $stateBefore.Selected
                    focus_expected = $expectedFocus.ToInt64()
                }
                $evidence.header_shortcuts += $step
                try {
                    [NativeFlutterInputUi]::Key(0xA2, 0x1D, 0)
                    if ($reverse) { [NativeFlutterInputUi]::Key(0xA0, 0x2A, 0) }
                    [NativeFlutterInputUi]::Key(0x09, 0x0F, 0)
                    $deadline = [DateTime]::UtcNow.AddSeconds(3)
                    do {
                        Start-Sleep -Milliseconds 50
                        $stateAfter = [NativeFlutterInputUi]::FindSessionTabs($ProcessId)
                    } while ($stateAfter.Selected -ne $expectedSelected -and [DateTime]::UtcNow -lt $deadline)
                    $step.selected_after = $stateAfter.Selected
                    $step.focus_while_held = [NativeFlutterInputUi]::FocusedWindow($TabHost).ToInt64()
                    if ($stateAfter.Selected -ne $expectedSelected) { throw 'Header Ctrl+Tab did not switch sessions.' }
                    Wait-HeaderInputFocus $expectedFocus
                } finally {
                    [NativeFlutterInputUi]::Key(0x09, 0x0F, 2)
                    if ($reverse) { [NativeFlutterInputUi]::Key(0xA0, 0x2A, 2) }
                    [NativeFlutterInputUi]::Key(0xA2, 0x1D, 2)
                }
                Start-Sleep -Milliseconds 200
                Wait-HeaderInputFocus $expectedFocus
                $visibleAfter = @([NativeFlutterInputUi]::FindSessionWindows($TabHost) | Where-Object {
                    [NativeFlutterInputUi]::IsWindowVisible([IntPtr]$_)
                })
                $step.visible_before = $visibleBefore
                $step.visible_after = $visibleAfter
                if ($visibleBefore.Count -ne 1 -or $visibleAfter.Count -ne 1 -or $visibleBefore[0] -eq $visibleAfter[0]) {
                    throw 'Header Ctrl+Tab did not switch the uniquely visible session window.'
                }
                $step.host_keys = @((Read-TraceEvents $TracePath) | Select-Object -Skip $traceBefore | Where-Object kind -eq 'key')
                if ($step.host_keys.Count -ne 0) { throw 'Local header Ctrl+Tab emitted keys to the loopback host.' }
            }
        }
    }
    # Both direction pairs return to the original controlled session.
    Set-HeaderUiaFocus ($selection.Current.GetSelection()[0]) $Tabs
    Send-HeaderInputTab $false $buttonHandle
    Send-HeaderInputTab $false $ViewWindow
    Start-Sleep -Milliseconds 300
    $evidence.header_shortcuts_probe_after = Send-HeaderInputProbe
    $evidence.header_shortcuts_verified = $true
}

function Test-CapturedKeyFocusRelease([string]$Mode) {
    $traceBefore = @(Read-TraceEvents $TracePath).Count
    $step = [ordered]@{ mode = $Mode; trace_before = $traceBefore; released_before_cleanup = $false }
    $evidence.captured_focus_release += $step
    try {
        [NativeFlutterInputUi]::Key(0x42, 0x30, 0)
        $down = @(Wait-Trace { param($items)
            @($items | Select-Object -Skip $traceBefore | Where-Object {
                $_.action -eq 'down' -and (
                    ($Mode -eq 'legacy' -and $_.kind -eq 'legacy_key' -and $_.virtual_key -eq 0x42) -or
                    ($Mode -eq 'physical' -and $_.kind -eq 'key' -and $_.hid_usage -eq 5))
            }).Count -eq 1
        } 8 "$Mode held B down")
        Set-HeaderUiaFocus ($selection.Current.GetSelection()[0]) $Tabs
        Wait-HeaderInputFocus $Tabs
        $released = @(Wait-Trace { param($items)
            $tail = @($items | Select-Object -Skip $down.Count)
            $up = @($tail | Where-Object {
                $_.kind -eq 'injected' -and $_.input_type -eq 1 -and ($_.flags -band 2) -ne 0 -and (
                    ($Mode -eq 'legacy' -and $_.virtual_key -eq 0x42 -and $_.scan_code -eq 0) -or
                    ($Mode -eq 'physical' -and $_.scan_code -eq 0x30))
            })
            $up.Count -eq 1 -and @($tail | Where-Object {
                $_.kind -eq 'release_control' -and $_.stage -eq 'release_all_end'
            }).Count -gt 0
        } 4 "$Mode held B release on native header focus before physical key-up")
        $step.release_events = @($released | Select-Object -Skip $down.Count)
        $step.released_before_cleanup = $true
    } finally {
        [NativeFlutterInputUi]::Key(0x42, 0x30, 2)
    }
    Start-Sleep -Milliseconds 200
    $step.cleanup_keys = @((Read-TraceEvents $TracePath) | Select-Object -Skip $released.Count |
        Where-Object { $_.kind -eq 'key' -or $_.kind -eq 'legacy_key' })
    if ($step.cleanup_keys.Count -ne 0) { throw 'Physical cleanup on the header leaked a remote key.' }
    Send-HeaderInputTab $false $buttonHandle
    Send-HeaderInputTab $false $ViewWindow
    Start-Sleep -Milliseconds 300
}

function Test-CapturedTabShortcuts {
    $prefsPath = Join-Path $ArtifactDirectory 'flutter-target-profile\chast\ui.json'
    $originalPrefs = [IO.File]::ReadAllBytes($prefsPath)
    $evidence.captured_shortcuts = @()
    $evidence.captured_focus_release = @()
    $captureFailed = $false
    $sessionHandle = @([NativeFlutterInputUi]::FindSessionWindows($TabHost) | Where-Object {
        [NativeFlutterInputUi]::FindFlutterViewWindow([IntPtr]$_) -eq $ViewWindow.ToInt64()
    })
    if ($sessionHandle.Count -ne 1) { throw 'Could not resolve the captured session window.' }
    try {
        foreach ($mode in @('physical', 'legacy', 'local')) {
            $evidence.captured_shortcut_stage = "activating $mode"
            $prefs = [Text.Encoding]::UTF8.GetString($originalPrefs) | ConvertFrom-Json
            foreach ($peer in $prefs.peers.PSObject.Properties) {
                $peer.Value | Add-Member -NotePropertyName 'view_keyboard_mode' -NotePropertyValue $mode -Force
            }
            [IO.File]::WriteAllText($prefsPath, ($prefs | ConvertTo-Json -Depth 12), [Text.UTF8Encoding]::new($false))
            # Leave Flutter's primary remote focus for a local control, then
            # re-enter it. The normal focus listener reloads this test profile.
            Set-HeaderUiaFocus $selected $Tabs
            Wait-HeaderInputFocus $Tabs
            Send-HeaderInputTab $true $ViewWindow
            Start-Sleep -Milliseconds 200
            Set-HeaderUiaFocus $selected $Tabs
            Wait-HeaderInputFocus $Tabs
            Send-HeaderInputTab $false $buttonHandle
            Send-HeaderInputTab $false $ViewWindow
            Start-Sleep -Milliseconds 300

            # Confirm the real bridge applied the mode. Avoid text commits or
            # dependence on the machine's active IME/composition language.
            $expectedMode = if ($mode -eq 'local') { 2 } elseif ($mode -eq 'legacy') { 1 } else { 0 }
            $modeTrace = @(Get-Content (Join-Path $ArtifactDirectory 'session-tabs.tsv') | ForEach-Object {
                $fields = $_.Split("`t")
                if ($fields.Length -ge 7 -and $fields[1] -eq 'viewer-keyboard-mode' -and
                    [long]$fields[4] -eq $sessionHandle[0]) { [int]$fields[6] }
            })
            if ($modeTrace.Count -eq 0 -or $modeTrace[-1] -ne $expectedMode) {
                throw "The session did not apply keyboard mode $mode."
            }

            if ($mode -eq 'legacy') {
                $evidence.captured_shortcut_stage = 'legacy B down/up'
                $traceBefore = @(Read-TraceEvents $TracePath).Count
                try {
                    [NativeFlutterInputUi]::Key(0x42, 0x30, 0)
                    Start-Sleep -Milliseconds 60
                } finally {
                    [NativeFlutterInputUi]::Key(0x42, 0x30, 2)
                }
                $received = @(Wait-Trace { param($items)
                    $keys = @($items | Select-Object -Skip $traceBefore | Where-Object {
                        $_.kind -eq 'legacy_key' -and $_.virtual_key -eq 0x42
                    })
                    $keys.Count -eq 2 -and $keys[0].action -eq 'down' -and $keys[1].action -eq 'up'
                } 8 'legacy B virtual-key down/up')
                $evidence.legacy_letter_events = @($received | Select-Object -Skip $traceBefore)
                if (@($evidence.legacy_letter_events | Where-Object kind -eq 'key').Count -ne 0) {
                    throw 'Legacy mode duplicated its letter as a physical key.'
                }
                $evidence.legacy_letter_verified = $true
            }

            foreach ($reverse in @($false, $true)) {
                $stateBefore = [NativeFlutterInputUi]::FindSessionTabs($ProcessId)
                $evidence.captured_shortcut_stage = "$mode reverse=$reverse"
                $traceBefore = @(Read-TraceEvents $TracePath).Count
                try {
                    [NativeFlutterInputUi]::Key(0xA2, 0x1D, 0)
                    if ($reverse) { [NativeFlutterInputUi]::Key(0xA0, 0x2A, 0) }
                    [NativeFlutterInputUi]::Key(0x09, 0x0F, 0)
                    Start-Sleep -Milliseconds 80
                } finally {
                    [NativeFlutterInputUi]::Key(0x09, 0x0F, 2)
                    if ($reverse) { [NativeFlutterInputUi]::Key(0xA0, 0x2A, 2) }
                    [NativeFlutterInputUi]::Key(0xA2, 0x1D, 2)
                }
                Start-Sleep -Milliseconds 150
                $stateAfter = [NativeFlutterInputUi]::FindSessionTabs($ProcessId)
                $step = [ordered]@{
                    mode = $mode; reverse = $reverse
                    selected_before = $stateBefore.Selected; selected_after = $stateAfter.Selected
                    events = @((Read-TraceEvents $TracePath) | Select-Object -Skip $traceBefore)
                }
                $evidence.captured_shortcuts += $step
                if ($stateAfter.Selected -ne $stateBefore.Selected) {
                    throw "Captured $mode Ctrl+Tab (reverse=$reverse) unexpectedly switched a local session tab."
                }
                Wait-HeaderInputFocus $ViewWindow
                $received = @(Wait-Trace { param($items)
                    $tabs = @($items | Select-Object -Skip $traceBefore | Where-Object {
                        ($mode -eq 'legacy' -and $_.kind -eq 'legacy_key' -and $_.virtual_key -eq 9) -or
                        ($mode -ne 'legacy' -and $_.kind -eq 'key' -and $_.hid_usage -eq 43)
                    })
                    $tabs.Count -eq 2 -and $tabs[0].action -eq 'down' -and $tabs[1].action -eq 'up'
                } 8 "captured $mode Ctrl+Tab down/up")
                $step.events = @($received | Select-Object -Skip $traceBefore)
                $tabDown = @($step.events | Where-Object {
                    $_.action -eq 'down' -and (
                        ($mode -eq 'legacy' -and $_.kind -eq 'legacy_key' -and $_.virtual_key -eq 9) -or
                        ($mode -ne 'legacy' -and $_.kind -eq 'key' -and $_.hid_usage -eq 43))
                })[0]
                $expectedModifiers = if ($reverse) { 3 } else { 1 }
                if (($tabDown.modifiers -band 3) -ne $expectedModifiers) {
                    throw 'Remote Ctrl+Tab lost its Ctrl/Shift modifier bitmap.'
                }
            }
            if ($mode -ne 'local') {
                $evidence.captured_shortcut_stage = "$mode held-key header focus release"
                Test-CapturedKeyFocusRelease $mode
            } elseif ($env:CHAST_NATIVE_LOCAL_IME -eq '1') {
                $evidence.captured_shortcut_stage = 'local text/IME pipeline'
                & (Join-Path $PSScriptRoot 'native-flutter-local-ime.ps1') `
                    -ViewWindow $ViewWindow -ArtifactDirectory $ArtifactDirectory -TracePath $TracePath
                $evidence.local_text_pipeline_verified = $true
            }
        }
        $evidence.captured_shortcuts_verified = $true
    } catch {
        $captureFailed = $true
        $evidence.captured_shortcut_error = $_.Exception.Message
        $evidence.captured_shortcut_stack = $_.ScriptStackTrace
        throw
    } finally {
        [IO.File]::WriteAllBytes($prefsPath, $originalPrefs)
        # Restore physical mode for the parent held-key/recording isolation test.
        try { if ([NativeFlutterInputUi]::GetForegroundWindow() -eq $TabHost) {
            Set-HeaderUiaFocus $selected $Tabs
            Send-HeaderInputTab $true $ViewWindow
            Start-Sleep -Milliseconds 200
            Set-HeaderUiaFocus $selected $Tabs
            Send-HeaderInputTab $false $buttonHandle
            Send-HeaderInputTab $false $ViewWindow
            Start-Sleep -Milliseconds 300
        } } catch {
            $evidence.keyboard_mode_restore_error = $_.Exception.Message
            if (-not $captureFailed) { throw }
        }
    }
}

try {
    Add-Type -AssemblyName UIAutomationClientsideProviders
    $providers = [AppDomain]::CurrentDomain.GetAssemblies() | Where-Object {
        $_.GetName().Name -eq 'UIAutomationClientsideProviders'
    } | Select-Object -First 1
    [Windows.Automation.ClientSettings]::RegisterClientSideProviderAssembly($providers.GetName())
    $tabRoot = [Windows.Automation.AutomationElement]::FromHandle($Tabs)
    if ($tabRoot.Current.ProcessId -ne $ProcessId) { throw 'Header input target process mismatch.' }
    $selection = $tabRoot.GetCurrentPattern([Windows.Automation.SelectionPattern]::Pattern)
    $selected = $selection.Current.GetSelection()[0]
    $buttonCondition = [Windows.Automation.PropertyCondition]::new(
        [Windows.Automation.AutomationElement]::AutomationIdProperty, '4102')
    $hostRoot = [Windows.Automation.AutomationElement]::FromHandle($TabHost)
    $button = $hostRoot.FindFirst([Windows.Automation.TreeScope]::Children, $buttonCondition)
    if ($null -eq $button -or $button.Current.ProcessId -ne $ProcessId) {
        throw 'Could not resolve the isolated new connection button.'
    }
    $buttonHandle = [IntPtr]$button.Current.NativeWindowHandle
    $evidence.probe_before_trace_count = Send-HeaderInputProbe
    $keysBefore = @((Read-TraceEvents $TracePath) | Where-Object kind -eq 'key')
    $evidence.remote_keys_before = $keysBefore.Count
    Set-HeaderUiaFocus $selected $Tabs
    Wait-HeaderInputFocus $Tabs
    Send-HeaderInputTab $false $buttonHandle
    Send-HeaderInputTab $true $Tabs
    Send-HeaderInputTab $true $ViewWindow
    Send-LocalContentBoundaryTab
    Send-HeaderInputTab $false $buttonHandle
    Send-HeaderInputTab $false $ViewWindow
    Start-Sleep -Milliseconds 300
    $keysAfter = @((Read-TraceEvents $TracePath) | Where-Object kind -eq 'key')
    $evidence.remote_keys_after = $keysAfter.Count
    if ($keysAfter.Count -ne $keysBefore.Count) {
        $evidence.unexpected_keys = @($keysAfter | Select-Object -Skip $keysBefore.Count)
        throw 'Local header navigation emitted key events to the loopback host.'
    }
    $evidence.probe_after_trace_count = Send-HeaderInputProbe
    Send-RemoteContentTabProbe
    Test-CapturedTabShortcuts
    Test-HeaderTabShortcuts
    $evidence.passed = $true
    Write-Output 'Verified local header/content-boundary Tab navigation emitted no host keys with control enabled; B probes and a remote-view Tab down/up still reached the dry-run host.'
} catch {
    $evidence.error = $_.Exception.Message
    $evidence.stack = $_.ScriptStackTrace
    throw
} finally {
    $evidence | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath $evidencePath -Encoding UTF8
}
