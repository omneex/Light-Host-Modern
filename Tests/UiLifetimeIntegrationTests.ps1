param([Parameter(Mandatory)][string]$HostExecutable,
      [string]$OutputDirectory='out/ui-lifetime',
      [switch]$QuitRequestsOnly,
      [string]$PluginPath='')
$ErrorActionPreference='Stop'
. "$PSScriptRoot/HostProtocol.ps1"
$repo=(Resolve-Path "$PSScriptRoot/..").Path
if (!$PluginPath) { $PluginPath = Join-Path $repo 'out/build/windows-vs2022/scn/LHFixture_artefacts/Release/VST3/LightHostModern Scenario Fixture.vst3' }
$root=Join-Path $repo 'out/test-profiles'
$testProfileName='lifetime-'+[guid]::NewGuid().ToString('N')
$profile=Join-Path $root $testProfileName
New-Item -ItemType Directory -Force -Path $profile,$OutputDirectory | Out-Null
$results=[Collections.Generic.List[object]]::new()
$hostProcess=$null; $uiProcess=$null; $pipe=''; $session=''
$captureGate = Join-Path $profile 'hold-plugin-capture'
Add-Type @'
using System;
using System.Runtime.InteropServices;
using System.Text;
public static class LifetimeWindow {
  [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X; public int Y; }
  public delegate bool EnumCallback(IntPtr window, IntPtr data);
  [DllImport("user32.dll")] static extern bool EnumWindows(EnumCallback callback,IntPtr data);
  [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr window,out uint process);
  [DllImport("user32.dll",CharSet=CharSet.Unicode)] static extern int GetClassName(IntPtr window,StringBuilder name,int count);
  [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr window,uint message,IntPtr wParam,IntPtr lParam);
  [DllImport("user32.dll")] public static extern bool ScreenToClient(IntPtr window, ref POINT point);
  public static void OpenTray(uint process) {
    // Reopen through the real tray notification callback (NIN_BALLOONUSERCLICK).
    // This lifecycle test does not post a Windows notification or try to drive
    // the transient Quick Access popup with a synthetic mouse-down.
    EnumWindows((window,data)=> {
      uint owner; GetWindowThreadProcessId(window,out owner);
      var cls=new StringBuilder(256);GetClassName(window,cls,256);
      if(owner==process && cls.ToString().StartsWith("JUCE"))
        PostMessage(window,1124,IntPtr.Zero,new IntPtr(1029));
      return true;
    },IntPtr.Zero);
  }
  public static void PostClickAtScreenPoint(IntPtr window, int screenX, int screenY) {
    var pt = new POINT { X = screenX, Y = screenY };
    if (ScreenToClient(window, ref pt)) {
      IntPtr lParam = new IntPtr(((pt.Y & 0xFFFF) << 16) | (pt.X & 0xFFFF));
      PostMessage(window, 0x0201, new IntPtr(1), lParam);
      PostMessage(window, 0x0202, IntPtr.Zero, lParam);
    }
  }
  public static void PostKey(IntPtr window, int virtualKey) {
    PostMessage(window, 0x0100, new IntPtr(virtualKey), IntPtr.Zero);
    PostMessage(window, 0x0101, new IntPtr(virtualKey), IntPtr.Zero);
  }
}
'@
function UI([string[]]$Arguments) {
    $result=& winapp ui @Arguments -a $script:uiProcess.Id --json
    if ($LASTEXITCODE -ne 0) { throw "UI command failed: $result" }
    $result | ConvertFrom-Json
}
function Find-Ui {
    $deadline=[DateTime]::UtcNow.AddSeconds(25)
    do {
        $found=Get-CimInstance Win32_Process -Filter "Name='LightHostModernWinUI.exe'" | Where-Object { $_.CommandLine -and $_.CommandLine.Contains("--test-profile=$testProfileName") }
        if ($found) {
            if (@($found).Count -ne 1) { throw 'Duplicate UI processes for one profile.' }
            $script:uiProcess=Get-Process -Id $found.ProcessId
            $null=$script:uiProcess.Handle
            if ($script:uiProcess.MainWindowHandle -ne [IntPtr]::Zero) { break }
        }
        if ([DateTime]::UtcNow -ge $deadline) {
            Get-CimInstance Win32_Process | Where-Object {$_.Name -like '*LightHost*'} | Select-Object ProcessId,ParentProcessId,Name,CommandLine | ConvertTo-Json -Depth 3 | Set-Content (Join-Path $OutputDirectory 'startup-processes.json') -Encoding UTF8
            throw 'Host-launched UI did not become ready.'
        }
        Start-Sleep -Milliseconds 100
    } while ($true)
    if (!$QuitRequestsOnly) { UI @('wait-for','NavDashboard','-t','10000') | Out-Null }
    else {
        $uiDeadline = [DateTime]::UtcNow.AddSeconds(10)
        while (!(Find-TestControl 'RootNavigation') -and [DateTime]::UtcNow -lt $uiDeadline) { Start-Sleep -Milliseconds 100 }
    }
}
function Start-Host {
    $previousGate = $env:LIGHTHOST_SCENARIO_CAPTURE_GATE
    try {
        if ($QuitRequestsOnly) { $env:LIGHTHOST_SCENARIO_CAPTURE_GATE = $captureGate }
        $script:hostProcess=Start-Process -FilePath $HostExecutable -ArgumentList @("--test-profile=$testProfileName","--profile-root=`"$root`"",'--show-ui','--no-audio') -WindowStyle Hidden -PassThru
    } finally {
        $env:LIGHTHOST_SCENARIO_CAPTURE_GATE = $previousGate
    }
    $null=$script:hostProcess.Handle
    $metadata=Join-Path $profile 'profile.json'; $deadline=[DateTime]::UtcNow.AddSeconds(25)
    do {
        $metadataReady=$false; $info=$null
        try { $info=Get-Content -LiteralPath $metadata -Raw | ConvertFrom-Json; $metadataReady=$info.pid -eq $hostProcess.Id -and $info.pipe } catch { }
        if ($metadataReady) { break }
        if ($hostProcess.HasExited -or [DateTime]::UtcNow -ge $deadline) { throw 'Host startup failed.' }
        Start-Sleep -Milliseconds 100
    } while ($true)
    $script:pipe=$info.pipe
    $script:session=(Send-HostRequest $pipe 'hello').hostSession
    Find-Ui
    $snapshot=Send-HostRequest $pipe 'snapshot'
    if ($snapshot.audioSelection.processingAvailable) { throw 'Temporary profile opened audio.' }
}
function Mutate([string]$Command,[object[]]$Arguments=@()) {
    $accepted=Send-HostRequest $pipe $Command $Arguments -Session $session
    $result=Wait-HostOperation $pipe $accepted
    if ($result.status -ne 'ok') { throw ($result | ConvertTo-Json -Depth 6) }
}
function Request-UiClose {
    # Exercise the native close path without a name selector that can also
    # match Settings controls such as "Close to tray".
    $hwnd = Get-TestUiWindowHandle
    if ($hwnd -eq [IntPtr]::Zero -or ![LifetimeWindow]::PostMessage($hwnd, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)) {
        throw 'Cannot request window close'
    }
}
function Close-Ui {
    Request-UiClose
    if (!$uiProcess.WaitForExit(10000)) { throw 'Normal UI close did not exit.' }
    if ($hostProcess.HasExited) { throw 'Close to tray incorrectly stopped the host.' }
    $script:uiProcess=$null
}
function Reopen-Ui {
    [LifetimeWindow]::OpenTray($hostProcess.Id)
    Find-Ui
}
function Sidebar([string]$Expected) {
    UI @('wait-for','BtnPaneToggle','-p','Name','--value',$Expected,'-t','5000') | Out-Null
}
function Scenario([string]$Name,[scriptblock]$Work) {
    & $Work
    $results.Add(@{name=$Name;status='passed'})
    Write-Host "PASS: $Name"
}
function Find-TestControl([string]$Id) {
    $byProcess = [Windows.Automation.PropertyCondition]::new(
        [Windows.Automation.AutomationElement]::ProcessIdProperty, [int]$uiProcess.Id)
    $byId = [Windows.Automation.PropertyCondition]::new(
        [Windows.Automation.AutomationElement]::AutomationIdProperty, $Id)
    $windows = [Windows.Automation.AutomationElement]::RootElement.FindAll(
        [Windows.Automation.TreeScope]::Children, $byProcess)
    for ($i = 0; $i -lt $windows.Count; ++$i) {
        $found = $windows[$i].FindFirst([Windows.Automation.TreeScope]::Descendants, $byId)
        if ($found) { return $found }
    }
    return $null
}
function Get-TestUiWindowHandle {
    $byProcess = [Windows.Automation.PropertyCondition]::new(
        [Windows.Automation.AutomationElement]::ProcessIdProperty, [int]$uiProcess.Id)
    $byId = [Windows.Automation.PropertyCondition]::new(
        [Windows.Automation.AutomationElement]::AutomationIdProperty, 'RootNavigation')
    $windows = [Windows.Automation.AutomationElement]::RootElement.FindAll(
        [Windows.Automation.TreeScope]::Children, $byProcess)
    for ($i = 0; $i -lt $windows.Count; ++$i) {
        if ($windows[$i].FindFirst([Windows.Automation.TreeScope]::Descendants, $byId)) {
            return [IntPtr]$windows[$i].Current.NativeWindowHandle
        }
    }
    return $uiProcess.MainWindowHandle
}
function Wait-CloseNotice([string]$Expected) {
    $deadline = [DateTime]::UtcNow.AddSeconds(8)
    do {
        if ($uiProcess.HasExited) { throw "The UI closed before showing '$Expected'." }
        $notice = Find-TestControl 'NotificationText'
        if ($notice -and $notice.Current.Name -like "*$Expected*") { return }
        Start-Sleep -Milliseconds 100
    } while ([DateTime]::UtcNow -lt $deadline)
    throw "The UI did not show '$Expected'."
}
try {
    if ($QuitRequestsOnly) {
        Add-Type -AssemblyName UIAutomationClient
        Add-Type -AssemblyName UIAutomationTypes
        Start-Host
        Scenario 'Native close-to-tray keeps the host alive' {
            Mutate 'set-close-behavior' @('tray')
            Close-Ui
            Send-HostRequest $pipe 'quit-host' -Session $session | Out-Null
            if (!$hostProcess.WaitForExit(12000)) { throw 'Host did not stop after the test requested shutdown.' }
        }
        Start-Host
        Scenario 'Unexpected UI termination still stops the host' {
            Stop-Process -Id $uiProcess.Id -Force
            if (!$hostProcess.WaitForExit(12000)) { throw 'Host survived forced UI termination.' }
            $script:uiProcess = $null
        }
        Start-Host
        Scenario 'A delayed quit refusal keeps settings frozen until refused, allows subsequent edits, and a delayed confirmation closes cleanly' {
            $fixturePath = (Resolve-Path -LiteralPath $PluginPath).Path
            Mutate 'begin-plugin-scan'
            Mutate 'scan-plugin-path' @($fixturePath)
            $deadline = [DateTime]::UtcNow.AddSeconds(20)
            do {
                $scan = Send-HostRequest $pipe 'plugin-scan-status'
                if ($scan.active) { Start-Sleep -Milliseconds 100 }
            } until (!$scan.active -or [DateTime]::UtcNow -ge $deadline)
            $known = @((Send-HostRequest $pipe 'snapshot').knownPluginList)[0]
            if (!$known.knownId) {
                $details = Send-HostRequest $pipe 'plugin-scan-failures' @(@{scanId=$scan.scanId; revision=$scan.revision; offset=0; limit=10})
                throw ('Could not discover the controlled state capture fixture. ' + ($details | ConvertTo-Json -Depth 8 -Compress))
            }
            Mutate 'add-known-plugin' @($known.knownId)
            Mutate 'set-close-behavior' @('quit')
            Mutate 'flush-session'
            Start-Sleep -Milliseconds 1500
            $id = (Send-HostRequest $pipe 'snapshot').activePlugins[0].instanceId
            $sessionPath = Join-Path $profile 'LightHostModern.settings.session.json'

            $settingsNav = $null
            $deadline = [DateTime]::UtcNow.AddSeconds(10)
            do {
                $uiProcess.Refresh()
                if ($uiProcess.MainWindowHandle -ne [IntPtr]::Zero) {
                    $settingsNav = Find-TestControl 'NavSettings'
                    if ($settingsNav -and $settingsNav.Current.IsEnabled) { break }
                }
                Start-Sleep -Milliseconds 100
            } while ([DateTime]::UtcNow -lt $deadline)
            if (!$settingsNav -or !$settingsNav.Current.IsEnabled) { throw 'The settings navigation item was unavailable.' }
            $navPattern = $null
            if ($settingsNav.TryGetCurrentPattern([Windows.Automation.InvokePattern]::Pattern, [ref]$navPattern)) { $navPattern.Invoke() }
            else { $settingsNav.GetCurrentPattern([Windows.Automation.SelectionItemPattern]::Pattern).Select() }
            $deadline = [DateTime]::UtcNow.AddSeconds(5)
            $vst2Control = $null; $closeControl = $null
            do {
                $vst2Control = Find-TestControl 'EnableVst2'
                $closeControl = Find-TestControl 'CloseToTray'
                if ($vst2Control -and $vst2Control.Current.IsEnabled -and $closeControl -and
                    $closeControl.GetCurrentPattern([Windows.Automation.TogglePattern]::Pattern).Current.ToggleState -eq [Windows.Automation.ToggleState]::Off) {
                    break
                }
                Start-Sleep -Milliseconds 100
            } while ([DateTime]::UtcNow -lt $deadline)
            if (!$vst2Control -or !$vst2Control.Current.IsEnabled -or !$closeControl -or
                $closeControl.GetCurrentPattern([Windows.Automation.TogglePattern]::Pattern).Current.ToggleState -ne [Windows.Automation.ToggleState]::Off) {
                throw 'Settings controls did not synchronize before quit test.'
            }
            $vst2Initial = (Send-HostRequest $pipe 'snapshot').appConfig.vst2RuntimeEnabled
            if ($vst2Initial) { throw 'Expected VST2 setting to start disabled.' }

            $attemptFrozenSettingsEdit = {
                $vst2 = Find-TestControl 'EnableVst2'
                $close = Find-TestControl 'CloseToTray'
                if (!$vst2 -or $vst2.Current.IsEnabled) { throw 'EnableVst2 remained enabled while quit was pending.' }
                if (!$close -or $close.Current.IsEnabled) { throw 'CloseToTray remained enabled while quit was pending.' }
                $toggle = $null
                if ($vst2.TryGetCurrentPattern([Windows.Automation.TogglePattern]::Pattern, [ref]$toggle)) {
                    try {
                        $toggle.Toggle()
                        throw 'TogglePattern succeeded on frozen EnableVst2 control.'
                    } catch [Windows.Automation.ElementNotEnabledException] {}
                }
                $uiHwnd = Get-TestUiWindowHandle
                $rect = $vst2.Current.BoundingRectangle
                if (!$rect.IsEmpty) {
                    [LifetimeWindow]::PostClickAtScreenPoint($uiHwnd, [int]($rect.Left + $rect.Width / 2), [int]($rect.Top + $rect.Height / 2))
                }
                [LifetimeWindow]::PostKey($uiHwnd, 0x20)
                [LifetimeWindow]::PostKey($uiHwnd, 0x0D)
                Request-UiClose
                Request-UiClose
                Start-Sleep -Milliseconds 250
                if ($hostProcess.HasExited -or $uiProcess.HasExited) { throw 'A repeated close or edit tore down a pending quit.' }
            }

            $lock = [IO.File]::Open($sessionPath, [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
            try {
                Mutate 'rename-plugin' @($id, 'Pending during quit')
                New-Item -ItemType File -Path $captureGate | Out-Null
                try {
                    Request-UiClose
                    Wait-CloseNotice 'still processing quit'
                    if (!(Test-Path -LiteralPath ($captureGate + '.entered'))) { throw 'Delayed quit did not reach the plugin state callback.' }
                    & $attemptFrozenSettingsEdit
                } finally { Remove-Item -LiteralPath $captureGate -ErrorAction SilentlyContinue }
                Wait-CloseNotice 'The window remains open'
                if ($hostProcess.HasExited -or $uiProcess.HasExited) { throw 'The quit refusal closed a process.' }
                $afterRefusal = Send-HostRequest $pipe 'snapshot'
                if ($afterRefusal.appConfig.vst2RuntimeEnabled -or $afterRefusal.appConfig.closeBehavior -ne 'quit') {
                    throw 'Settings mutation ran while host quit was pending.'
                }
            } finally { $lock.Dispose() }

            $deadline = [DateTime]::UtcNow.AddSeconds(5)
            do {
                $vst2Control = Find-TestControl 'EnableVst2'
                if ($vst2Control -and $vst2Control.Current.IsEnabled) { break }
                Start-Sleep -Milliseconds 100
            } while ([DateTime]::UtcNow -lt $deadline)
            if (!$vst2Control -or !$vst2Control.Current.IsEnabled) { throw 'EnableVst2 remained disabled after quit refusal.' }
            $vst2Control.GetCurrentPattern([Windows.Automation.TogglePattern]::Pattern).Toggle()
            $deadline = [DateTime]::UtcNow.AddSeconds(5)
            while (!(Send-HostRequest $pipe 'snapshot').appConfig.vst2RuntimeEnabled) {
                if ([DateTime]::UtcNow -ge $deadline) { throw 'Settings edit after quit refusal did not persist.' }
                Start-Sleep -Milliseconds 100
            }

            New-Item -ItemType File -Path $captureGate | Out-Null
            try {
                Request-UiClose
                Wait-CloseNotice 'still processing quit'
                if (!(Test-Path -LiteralPath ($captureGate + '.entered'))) { throw 'Confirmed quit did not reach the plugin state callback.' }
                & $attemptFrozenSettingsEdit
            } finally { Remove-Item -LiteralPath $captureGate -ErrorAction SilentlyContinue }
            if (!$hostProcess.WaitForExit(12000) -or !$uiProcess.WaitForExit(5000)) { throw 'Confirmed quit left a process alive.' }

            [xml]$savedSettings = Get-Content -LiteralPath (Join-Path $profile 'LightHostModern.settings') -Raw
            $savedVst2 = ($savedSettings.PROPERTIES.VALUE | Where-Object name -eq 'enableVst2').val
            $savedClose = ($savedSettings.PROPERTIES.VALUE | Where-Object name -eq 'closeBehavior').val
            if ($savedVst2 -ne '1' -or $savedClose -ne 'quit') {
                throw "Settings on disk did not match post-refusal state (enableVst2=$savedVst2, closeBehavior=$savedClose)."
            }
        }
        return
    }
    Start-Host
    Mutate 'set-close-behavior' @('tray')
    Scenario 'Collapsed default and normal close-to-tray' {
        Sidebar 'Expand sidebar'
        Close-Ui
        Reopen-Ui
        Sidebar 'Expand sidebar'
    }
    Scenario 'Sidebar preference saves from Appearance and applies on reopen' {
        UI @('invoke','NavSettings') | Out-Null
        UI @('scroll-into-view','SidebarOnOpen') | Out-Null
        UI @('invoke','SidebarOnOpen') | Out-Null
        $item=(UI @('search','Expanded')).matches | Where-Object { $_.type -eq 'ListItem' -and $_.name -eq 'Expanded' -and !$_.isOffscreen } | Select-Object -First 1
        if (!$item) { throw 'Expanded sidebar option not found.' }
        UI @('invoke',$item.selector) | Out-Null
        Sidebar 'Expand sidebar'
        Close-Ui
        Reopen-Ui
        Sidebar 'Collapse sidebar'
        UI @('invoke','BtnPaneToggle') | Out-Null
        Sidebar 'Expand sidebar'
        Close-Ui
        Reopen-Ui
        Sidebar 'Collapse sidebar'
    }
    Scenario 'Forced UI termination exits its audio host' {
        # The following restart also enables diagnostic evidence for the close
        # path. It remains exclusively in this test profile.
        Mutate 'set-verbose-logs' @($true)
        Stop-Process -Id $uiProcess.Id -Force
        if (!$hostProcess.WaitForExit(12000)) { throw 'Host survived forced UI termination.' }
        $script:uiProcess=$null
    }
    Scenario 'Full restart preserves Expanded and close-with-quit exits both processes' {
        Start-Host
        Sidebar 'Collapse sidebar'
        UI @('invoke','NavSettings') | Out-Null
        UI @('scroll-into-view','CloseToTray') | Out-Null
        UI @('wait-for','CloseToTray','-p','ToggleState','--value','On','-t','5000') | Out-Null
        UI @('invoke','CloseToTray') | Out-Null
        UI @('wait-for','CloseToTray','-p','ToggleState','--value','Off','-t','5000') | Out-Null
        $deadline=[DateTime]::UtcNow.AddSeconds(5)
        while((Send-HostRequest $pipe snapshot).appConfig.closeBehavior -ne 'quit'){
            if([DateTime]::UtcNow -gt $deadline){throw 'Close preference did not reach the host'}
            Start-Sleep -Milliseconds 100
        }
        if (![LifetimeWindow]::PostMessage($uiProcess.MainWindowHandle, 0x0010, [IntPtr]::Zero, [IntPtr]::Zero)) { throw 'Cannot request window close' }
        $hostExited=$hostProcess.WaitForExit(12000)
        $uiExited=$uiProcess.WaitForExit(5000)
        if (!$hostExited -or !$uiExited) {
            $evidence=[ordered]@{ hostPid=$hostProcess.Id; uiPid=$uiProcess.Id; hostExited=$hostExited; uiExited=$uiExited; profile=$profile }
            try { $evidence.snapshot=Send-HostRequest $pipe snapshot -TimeoutMs 1000 } catch { $evidence.snapshotError=$_.Exception.Message }
            if (!$uiExited) {
                try { $evidence.closeToggle=UI @('search','CloseToTray'); UI @('screenshot','-o',"$OutputDirectory/close-failure.png") | Out-Null } catch { $evidence.uiError=$_.Exception.Message }
            }
            $evidence | ConvertTo-Json -Depth 30 | Set-Content -LiteralPath (Join-Path $OutputDirectory 'close-failure.json') -Encoding UTF8
            throw "Close-with-quit left a process alive (hostExited=$hostExited, uiExited=$uiExited); see close-failure.json."
        }
    }
} catch { $results.Add(@{name='UI lifetime integration';status='failed';error=$_.Exception.Message}); throw }
finally {
    if ($hostProcess -and !$hostProcess.HasExited) {
        try { Send-HostRequest $pipe 'quit-host' -Session $session | Out-Null } catch {}
        if (!$hostProcess.WaitForExit(15000)) { Stop-Process -Id $hostProcess.Id -Force }
    }
    if ($uiProcess -and !$uiProcess.HasExited) { Stop-Process -Id $uiProcess.Id -Force }
    # Startup can fail before Find-Ui assigns the new child to uiProcess.
    Get-CimInstance Win32_Process -Filter "Name='LightHostModernWinUI.exe'" | Where-Object {
        $_.CommandLine -and $_.CommandLine.Contains("--test-profile=$testProfileName")
    } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
    $results | ConvertTo-Json -Depth 5 | Set-Content (Join-Path $OutputDirectory 'results.json') -Encoding UTF8
}
