# Called in the same PowerShell process as native-flutter-home-connect.ps1,
# using its HWND inventory and wait helpers. Actions below use real UIA patterns.
param(
    [Parameter(Mandatory = $true)][int]$ProcessId,
    [Parameter(Mandatory = $true)][IntPtr]$HomeWindow,
    [Parameter(Mandatory = $true)][string]$ArtifactDirectory
)

$ErrorActionPreference = 'Stop'
# PowerShell does not reliably load the managed UIA standard-control proxies.
# Register them explicitly before querying native Tab/TabItem/Button patterns.
Add-Type -AssemblyName UIAutomationClientsideProviders
$clientProviders = [AppDomain]::CurrentDomain.GetAssemblies() | Where-Object {
    $_.GetName().Name -eq 'UIAutomationClientsideProviders'
} | Select-Object -First 1
[Windows.Automation.ClientSettings]::RegisterClientSideProviderAssembly($clientProviders.GetName())
Add-Type -ReferencedAssemblies UIAutomationClient, UIAutomationTypes, WindowsBase @'
using System;
using System.Collections.Generic;
using System.Windows.Automation;

public sealed class SessionTabAutomationEvents : IDisposable {
    public sealed class Record {
        public int Sequence;
        public string Kind;
        public string Name;
        public string ControlType;
    }
    private readonly int processId;
    private readonly AutomationElement root;
    private readonly List<Record> events = new List<Record>();
    private readonly AutomationEventHandler selectedHandler;
    private readonly AutomationFocusChangedEventHandler focusHandler;
    public SessionTabAutomationEvents(int processId, AutomationElement root) {
        this.processId = processId;
        this.root = root;
        selectedHandler = (sender, args) => RecordEvent("selected", sender);
        focusHandler = (sender, args) => RecordEvent("focus", sender);
        Automation.AddAutomationEventHandler(SelectionItemPattern.ElementSelectedEvent,
            root, TreeScope.Subtree, selectedHandler);
        try {
            Automation.AddAutomationFocusChangedEventHandler(focusHandler);
        } catch {
            Automation.RemoveAutomationEventHandler(SelectionItemPattern.ElementSelectedEvent,
                root, selectedHandler);
            throw;
        }
    }
    private void RecordEvent(string kind, object sender) {
        try {
            var element = sender as AutomationElement;
            if (element == null || element.Current.ProcessId != processId) return;
            var info = element.Current;
            if (info.ControlType != ControlType.TabItem &&
                info.ControlType != ControlType.Button) return;
            // Read names only for controls inside the isolated viewer process.
            lock (events) {
                events.Add(new Record { Sequence = events.Count + 1, Kind = kind,
                    Name = info.Name, ControlType = info.ControlType.ProgrammaticName });
            }
        } catch (ElementNotAvailableException) {
            // A destroyed element cannot provide reliable event evidence.
        }
    }
    public Record[] Snapshot() { lock (events) return events.ToArray(); }
    public void Dispose() {
        Automation.RemoveAutomationEventHandler(SelectionItemPattern.ElementSelectedEvent,
            root, selectedHandler);
        Automation.RemoveAutomationFocusChangedEventHandler(focusHandler);
    }
}
'@
$evidencePath = Join-Path $ArtifactDirectory 'flutter-session-tab-accessibility.json'
$evidence = [ordered]@{
    scope = 'Windows Flutter Release loopback; UIA names/events, arrows, native/Flutter boundary Tab traversal and invocation; no screen reader or remote input'
    passed = $false
    steps = @()
}

function Get-TabAutomation {
    $state = [FlutterHomeInput]::FindSessionTabs($ProcessId)
    $root = [Windows.Automation.AutomationElement]::FromHandle($state.Tabs)
    $evidence.root = [ordered]@{
        expected_process_id = $ProcessId
        native_handle = $state.Tabs.ToInt64()
        process_id = $root.Current.ProcessId
        control_type = $root.Current.ControlType.ProgrammaticName
        class_name = $root.Current.ClassName
        name = $root.Current.Name
        patterns = @($root.GetSupportedPatterns() | ForEach-Object { $_.ProgrammaticName })
        children = @($root.FindAll([Windows.Automation.TreeScope]::Children,
            [Windows.Automation.Condition]::TrueCondition) | ForEach-Object {
                [ordered]@{ name = $_.Current.Name; control_type = $_.Current.ControlType.ProgrammaticName }
            })
    }
    if ($root.Current.ProcessId -ne $ProcessId -or
        $root.Current.ControlType -ne [Windows.Automation.ControlType]::Tab) {
        throw 'UIA tab root does not match the isolated Flutter test process.'
    }
    $condition = [Windows.Automation.PropertyCondition]::new(
        [Windows.Automation.AutomationElement]::ControlTypeProperty,
        [Windows.Automation.ControlType]::TabItem)
    $items = @($root.FindAll([Windows.Automation.TreeScope]::Children, $condition))
    return [pscustomobject]@{ State = $state; Root = $root; Items = $items }
}

