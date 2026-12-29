param(
    [string]$HostExecutable="$PSScriptRoot/../out/build/windows-vs2022/LightHostModern_artefacts/Release/LightHostModern.exe",
    [string]$OutputDirectory='out/audit-integration',
    [switch]$IncludeUi,
    [switch]$IncludeHardware,
    [string]$AsioDevice='',
    [string]$PackageDirectory='',
    [string]$PackageSourceSha=''
)
$ErrorActionPreference='Stop'
$hostPath=(Resolve-Path -LiteralPath $HostExecutable).Path
$output=[IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Path $output -Force|Out-Null
$results=[Collections.Generic.List[object]]::new()
function RunExecutable([string]$Name,[string]$Executable,[string[]]$Arguments=@(),[int]$TimeoutMs=300000) {
    $clock=[Diagnostics.Stopwatch]::StartNew()
    $quoted=@($Arguments|ForEach-Object {'"'+$_.Replace('"','\"')+'"'})
    $process=Start-Process -FilePath $Executable -ArgumentList $quoted -WindowStyle Hidden -PassThru -RedirectStandardOutput (Join-Path $output ($Name+'.log')) -RedirectStandardError (Join-Path $output ($Name+'.error.log'))
    $null=$process.Handle
    if(!$process.WaitForExit($TimeoutMs)){Stop-Process -Id $process.Id -Force;throw "Integration command exceeded its deadline: $Name"}
    $code=$process.ExitCode; $clock.Stop()
    $results.Add(@{test=$Name;passed=($code -eq 0);exitCode=$code;durationMs=$clock.ElapsedMilliseconds})
    $results|ConvertTo-Json -Depth 6|Set-Content (Join-Path $output 'results.json') -Encoding UTF8
    Write-Output "$Name : exit $code ($($clock.ElapsedMilliseconds) ms)"
}
function Run([string]$Script,[string[]]$Arguments=@()) {
    RunExecutable $Script 'powershell' (@('-NoProfile','-ExecutionPolicy','Bypass','-File',(Join-Path $PSScriptRoot $Script))+@($Arguments))
}
Run CheckPowerShellSyntax.ps1
# Preserve the selected host for native tests and the audit's result/log format.
$buildDirectory=[IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../out/build/windows-vs2022'))
$ctest=Get-Command ctest -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty Source
if(!$ctest){
    $cache=Join-Path $buildDirectory 'CMakeCache.txt'
    $entry=Get-Content -LiteralPath $cache | Where-Object {$_ -match '^CMAKE_CTEST_COMMAND:INTERNAL='} | Select-Object -First 1
    if($entry){$ctest=$entry.Substring($entry.IndexOf('=')+1)}
}
if(!$ctest -or !(Test-Path -LiteralPath $ctest)){throw 'Could not find ctest on PATH or in CMakeCache.txt.'}
$previousHost=$env:LIGHTHOST_HOST_EXE
try {
    $env:LIGHTHOST_HOST_EXE=$hostPath
    RunExecutable 'ctest-integration' $ctest @('--test-dir',$buildDirectory,'-C','Release','-L','integration','--output-on-failure','--no-tests=error') 900000
} finally {$env:LIGHTHOST_HOST_EXE=$previousHost}
if($IncludeUi){
    Run ChainAuditUiTests.ps1 @('-EntryPoint',$hostPath,'-ExerciseDeviceModal')
    Run UiLifetimeIntegrationTests.ps1 @('-HostExecutable',$hostPath,'-OutputDirectory',(Join-Path $output 'ui-lifetime'))
    Run VerboseLogUiIntegrationTests.ps1 @('-HostExecutable',$hostPath,'-OutputDirectory',(Join-Path $output 'logs-ui'))
    Run ModernizationUiSmoke.ps1 @('-PayloadDirectory',(Split-Path -Parent $hostPath),'-SimulatedAudio')
}
if($IncludeHardware){
    # Ordinary distributable builds do not patch their CRT imports. Allocation
    # audit is enforced by the instrumented native audio/worker tests; this
    # driver check records the host's actual coverage without claiming it.
    $integrationExe=Join-Path $buildDirectory 'Release/LightHostModernIntegrationTests.exe'
    $previousCallback=$env:LIGHTHOST_CALLBACK_OUTPUT_DIRECTORY
    $previousHost=$env:LIGHTHOST_HOST_EXE
    try {
        $env:LIGHTHOST_CALLBACK_OUTPUT_DIRECTORY=Join-Path $output 'callbacks'
        $env:LIGHTHOST_HOST_EXE=$hostPath
        RunExecutable 'callback-measurement' $integrationExe @('[callback-measurement]')
    } finally {
        $env:LIGHTHOST_CALLBACK_OUTPUT_DIRECTORY=$previousCallback
        $env:LIGHTHOST_HOST_EXE=$previousHost
    }
    $previousHardware=$env:LIGHTHOST_HARDWARE_OUTPUT_DIRECTORY
    $previousHost=$env:LIGHTHOST_HOST_EXE
    try {
        $env:LIGHTHOST_HARDWARE_OUTPUT_DIRECTORY=Join-Path $output 'hardware'
        $env:LIGHTHOST_HOST_EXE=$hostPath
        RunExecutable 'hardware-validation' $integrationExe @('[hardware-validation]')
    } finally {
        $env:LIGHTHOST_HARDWARE_OUTPUT_DIRECTORY=$previousHardware
        $env:LIGHTHOST_HOST_EXE=$previousHost
    }
    $previousAudioBackends=$env:LIGHTHOST_ISOLATED_AUDIO_BACKENDS
    $previousAudioDevice=$env:LIGHTHOST_ISOLATED_AUDIO_ASIO_DEVICE
    $previousAudioOutput=$env:LIGHTHOST_ISOLATED_AUDIO_OUTPUT_DIRECTORY
    $previousHost=$env:LIGHTHOST_HOST_EXE
    try {
        $env:LIGHTHOST_ISOLATED_AUDIO_BACKENDS=if($AsioDevice){'Windows Audio;ASIO'}else{'Windows Audio'}
        $env:LIGHTHOST_ISOLATED_AUDIO_ASIO_DEVICE=$AsioDevice
        $env:LIGHTHOST_ISOLATED_AUDIO_OUTPUT_DIRECTORY=Join-Path $output 'isolated-audio'
        $env:LIGHTHOST_HOST_EXE=$hostPath
        RunExecutable 'isolated-audio' $integrationExe @('[isolated-audio]')
    } finally {
        $env:LIGHTHOST_ISOLATED_AUDIO_BACKENDS=$previousAudioBackends
        $env:LIGHTHOST_ISOLATED_AUDIO_ASIO_DEVICE=$previousAudioDevice
        $env:LIGHTHOST_ISOLATED_AUDIO_OUTPUT_DIRECTORY=$previousAudioOutput
        $env:LIGHTHOST_HOST_EXE=$previousHost
    }
}
if($PackageDirectory){
    if(!$PackageSourceSha){throw 'Provide -PackageSourceSha for package inspection.'}
    Run DistributionInspection.ps1 @('-PackageDirectory',[IO.Path]::GetFullPath($PackageDirectory),'-SourceSha',$PackageSourceSha)
}
if(@($results|Where-Object {!$_.passed}).Count){exit 1}
