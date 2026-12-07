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

        $watch.Restart()
        $quit = Send-HostRequest $pipe 'quit-host' -Session $initial.hostSession -TimeoutMs 1000
        if ((Wait-HostOperation $pipe $quit).status -ne 'ok') { throw 'Normal quit did not deliver its own result.' }
        if (!$hostProcess.WaitForExit(2500)) { throw 'Idle or unacknowledged connections delayed shutdown.' }
        $quitMs = $watch.ElapsedMilliseconds
    } finally { $unacknowledged.Dispose() }

    New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
    [ordered]@{status='passed';commandResponseMs=$helloMs;shutdownMs=$quitMs;maximumCommandInstances=4;audioOpened=$false} |
        ConvertTo-Json | Tee-Object -FilePath (Join-Path $OutputDirectory 'command-concurrency.json')
} finally {
    foreach ($stream in $idle) { $stream.Dispose() }
    if (!$hostProcess.HasExited) { Stop-Process -InputObject $hostProcess -Force }
}