function Save-TabAutomationSnapshot([string]$Step) {
    $automation = Get-TabAutomation
    $selection = $null
    $hasSelection = $automation.Root.TryGetCurrentPattern(
        [Windows.Automation.SelectionPattern]::Pattern, [ref]$selection)
    $items = @(
        foreach ($item in $automation.Items) {
            $pattern = $null
            $hasPattern = $item.TryGetCurrentPattern(
                [Windows.Automation.SelectionItemPattern]::Pattern, [ref]$pattern)
            [ordered]@{
                name = $item.Current.Name
                process_id = $item.Current.ProcessId
                enabled = $item.Current.IsEnabled
                offscreen = $item.Current.IsOffscreen
                keyboard_focusable = $item.Current.IsKeyboardFocusable
                keyboard_focused = $item.Current.HasKeyboardFocus
                selection_item_pattern = $hasPattern
                selected = if ($hasPattern) { $pattern.Current.IsSelected } else { $null }
            }
        }
    )
    $snapshot = [ordered]@{
        step = $Step
        native_state = $automation.State
        items = $items
        selection_pattern = $hasSelection
        can_select_multiple = if ($hasSelection) { $selection.Current.CanSelectMultiple } else { $null }
        selection_required = if ($hasSelection) { $selection.Current.IsSelectionRequired } else { $null }
        selected_names = @(if ($hasSelection) { $selection.Current.GetSelection() | ForEach-Object { $_.Current.Name } })
    }
    $evidence.steps += $snapshot
    $evidence | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $evidencePath -Encoding UTF8
    return $snapshot
}

function Assert-TabAutomationSnapshot($Snapshot, [string[]]$Captions, [int]$Selected) {
    if (-not $Snapshot.selection_pattern -or $Snapshot.can_select_multiple -or
        -not $Snapshot.selection_required -or $Snapshot.items.Count -ne $Captions.Count) {
        throw "UIA tab selection contract failed at $($Snapshot.step); see $evidencePath."
    }
    for ($index = 0; $index -lt $Captions.Count; ++$index) {
        $item = $Snapshot.items[$index]
        if ($item.name -cne $Captions[$index] -or $item.process_id -ne $ProcessId -or
            -not $item.enabled -or $item.offscreen -or -not $item.selection_item_pattern -or
            $item.selected -ne ($index -eq $Selected)) {
            throw "UIA tab $index name, availability or selected state failed at $($Snapshot.step); see $evidencePath."
        }
    }
    if ($Snapshot.selected_names.Count -ne 1 -or
        $Snapshot.selected_names[0] -cne $Captions[$Selected]) {
        throw "UIA container selection does not match the selected tab at $($Snapshot.step)."
    }
}

function Wait-TabAutomationEvent([string]$Kind, [string]$Name, [int]$After) {
    $deadline = [DateTime]::UtcNow.AddSeconds(3)
    do {
        $matches = @($eventListener.Snapshot() | Where-Object {
            $_.Sequence -gt $After -and $_.Kind -eq $Kind -and $_.Name -ceq $Name
        })
        if ($matches.Count -gt 0) { return }
        Start-Sleep -Milliseconds 50
    } while ([DateTime]::UtcNow -lt $deadline)
    throw "UIA did not emit a $Kind event for '$Name'."
}

