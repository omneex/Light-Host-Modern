$ErrorActionPreference = 'Stop'
$config = (Resolve-Path (Join-Path $PSScriptRoot '../../.vsconfig')).Path
$components = @((Get-Content -LiteralPath $config -Raw | ConvertFrom-Json).components)
if (!$components.Count) { throw 'The Visual Studio workload configuration is empty.' }
$installerRoot = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer'
$vswhere = Join-Path $installerRoot 'vswhere.exe'
$instance = @('-latest', '-products', '*', '-version', '[17.0,18.0)')
$vs = & $vswhere @instance -property installationPath
if ($LASTEXITCODE -ne 0 -or !$vs) { throw 'Visual Studio 2022 was not found.' }

$missing = foreach ($component in $components) {
    $installed = & $vswhere @instance -requires $component -property installationPath
    if ($LASTEXITCODE -ne 0 -or $installed -cne $vs) { $component }
}
if ($missing) {
    $arguments = @('modify', '--installPath', ('"{0}"' -f $vs), '--quiet', '--norestart')
    foreach ($component in $missing) { $arguments += @('--add', $component) }
    $process = Start-Process -FilePath (Join-Path $installerRoot 'setup.exe') -ArgumentList $arguments -Wait -PassThru -WindowStyle Hidden
    if ($process.ExitCode -notin @(0, 3010)) { throw "Visual Studio setup failed ($($process.ExitCode))." }
}
$installed = & $vswhere @instance -requires @components -property installationPath
if ($LASTEXITCODE -ne 0 -or $installed -cne $vs) { throw 'The Visual Studio workload is incomplete.' }
$msbuild = Join-Path $vs 'MSBuild/Current/Bin/amd64/MSBuild.exe'
if (!(Test-Path -LiteralPath $msbuild -PathType Leaf)) { throw 'Full x64 Visual Studio MSBuild is missing.' }
Split-Path $msbuild | Out-File $env:GITHUB_PATH -Append -Encoding utf8

Write-Host "Runner image: $env:ImageOS $env:ImageVersion"
& $vswhere @instance -property installationVersion
& $msbuild -nologo -version
if ($LASTEXITCODE -ne 0) { throw 'MSBuild failed.' }
cmake --version
if ($LASTEXITCODE -ne 0) { throw 'CMake failed.' }
dotnet --info
if ($LASTEXITCODE -ne 0) { throw '.NET failed.' }
Get-ChildItem -LiteralPath (Join-Path ${env:ProgramFiles(x86)} 'Windows Kits/10/Include') -Directory | Select-Object -ExpandProperty Name
