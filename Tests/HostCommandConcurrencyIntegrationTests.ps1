param([Parameter(Mandatory)][string]$HostExecutable,
      [string]$OutputDirectory = 'out/host-command-concurrency')

$ErrorActionPreference = 'Stop'
. "$PSScriptRoot/HostProtocol.ps1"
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$profileRoot = Join-Path $repo 'out/test-profiles'
$profile = 'command-workers-' + [guid]::NewGuid().ToString('N')
$metadata = Join-Path $profileRoot "$profile/profile.json"
$hostProcess = Start-Process -FilePath $HostExecutable -ArgumentList @(
    "--test-profile=$profile", ('--profile-root="' + $profileRoot + '"'), '--no-audio') -WindowStyle Hidden -PassThru
$idle = [Collections.Generic.List[IO.Pipes.NamedPipeClientStream]]::new()

function Open-CommandPipe([int]$TimeoutMs = 2000) {
    $stream = [IO.Pipes.NamedPipeClientStream]::new('.', $script:pipe.Replace('\\.\pipe\', ''),
        [IO.Pipes.PipeDirection]::InOut, [IO.Pipes.PipeOptions]::Asynchronous)
    try {
        $stream.Connect($TimeoutMs)
        $stream.ReadMode = [IO.Pipes.PipeTransmissionMode]::Message
        return $stream
    } catch { $stream.Dispose(); throw }
}

try {
    $ready = [DateTime]::UtcNow.AddSeconds(20)
    while (!(Test-Path -LiteralPath $metadata)) {
        if ($hostProcess.HasExited -or [DateTime]::UtcNow -ge $ready) { throw 'Isolated host failed to start.' }
        Start-Sleep -Milliseconds 100
    }
    $script:pipe = (Get-Content -LiteralPath $metadata -Raw | ConvertFrom-Json).pipe
    $initial = Send-HostRequest $pipe 'snapshot'
    if ($initial.audioSelection.driverAvailable) { throw 'Isolated profile opened a physical audio device.' }

    $idle.Add((Open-CommandPipe))
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $healthy = Send-HostRequest $pipe 'hello' -TimeoutMs 1000
    $helloMs = $watch.ElapsedMilliseconds
    if ($healthy.status -ne 'ok' -or $healthy.hostSession -ne $initial.hostSession) { throw 'The healthy command failed.' }

    while ($idle.Count -lt 4) { $idle.Add((Open-CommandPipe)) }
    $extra = $null
    try { $extra = Open-CommandPipe 250 }
    catch [TimeoutException] {}
    catch [IO.IOException] { if (($_.Exception.HResult -band 0xffff) -ne 121) { throw } }
    if ($extra) { $extra.Dispose(); throw 'The command listener exceeded four active connections.' }
    $idle[3].Dispose()
    $idle.RemoveAt(3)

    # Receive one normal operation's admission and keep its receipt pending.
    # The second command is admitted on a separate worker after the first one.
    $idle[2].Dispose()
    $idle.RemoveAt(2)
    $unacknowledged = Open-CommandPipe
    try {
        $firstId = [guid]::NewGuid().ToString('N')
        $wire = [Text.Encoding]::UTF8.GetBytes((@{
            version=5; id=$firstId; hostSession=$initial.hostSession; command='set-global-mute'; args=@($true)
        } | ConvertTo-Json -Compress))
        if (!$unacknowledged.WriteAsync($wire, 0, $wire.Length).Wait(1500)) { throw 'First mutation write timed out.' }
        $buffer = [byte[]]::new(4096)
        $read = $unacknowledged.ReadAsync($buffer, 0, $buffer.Length)
        if (!$read.Wait(1500) -or !$unacknowledged.IsMessageComplete) { throw 'First mutation acceptance timed out.' }
        $first = [Text.Encoding]::UTF8.GetString($buffer, 0, $read.Result) | ConvertFrom-Json
        if ($first.status -ne 'operation' -or $first.operationId -ne $firstId) { throw 'First mutation was not accepted.' }
        $second = Send-HostRequest $pipe 'set-global-mute' @($false) -Session $initial.hostSession -TimeoutMs 1000
        if ((Wait-HostOperation $pipe $first).status -ne 'ok' -or (Wait-HostOperation $pipe $second).status -ne 'ok') {
            throw 'Both admitted mutations must complete.'
        }
        $replay = Send-HostRequest $pipe 'set-global-mute' @($true) -Session $initial.hostSession -RequestId $firstId
        if ((Wait-HostOperation $pipe $replay).status -ne 'ok' -or (Send-HostRequest $pipe 'snapshot').globalMuted) {
            throw 'Mutations did not run in admission order or a retry reapplied an earlier mutation.'
        }
        $confirmedStatus = Send-HostRequest $pipe 'operation-status' @($firstId, $initial.hostSession) -TimeoutMs 1000
        if ($confirmedStatus.status -ne 'operation' -or $confirmedStatus.operationState -ne 'completed' -or $confirmedStatus.result.status -ne 'ok') {
            throw 'Confirmed mutation did not expose a terminal operation-status result before quit.'
        }
    } finally { $unacknowledged.Dispose() }

    $quitGraceGate = Join-Path $profileRoot "$profile/hold-quit-grace"
    [IO.File]::WriteAllText($quitGraceGate, '')
    $quitStatusPipe = $null
    try {
        $watch.Restart()
        $quit = Send-HostRequest $pipe 'quit-host' -Session $initial.hostSession -TimeoutMs 1000
        if ($quit.status -ne 'operation') { throw 'Quit command did not return an operation envelope.' }
        while ($true) {
            $candidatePipe = Open-CommandPipe 2000
            $statusWire = [Text.Encoding]::UTF8.GetBytes((@{
                version=5; id=[guid]::NewGuid().ToString('N'); hostSession=$initial.hostSession
                command='operation-status'; args=@($quit.operationId, $initial.hostSession)
            } | ConvertTo-Json -Compress))
            if (!$candidatePipe.WriteAsync($statusWire, 0, $statusWire.Length).Wait(1500)) {
                $candidatePipe.Dispose(); throw 'Quit operation-status write timed out.'
            }
            $stream = [IO.MemoryStream]::new()
            $buffer = [byte[]]::new(16384)
            do {
                $read = $candidatePipe.ReadAsync($buffer, 0, $buffer.Length)
                if (!$read.Wait(1500) -or $read.Result -eq 0) {
                    $stream.Dispose(); $candidatePipe.Dispose(); throw 'Quit operation-status read failed.'
                }
                $stream.Write($buffer, 0, $read.Result)
            } while (!$candidatePipe.IsMessageComplete)
            $quitStatus = [Text.Encoding]::UTF8.GetString($stream.ToArray()) | ConvertFrom-Json
            $stream.Dispose()
            if ($quitStatus.status -eq 'operation' -and $quitStatus.operationState -eq 'completed') {
                if ($quitStatus.result.status -ne 'ok') { $candidatePipe.Dispose(); throw 'Normal quit did not deliver its own result.' }
                $quitStatusPipe = $candidatePipe
                break
            }
            $receipt = [Text.Encoding]::UTF8.GetBytes('received')
            $candidatePipe.WriteAsync($receipt, 0, $receipt.Length).Wait(1000) | Out-Null
            $candidatePipe.Dispose()
            Start-Sleep -Milliseconds 15
        }

        $snapAtQuitGrace = Send-HostRequest $pipe 'snapshot' -TimeoutMs 1000
        if ($snapAtQuitGrace.globalMuted) { throw 'Expected globalMuted to remain false entering quit grace.' }

        $graceReplay = Send-HostRequest $pipe 'set-global-mute' @($true) -Session $initial.hostSession -RequestId $firstId -TimeoutMs 1000
        if ($graceReplay.status -ne 'operation' -or $graceReplay.operationId -ne $firstId -or $graceReplay.operationState -ne 'completed' -or $graceReplay.result.status -ne 'ok') {
            throw 'Quit grace did not return the retained completed result for the duplicate mutation.'
        }
        $snapDuringGrace = Send-HostRequest $pipe 'snapshot' -TimeoutMs 1000
        if ($snapDuringGrace.globalMuted -or $snapDuringGrace.chainVersion -ne $snapAtQuitGrace.chainVersion) {
            throw 'Duplicate mutation executed again during quit grace.'
        }
        $graceConflict = Send-HostRequest $pipe 'set-global-mute' @($false) -Session $initial.hostSession -RequestId $firstId -TimeoutMs 1000
        if ($graceConflict.status -ne 'error' -or $graceConflict.error.code -ne 'request_id_conflict') {
            throw 'Quit grace did not preserve request_id_conflict for mismatched content.'
        }
        $freshId = [guid]::NewGuid().ToString('N')
        $graceFresh = Send-HostRequest $pipe 'set-global-mute' @($true) -Session $initial.hostSession -RequestId $freshId -TimeoutMs 1000
        if ($graceFresh.status -ne 'error' -or $graceFresh.error.code -ne 'shutting_down') {
            throw 'Quit grace did not reject a fresh mutation ID with shutting_down.'
        }
        $freshStatus = Send-HostRequest $pipe 'operation-status' @($freshId, $initial.hostSession) -TimeoutMs 1000
        if ($freshStatus.status -ne 'error' -or $freshStatus.error.code -ne 'operation_unknown') {
            throw 'Fresh mutation ID during quit grace created an operation record.'
        }

        $receipt = [Text.Encoding]::UTF8.GetBytes('received')
        $quitStatusPipe.WriteAsync($receipt, 0, $receipt.Length).Wait(1000) | Out-Null
    } finally {
        Remove-Item -LiteralPath $quitGraceGate -ErrorAction SilentlyContinue
        if ($quitStatusPipe) { $quitStatusPipe.Dispose() }
    }
    if (!$hostProcess.WaitForExit(2500)) { throw 'Idle or unacknowledged connections delayed shutdown.' }
    $quitMs = $watch.ElapsedMilliseconds

    New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
    [ordered]@{status='passed';commandResponseMs=$helloMs;shutdownMs=$quitMs;maximumCommandInstances=4;audioOpened=$false} |
        ConvertTo-Json | Tee-Object -FilePath (Join-Path $OutputDirectory 'command-concurrency.json')
} finally {
    foreach ($stream in $idle) { $stream.Dispose() }
    if (!$hostProcess.HasExited) { Stop-Process -InputObject $hostProcess -Force }
}