function Assert-FocusedTab([int]$Index) {
    $deadline = [DateTime]::UtcNow.AddSeconds(3)
    do {
        $automation = Get-TabAutomation
        if ($automation.Items[$Index].Current.HasKeyboardFocus) { return }
        Start-Sleep -Milliseconds 50
    } while ([DateTime]::UtcNow -lt $deadline)
    $focused = [Windows.Automation.AutomationElement]::FocusedElement
    $evidence.unexpected_focus = [ordered]@{
        process_id = $focused.Current.ProcessId
        class_name = $focused.Current.ClassName
        control_type = $focused.Current.ControlType.ProgrammaticName
    }
    throw "Keyboard focus did not stay on session tab $Index."
}

function Assert-FocusedButton {
    $deadline = [DateTime]::UtcNow.AddSeconds(3)
    while (-not $button.Current.HasKeyboardFocus -and [DateTime]::UtcNow -lt $deadline) {
        Start-Sleep -Milliseconds 50
    }
    if (-not $button.Current.HasKeyboardFocus) {
        throw 'The new connection button did not receive keyboard focus.'
    }
}

function Read-HeaderNavigationTrace {
    $path = Join-Path $ArtifactDirectory 'session-tabs.tsv'
    foreach ($line in Get-Content -LiteralPath $path) {
        $fields = $line.Split("`t")
        if ($fields.Length -ge 7 -and $fields[0] -eq 'runner' -and
            ($fields[1].StartsWith('session-header-') -or
             $fields[1] -eq 'session-content-header-focused')) {
            [pscustomobject]@{
                event = $fields[1]
                window = [long]$fields[4]
                message = [int]$fields[5]
                detail = [int]$fields[6]
            }
        }
    }
}

function Wait-ForContentBoundaryTrace([int]$AfterCount, [int]$ExpectedDetail) {
    $deadline = [DateTime]::UtcNow.AddSeconds(3)
    do {
        $trace = @(
            Read-HeaderNavigationTrace |
                Where-Object event -eq 'session-content-header-focused'
        )
        if ($trace.Count -gt $AfterCount) {
            $entry = $trace[$AfterCount]
            if ($entry.detail -ne $ExpectedDetail) {
                throw "Flutter content boundary trace reported direction $($entry.detail); expected $ExpectedDetail."
            }
            return $entry
        }
        Start-Sleep -Milliseconds 25
    } while ([DateTime]::UtcNow -lt $deadline)
    throw "Runner trace did not confirm Flutter content boundary direction $ExpectedDetail."
}

function Send-HeaderKey([byte]$Key, [switch]$Shift, [switch]$ExpectContent) {
    if ([FlutterHomeInput]::GetForegroundWindow() -ne $before.Host) {
        throw 'The isolated tab host lost foreground before the header key.'
    }
    $focusBefore = [FlutterHomeInput]::FocusedWindow($before.Host)
    $released = $false
    try {
        if ($Shift) { [FlutterHomeInput]::keybd_event(0x10, 0, 0, [UIntPtr]::Zero) }
        [FlutterHomeInput]::keybd_event($Key, 0, 0, [UIntPtr]::Zero)
        Start-Sleep -Milliseconds 40
        if ($Key -eq 0x09) {
            $repeatTarget = [FlutterHomeInput]::FocusedWindow($before.Host)
            if (-not [FlutterHomeInput]::PostMessageW($repeatTarget, 0x0100,
                [IntPtr]0x09, [IntPtr]::new(0x40000001))) {
                throw 'Could not post a header Tab auto-repeat.'
            }
            Start-Sleep -Milliseconds 40
            if ([FlutterHomeInput]::FocusedWindow($before.Host) -ne $repeatTarget) {
                throw 'A repeated header Tab moved focus a second time.'
            }
        }
        if ($ExpectContent -and [FlutterHomeInput]::FocusedWindow($before.Host) -ne $focusBefore) {
            throw 'Header traversal moved into content before the navigation keys were released.'
        }
        [FlutterHomeInput]::keybd_event($Key, 0, 2, [UIntPtr]::Zero)
        $released = $true
        Start-Sleep -Milliseconds 40
        if ($ExpectContent -and $Shift -and
            [FlutterHomeInput]::FocusedWindow($before.Host) -ne $focusBefore) {
            throw 'Header traversal moved into content while Shift was still held.'
        }
    } finally {
        if (-not $released) { [FlutterHomeInput]::keybd_event($Key, 0, 2, [UIntPtr]::Zero) }
        if ($Shift) { [FlutterHomeInput]::keybd_event(0x10, 0, 2, [UIntPtr]::Zero) }
    }
    if ($ExpectContent) {
        $deadline = [DateTime]::UtcNow.AddSeconds(3)
        do {
            $focusAfter = [FlutterHomeInput]::FocusedWindow($before.Host)
            $inContent = [FlutterHomeInput]::IsChild($before.VisibleSessionWindow, $focusAfter)
            if ($inContent) { break }
            Start-Sleep -Milliseconds 50
        } while ([DateTime]::UtcNow -lt $deadline)
        if (-not $inContent) { throw 'Header traversal did not return focus to the selected session content.' }
        $evidence.header_content_returns += [ordered]@{
            shift = $Shift.IsPresent
            focus_before = $focusBefore.ToInt64()
            focus_after = $focusAfter.ToInt64()
            deferred_until_keys_released = $true
        }
    }
}

