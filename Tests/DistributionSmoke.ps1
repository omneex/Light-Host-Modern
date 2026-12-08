. (Join-Path $PSScriptRoot 'HostProtocol.ps1')

function Invoke-DistributionSmoke([string]$LaunchExe, [string]$Runtime, [string]$ProfileRoot) {
    $expectedHost = Join-Path $Runtime 'LightHostModern.exe'
    $expectedUi = Join-Path $Runtime "$winUiRuntime/LightHostModernWinUI.exe"
    $profile = 'distribution-' + [guid]::NewGuid().ToString('N')
    $profileDir = Join-Path $ProfileRoot $profile
    New-Item -ItemType Directory -Path $ProfileRoot -Force | Out-Null
    $stateFile = Join-Path $profileDir 'profile.json'
    $sessionFile = Join-Path $profileDir 'LightHostModern.settings.session.json'
    $portableLaunch = $LaunchExe -ine $expectedHost
    $expectedProfile = 'Package smoke ' + $profile
    $expectedProfileId = $null

    # Start twice with one isolated profile to prove the packaged host saves and restores its session.
    foreach ($pass in 1, 2) {
        if ($pass -eq 2) { Remove-Item -LiteralPath $stateFile }
        $launch = Start-Process -FilePath $LaunchExe -WorkingDirectory (Split-Path $LaunchExe -Parent) -ArgumentList @(
            "--test-profile=$profile", ('--profile-root="' + $ProfileRoot + '"'), '--no-audio', '--show-ui') -WindowStyle Hidden -PassThru
        $hostProcess = $null
        $uiProcess = $null
        $info = $null
        $session = ''
        try {
            $null = $launch.Handle
            $deadline = [DateTime]::UtcNow.AddSeconds(60)
            do {
                if ($launch.HasExited -and (!$portableLaunch -or $launch.ExitCode -ne 0)) {
                    throw "Package entry point exited with $($launch.ExitCode) before startup."
                }
                if (!$hostProcess -and (Test-Path -LiteralPath $stateFile)) {
                    try { $info = Get-Content -LiteralPath $stateFile -Raw | ConvertFrom-Json } catch { continue }
                    if ($info.profile -ceq $profile -and $info.pid -gt 0 -and
                        $info.pipe -like '\\.\pipe\LightHostModern-profile-*' -and $info.audioInitiallySuspended -eq $true) {
                        $processInfo = Get-CimInstance Win32_Process -Filter ('ProcessId=' + [int]$info.pid)
                        if ($processInfo.ExecutablePath -ieq $expectedHost -and $processInfo.CommandLine.Contains("--test-profile=$profile")) {
                            $hostProcess = Get-Process -Id $info.pid
                            $null = $hostProcess.Handle
                        }
                    }
                }
                if ($hostProcess -and !$uiProcess) {
                    $uiInfo = Get-CimInstance Win32_Process -Filter ('ParentProcessId=' + $hostProcess.Id) |
                        Where-Object { $_.ExecutablePath -ieq $expectedUi -and $_.CommandLine.Contains("--test-profile=$profile") }
                    if ($uiInfo) {
                        $uiProcess = Get-Process -Id $uiInfo.ProcessId
                        $null = $uiProcess.Handle
                    }
                }
                if ($uiProcess) {
                    $uiProcess.Refresh()
                    Assert-Distribution (!$uiProcess.HasExited) 'Packaged WinUI process stopped before its window was ready.'
                    if ($uiProcess.MainWindowHandle -ne [IntPtr]::Zero) { break }
                }
                Start-Sleep -Milliseconds 200
            } while ([DateTime]::UtcNow -lt $deadline)

            Assert-Distribution ($uiProcess -and $uiProcess.MainWindowHandle -ne [IntPtr]::Zero) "Packaged WinUI did not create its window. See $profileDir"
            $snapshot = Send-HostRequest $info.pipe snapshot
            $session = $snapshot.hostSession
            Assert-Distribution ($session -and $snapshot.status -eq 'online' -and $snapshot.hostPid -eq $hostProcess.Id -and
                $snapshot.hostExecutable -ieq $expectedHost -and $snapshot.diagnostics.recoveryState -eq 'suspended') 'Packaged host IPC did not match the isolated host process.'
            if ($portableLaunch) {
                Assert-Distribution ($launch.WaitForExit(15000) -and $launch.ExitCode -eq 0) 'Portable launcher did not confirm startup.'
            }
            if ($pass -eq 1) {
                $request = @{ action = 'create'; name = $expectedProfile; includeAudio = $false
                    profileId = $snapshot.operating.activeProfile; generation = $snapshot.operating.generation; revision = [string]$snapshot.chainVersion }
                $accepted = Send-HostRequest $info.pipe 'operating-command' @($request) -Session $session
                $result = Wait-HostOperation $info.pipe $accepted -TimeoutMs 15000
                Assert-Distribution ($result.status -eq 'ok') 'Failed to change the isolated operating profile.'
                $expectedProfileId = (Send-HostRequest $info.pipe snapshot).operating.activeProfile
                Assert-Distribution ($expectedProfileId -and $expectedProfileId -ne $snapshot.operating.activeProfile) 'New profile did not become active.'
                $accepted = Send-HostRequest $info.pipe 'flush-session' -Session $session
                $result = Wait-HostOperation $info.pipe $accepted -TimeoutMs 15000
                Assert-Distribution ($result.status -eq 'ok' -and (Test-Path -LiteralPath $sessionFile -PathType Leaf)) 'Isolated session did not persist to disk.'
            } else {
                Assert-Distribution ($snapshot.operating.activeProfile -ceq $expectedProfileId) 'Packaged host did not restore the isolated operating profile.'
            }
            $quit = Send-HostRequest $info.pipe 'quit-host' -Session $session
            $hostExited = $hostProcess.WaitForExit(15000)
            $uiExited = $uiProcess.WaitForExit(15000)
            $hostCode = if ($hostExited) { $hostProcess.ExitCode } else { 'still running' }
            $uiCode = if ($uiExited) { $uiProcess.ExitCode } else { 'still running' }
            Assert-Distribution ($hostExited -and $uiExited -and $hostCode -eq 0 -and $uiCode -eq 0) (
                "Packaged shutdown failed on pass $pass (host $hostCode, WinUI $uiCode, quit $($quit.status)). See $profileDir")
        } finally {
            # These handles represent only processes started by this run or matched by executable and profile.
            foreach ($process in $uiProcess, $hostProcess, $launch) {
                if ($process) {
                    try {
                        if (!$process.HasExited) { $process.Kill(); $null = $process.WaitForExit(5000) }
                    } finally { $process.Dispose() }
                }
            }
        }
    }
    Write-Host "Packaged application launched and restored its isolated session: $LaunchExe"
}