function Send-ContentBoundaryTab([bool]$Reverse, [IntPtr]$Expected) {
    $focused = [FlutterHomeInput]::FocusedWindow($before.Host)
    if ([FlutterHomeInput]::GetForegroundWindow() -ne $before.Host -or
        -not [FlutterHomeInput]::IsChild($before.VisibleSessionWindow, $focused)) {
        throw 'Content boundary verification must begin in the isolated selected Flutter view.'
    }
    # Allow the method-channel entry notification to apply Flutter focus before
    # sending a new chord. No UIA SetFocus is used to leave the content.
    Start-Sleep -Milliseconds 200
    try {
        if ($Reverse) { [FlutterHomeInput]::keybd_event(0x10, 0, 0, [UIntPtr]::Zero) }
        [FlutterHomeInput]::keybd_event(0x09, 0, 0, [UIntPtr]::Zero)
        Start-Sleep -Milliseconds 60
    } finally {
        [FlutterHomeInput]::keybd_event(0x09, 0, 2, [UIntPtr]::Zero)
        if ($Reverse) { [FlutterHomeInput]::keybd_event(0x10, 0, 2, [UIntPtr]::Zero) }
    }
    $deadline = [DateTime]::UtcNow.AddSeconds(3)
    do {
        $focusAfter = [FlutterHomeInput]::FocusedWindow($before.Host)
        if ($focusAfter -eq $Expected) { break }
        Start-Sleep -Milliseconds 50
    } while ([DateTime]::UtcNow -lt $deadline)
    if ($focusAfter -ne $Expected) {
        throw "Flutter boundary Tab (reverse=$Reverse) did not reach header HWND $Expected; found $focusAfter."
    }
    $state = Wait-ForSelectedSessionTab $before.Selected $before.Count
    if ($state.VisibleSessionWindow -ne $before.VisibleSessionWindow) {
        throw 'Content boundary traversal changed the selected session.'
    }
    $evidence.content_header_returns += [ordered]@{
        reverse = $Reverse
        focus_before = $focused.ToInt64()
        focus_after = $focusAfter.ToInt64()
        selected_session_preserved = $true
    }
}

$before = [FlutterHomeInput]::FindSessionTabs($ProcessId)
$previousForeground = [FlutterHomeInput]::GetForegroundWindow()
$eventListener = $null
try {
    if ($before.Count -ne 2 -or $before.SessionWindows -ne 2 -or
        $before.VisibleSessionWindows -ne 1 -or $before.Selected -lt 0) {
        throw 'UIA verification requires two live tabs and exactly one visible session.'
    }
    if (-not [FlutterHomeInput]::BringToForeground($before.Host)) {
        throw 'Could not foreground the isolated tab host for UIA verification.'
    }
    # TCITEM text is only the expected value. The observed names below come from UIA.
    $captions = @([FlutterHomeInput]::GetTabLabels($before.Tabs))
    if ($captions.Count -ne 2 -or @($captions | Select-Object -Unique).Count -ne 2) {
        throw 'UIA verification requires distinct full tab captions.'
    }
    $initial = Save-TabAutomationSnapshot 'initial'
    Assert-TabAutomationSnapshot $initial $captions $before.Selected
    $otherIndex = ($before.Selected + 1) % $before.Count
    $automation = Get-TabAutomation
    $eventListener = [SessionTabAutomationEvents]::new($ProcessId, $automation.Root)
    $eventStart = $eventListener.Snapshot().Count
    $pattern = $automation.Items[$otherIndex].GetCurrentPattern(
        [Windows.Automation.SelectionItemPattern]::Pattern)
    $pattern.Select()
    $afterOther = Wait-ForSelectedSessionTab $otherIndex $before.Count
    $other = Save-TabAutomationSnapshot 'select_other'
    Assert-TabAutomationSnapshot $other $captions $otherIndex
    if ($afterOther.VisibleSessionWindow -eq $before.VisibleSessionWindow) {
        throw 'UIA changed the selected tab without switching the visible session HWND.'
    }
    Wait-TabAutomationEvent 'selected' $captions[$otherIndex] $eventStart
    $eventStart = $eventListener.Snapshot().Count
    $automation = Get-TabAutomation
    $pattern = $automation.Items[$before.Selected].GetCurrentPattern(
        [Windows.Automation.SelectionItemPattern]::Pattern)
    $pattern.Select()
    $afterBack = Wait-ForSelectedSessionTab $before.Selected $before.Count
    $back = Save-TabAutomationSnapshot 'select_original'
    Assert-TabAutomationSnapshot $back $captions $before.Selected
    if ($afterBack.VisibleSessionWindow -ne $before.VisibleSessionWindow) {
        throw 'UIA did not restore the original visible session HWND.'
    }
    Wait-TabAutomationEvent 'selected' $captions[$before.Selected] $eventStart

    # Force a real focus transition. Select() can itself leave the current tab
    # focused, and SetFocus() on an already-focused item need not emit an event.
    $buttonHandle = [FlutterHomeInput]::GetDlgItem($before.Host, 4102)
    $button = [Windows.Automation.AutomationElement]::FromHandle($buttonHandle)
    if ($button.Current.ProcessId -ne $ProcessId -or
        $button.Current.ControlType -ne [Windows.Automation.ControlType]::Button) {
        throw 'The focus target is not the isolated new connection button.'
    }
    $eventStart = $eventListener.Snapshot().Count
    $button.SetFocus()
    $deadline = [DateTime]::UtcNow.AddSeconds(3)
    while (-not $button.Current.HasKeyboardFocus -and [DateTime]::UtcNow -lt $deadline) {
        Start-Sleep -Milliseconds 50
    }
    if (-not $button.Current.HasKeyboardFocus) {
        throw 'UIA could not focus the new connection button.'
    }
    Wait-TabAutomationEvent 'focus' $button.Current.Name $eventStart
    $automation = Get-TabAutomation
    $eventStart = $eventListener.Snapshot().Count
    $automation.Items[$before.Selected].SetFocus()
    Assert-FocusedTab $before.Selected
    Wait-TabAutomationEvent 'focus' $captions[$before.Selected] $eventStart
    $focusedTab = Save-TabAutomationSnapshot 'focus_tab'
    Assert-TabAutomationSnapshot $focusedTab $captions $before.Selected
    Capture-Window $before.Host (Join-Path $ArtifactDirectory 'flutter-session-tabs-keyboard-focus.png')
    $outKey = if ($otherIndex -lt $before.Selected) { [byte]0x25 } else { [byte]0x27 }
    $backKey = if ($outKey -eq 0x25) { [byte]0x27 } else { [byte]0x25 }
    $eventStart = $eventListener.Snapshot().Count
    Send-HeaderKey $outKey
    $afterArrow = Wait-ForSelectedSessionTab $otherIndex $before.Count
    $arrow = Save-TabAutomationSnapshot 'arrow_other'
    Assert-TabAutomationSnapshot $arrow $captions $otherIndex
    Assert-FocusedTab $otherIndex
    Wait-TabAutomationEvent 'selected' $captions[$otherIndex] $eventStart
    Wait-TabAutomationEvent 'focus' $captions[$otherIndex] $eventStart
    if ($afterArrow.VisibleSessionWindow -ne $afterOther.VisibleSessionWindow) {
        throw 'Arrow navigation did not show the session selected through UIA.'
    }
    $eventStart = $eventListener.Snapshot().Count
    Send-HeaderKey $backKey
    $afterArrowBack = Wait-ForSelectedSessionTab $before.Selected $before.Count
    Assert-FocusedTab $before.Selected
    Wait-TabAutomationEvent 'selected' $captions[$before.Selected] $eventStart
    Wait-TabAutomationEvent 'focus' $captions[$before.Selected] $eventStart
    if ($afterArrowBack.VisibleSessionWindow -ne $before.VisibleSessionWindow) {
        throw 'Arrow navigation did not restore the original session.'
    }
    $arrowBack = Save-TabAutomationSnapshot 'arrow_original'
    Assert-TabAutomationSnapshot $arrowBack $captions $before.Selected

    $evidence.header_content_returns = @()
    $eventStart = $eventListener.Snapshot().Count
    Send-HeaderKey 0x09
    Assert-FocusedButton
    Wait-TabAutomationEvent 'focus' $button.Current.Name $eventStart
    $eventStart = $eventListener.Snapshot().Count
    Send-HeaderKey 0x09 -Shift
    Assert-FocusedTab $before.Selected
    Wait-TabAutomationEvent 'focus' $captions[$before.Selected] $eventStart
    Send-HeaderKey 0x09 -Shift -ExpectContent
    $automation = Get-TabAutomation
    $automation.Items[$before.Selected].SetFocus()
    Assert-FocusedTab $before.Selected
    Send-HeaderKey 0x09
    Assert-FocusedButton
    Send-HeaderKey 0x09 -ExpectContent
    $afterTraversal = Wait-ForSelectedSessionTab $before.Selected $before.Count
    if ($afterTraversal.VisibleSessionWindow -ne $before.VisibleSessionWindow) {
        throw 'Header focus traversal changed the selected session.'
    }
    $headerTraceCount = @(Read-HeaderNavigationTrace).Count
    Send-HeaderKey 0x09
    if (@(Read-HeaderNavigationTrace).Count -ne $headerTraceCount) {
        throw 'An ordinary Tab inside Flutter content was intercepted by header navigation.'
    }
    $evidence.content_tab_not_intercepted = $true

    $invoke = $null
    $hasInvoke = $button.TryGetCurrentPattern(
        [Windows.Automation.InvokePattern]::Pattern, [ref]$invoke)
    $evidence.new_connection = [ordered]@{
        name = $button.Current.Name
        process_id = $button.Current.ProcessId
        control_type = $button.Current.ControlType.ProgrammaticName
        invoke_pattern = $hasInvoke
    }
    $newConnectionName = -join @([char]0x65B0, [char]0x5EFA, [char]0x8FDE, [char]0x63A5)
    if ($button.Current.ProcessId -ne $ProcessId -or
        $button.Current.Name -cne $newConnectionName -or
        $button.Current.ControlType -ne [Windows.Automation.ControlType]::Button -or
        -not $button.Current.IsEnabled -or $button.Current.IsOffscreen -or -not $hasInvoke) {
        throw 'The new connection button is not accessible by name and InvokePattern.'
    }

    # A synchronous WM_ACTIVATE must cancel deferred traversal even if the
    # application regains foreground before its next queued key-up arrives.
    $automation = Get-TabAutomation
    $automation.Items[$before.Selected].SetFocus()
    Assert-FocusedTab $before.Selected
    try {
        [FlutterHomeInput]::keybd_event(0x10, 0, 0, [UIntPtr]::Zero)
        [FlutterHomeInput]::keybd_event(0x09, 0, 0, [UIntPtr]::Zero)
        Start-Sleep -Milliseconds 60
        Assert-FocusedTab $before.Selected
        $invoke.Invoke()
        $deadline = [DateTime]::UtcNow.AddSeconds(3)
        while ([FlutterHomeInput]::GetForegroundWindow() -ne $HomeWindow -and
            [DateTime]::UtcNow -lt $deadline) { Start-Sleep -Milliseconds 50 }
        if ([FlutterHomeInput]::GetForegroundWindow() -ne $HomeWindow) {
            throw 'Could not leave the tab host while deferred traversal was pending.'
        }
        if (-not [FlutterHomeInput]::BringToForeground($before.Host)) {
            throw 'Could not restore the host for deferred traversal cancellation.'
        }
        $button.SetFocus()
        Assert-FocusedButton
    } finally {
        [FlutterHomeInput]::keybd_event(0x09, 0, 2, [UIntPtr]::Zero)
        [FlutterHomeInput]::keybd_event(0x10, 0, 2, [UIntPtr]::Zero)
    }
    Start-Sleep -Milliseconds 100
    Assert-FocusedButton
    $evidence.deferred_focus_cancelled_on_deactivation = $true
    $headerTrace = @(Read-HeaderNavigationTrace)
    $moves = @($headerTrace | Where-Object event -eq 'session-header-navigation')
    $releases = @($headerTrace | Where-Object event -eq 'session-header-keyup-swallowed')
    $contentFocus = @($headerTrace | Where-Object event -eq 'session-header-content-focused')
    if (($moves.detail -join ',') -ne '4102,4101,0,4102,0,0' -or
        $releases.Count -ne 7 -or
        @($releases | Where-Object detail -eq 1).Count -ne 5 -or
        @($releases | Where-Object detail -eq 2).Count -ne 2 -or
        @($releases | Where-Object message -ne 0x0101).Count -ne 0 -or
        $contentFocus.Count -ne 2) {
        throw 'Header navigation trace did not confirm five Tab/two Shift releases and two completed content focus moves.'
    }
    $evidence.header_navigation_trace = $headerTrace
    $evidence.content_header_returns = @()
    # Forward entry must choose Flutter's first control, so Shift+Tab returns
    # directly to New connection. Reverse entry chooses its last control.
    $boundaryStart = @(
        Read-HeaderNavigationTrace |
            Where-Object event -eq 'session-content-header-focused'
    ).Count
    Send-HeaderKey 0x09 -ExpectContent
    Send-ContentBoundaryTab $true $buttonHandle
    Assert-FocusedButton
    $forwardBoundary = Wait-ForContentBoundaryTrace $boundaryStart 1
    $boundaryStart++
    $automation = Get-TabAutomation
    $automation.Items[$before.Selected].SetFocus()
    Assert-FocusedTab $before.Selected
    Send-HeaderKey 0x09 -Shift -ExpectContent
    Send-ContentBoundaryTab $false $before.Tabs
    Assert-FocusedTab $before.Selected
    $reverseBoundary = Wait-ForContentBoundaryTrace $boundaryStart 0
    $boundaryTrace = @($forwardBoundary, $reverseBoundary)
    if (($boundaryTrace.detail -join ',') -ne '1,0') {
        throw 'Runner trace did not confirm both Flutter content boundary directions.'
    }
    $evidence.content_boundary_trace = $boundaryTrace
    $evidence.content_boundary_traversal_verified = $true
    $invoke.Invoke()
    $deadline = [DateTime]::UtcNow.AddSeconds(3)
    while (([FlutterHomeInput]::GetForegroundWindow() -ne $HomeWindow -or
        -not [FlutterHomeInput]::IsWindowVisible($HomeWindow)) -and
        [DateTime]::UtcNow -lt $deadline) {
        Start-Sleep -Milliseconds 50
    }
    if ([FlutterHomeInput]::GetForegroundWindow() -ne $HomeWindow -or
        -not [FlutterHomeInput]::IsWindowVisible($HomeWindow)) {
        throw 'UIA Invoke did not bring the home window to the foreground.'
    }
    $afterInvoke = Wait-ForSelectedSessionTab $before.Selected $before.Count
    if ($afterInvoke.VisibleSessionWindow -ne $before.VisibleSessionWindow) {
        throw 'UIA new connection changed the retained session window.'
    }
    $evidence.new_connection.home_foreground = $true
    $evidence.new_connection.retained_sessions = $afterInvoke
    if (-not [FlutterHomeInput]::BringToForeground($before.Host)) {
        throw 'Could not return to the session host after UIA new connection.'
    }
    $returned = Save-TabAutomationSnapshot 'return_from_home'
    Assert-TabAutomationSnapshot $returned $captions $before.Selected
    $evidence.passed = $true
    Write-Output 'Verified UIA names/events, Select()/arrow round-trips, header Tab/Shift+Tab traversal, both Flutter content-boundary returns, deferred content focus until releases, deactivation cancellation, content Tab pass-through, and new connection focus/Invoke().'
} catch {
    $evidence.error = $_.Exception.Message
    throw
} finally {
    if ($null -ne $eventListener) {
        $eventListener.Dispose()
        $evidence.events = @($eventListener.Snapshot())
    }
    $evidence | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath $evidencePath -Encoding UTF8
    if ($previousForeground -ne [IntPtr]::Zero) {
        [void][FlutterHomeInput]::BringToForeground($previousForeground)
    }
}
