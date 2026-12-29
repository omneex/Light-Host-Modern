param(
    [Parameter(Mandatory)][string] $PackageDirectory,
    [string] $BaselineDirectory = '',
    [string] $OutputDirectory = 'out/ui-updater'
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\..\Tests\HostProtocol.ps1"

function Read-Json([string] $Path) { Get-Content -LiteralPath $Path -Raw | ConvertFrom-Json }
function Get-HexHash([string] $Path) {
    (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}
function Test-NoReparseAncestors([string] $Path) {
    for ($parent = [IO.Path]::GetFullPath($Path); $parent; $parent = [IO.Path]::GetDirectoryName($parent)) {
        if ((Test-Path -LiteralPath $parent) -and
            ((Get-Item -LiteralPath $parent -Force).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "Reparse point in path: $parent"
        }
    }
}

$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$packageRoot = [IO.Path]::GetFullPath($PackageDirectory)
$metadata = Read-Json (Join-Path $packageRoot 'release-artifacts.json')
$manifestPath = Join-Path $packageRoot 'update-manifest.json'
$signaturePath = Join-Path $packageRoot 'update-manifest.sig'
$manifest = Read-Json $manifestPath
if (!(Test-Path -LiteralPath $signaturePath -PathType Leaf) -or !(Get-Item -LiteralPath $signaturePath).Length) {
    throw 'The signed portable release must include update-manifest.sig.'
}
$portableArtifacts = @($metadata.artifacts | Where-Object distribution -CEQ 'portable')
if ($metadata.formatVersion -ne 1 -or $portableArtifacts.Count -ne 1) { throw 'Expected one portable release artifact.' }
$artifact = $portableArtifacts[0]
$version = [string]$artifact.version
if ($version -notmatch '^\d+\.\d+\.\d+$') { throw 'The portable version must have three numeric parts.' }
$zipName = "LightHostModern-v$version-Portable.zip"
$signedEntries = @($manifest.artifacts | Where-Object name -CEQ $zipName)
if ($manifest.formatVersion -ne 1 -or $manifest.architecture -cne 'x64' -or $manifest.version -cne $version -or
    $manifest.minimumLauncher -ne 1 -or $manifest.portableInventorySha256 -cnotmatch '^[a-f0-9]{64}$' -or
    $artifact.name -cne $zipName -or $artifact.architecture -cne 'x64' -or $signedEntries.Count -ne 1 -or
    $signedEntries[0].size -ne $artifact.size -or $signedEntries[0].digest -cne $artifact.digest) {
    throw 'The portable ZIP identity and release metadata must match the signed manifest.'
}
$package = Get-Item -LiteralPath (Join-Path $packageRoot $zipName)
if ($package.Length -ne $artifact.size -or ('sha256:' + (Get-HexHash $package.FullName)) -cne $artifact.digest) {
    throw 'The portable ZIP differs from its signed manifest.'
}
if (!(Get-Command winapp -ErrorAction SilentlyContinue)) { throw 'winapp UI automation is required on PATH or in out/tools/winapp-0.6.0/bin.' }

$run = [guid]::NewGuid().ToString('N')
$outputRoot = [IO.Path]::GetFullPath($OutputDirectory)
$work = Join-Path $outputRoot "update-$run"
if (!$work.StartsWith((Join-Path $repo 'out\'), [StringComparison]::OrdinalIgnoreCase)) {
    throw 'The updater test output must be under the repository out directory.'
}
Test-NoReparseAncestors $work
$install = Join-Path $work 'Portable'
$uiRelative = 'WinUI\x64\Release\LightHostModern.WinUI\LightHostModernWinUI.exe'
if ($BaselineDirectory) {
    $baseline = [IO.Path]::GetFullPath($BaselineDirectory)
    Test-NoReparseAncestors $baseline
    $layout = Read-Json (Join-Path $baseline 'portable-layout.json')
    if ($layout.formatVersion -ne 1 -or $layout.launcherVersion -ne 1 -or
        $layout.initial.id -cnotmatch '^\d+\.\d+\.\d+-[a-f0-9]{24}$' -or
        (Test-Path -LiteralPath (Join-Path $baseline 'portable-state-0.json')) -or
        (Test-Path -LiteralPath (Join-Path $baseline 'portable-state-1.json'))) {
        throw 'BaselineDirectory must be a fresh versioned portable with no update state.'
    }
    $sourcePayload = Join-Path $baseline ("versions\" + $layout.initial.id)
    $inventory = Join-Path $sourcePayload 'payload-manifest.json'
    $baselineVersion = [string](Read-Json $inventory).version
    if ((Get-HexHash $inventory) -cne $layout.initial.inventoryHash) { throw 'The portable baseline inventory is invalid.' }
    Test-NoReparseAncestors $sourcePayload
    if (@(Get-ChildItem -LiteralPath $sourcePayload -Force -Recurse | Where-Object {
        $_.Attributes -band [IO.FileAttributes]::ReparsePoint
    }).Count) { throw 'The baseline payload contains a reparse point.' }
    $launcher = Join-Path $baseline 'LightHostModern.exe'
    Test-NoReparseAncestors $launcher
    $payload = Join-Path $install ("versions\" + $layout.initial.id)
} else {
    $baselineVersion = '1.9.9'
    $build = Get-TestBuildDirectory
    $sourcePayload = Join-Path $build 'LightHostModern_artefacts\Release'
    $launcher = Join-Path $sourcePayload 'LightHostModernLauncher.exe'
    $fixtureHelper = Join-Path $build 'test-fixtures\Release\LightHostModernUpdateHelperBaselineFixture.exe'
    Test-NoReparseAncestors $fixtureHelper
    if (!(Test-Path -LiteralPath $fixtureHelper -PathType Leaf)) { throw 'Build the Release baseline helper fixture before running this test.' }
}
if ($baselineVersion -notmatch '^\d+\.\d+\.\d+$' -or [version]$version -le [version]$baselineVersion) {
    throw "The signed portable version ($version) must be newer than the baseline ($baselineVersion)."
}
$payloadFiles = @('LightHostModern.exe', 'LightHostModernScanner.exe', 'LightHostModernWorker.exe', 'LightHostModernUpdateHelper.exe')
$requiredFiles = @($launcher) + @($payloadFiles | ForEach-Object { Join-Path $sourcePayload $_ })
if ($BaselineDirectory) { $requiredFiles += (Join-Path $sourcePayload $uiRelative) }
foreach ($file in $requiredFiles) {
    Test-NoReparseAncestors $file
    if (!(Test-Path -LiteralPath $file -PathType Leaf)) { throw "Missing baseline file: $file" }
}

if ($BaselineDirectory) {
    New-Item -ItemType Directory -Path (Split-Path $payload) -Force | Out-Null
    Copy-Item -LiteralPath $sourcePayload -Destination $payload -Recurse
    Copy-Item -LiteralPath $launcher, (Join-Path $baseline 'portable-layout.json') -Destination $install
} else {
    # The production helper enforces its compiled version. Use the older helper
    # fixture in this disposable layout while retaining its normal trust checks.
    $staging = Join-Path $work 'BaselinePayload'
    New-Item -ItemType Directory -Path $staging -Force | Out-Null
    foreach ($name in $payloadFiles) { Copy-Item -LiteralPath (Join-Path $sourcePayload $name) -Destination $staging }
    & msbuild (Join-Path $repo 'WinUI/LightHostModern.WinUI/LightHostModern.WinUI.vcxproj') -t:StageRuntime -p:Configuration=Release -p:Platform=x64 "-p:RuntimeStage=$staging"
    if ($LASTEXITCODE -ne 0) { throw 'Could not stage the built WinUI runtime for the disposable baseline.' }
    Copy-Item -LiteralPath $fixtureHelper -Destination (Join-Path $staging 'LightHostModernUpdateHelper.exe') -Force
    @{version=$baselineVersion} | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $staging 'release-info.json') -Encoding UTF8

    $items = @(Get-ChildItem -LiteralPath $staging -Force -Recurse | Sort-Object FullName)
    if (@($items | Where-Object { $_.Attributes -band [IO.FileAttributes]::ReparsePoint }).Count) {
        throw 'The staged baseline contains a reparse point.'
    }
    $files = @($items | Where-Object { !$_.PSIsContainer } | ForEach-Object {
        [ordered]@{ path=$_.FullName.Substring($staging.Length + 1).Replace('\','/'); size=$_.Length; sha256=(Get-HexHash $_.FullName) }
    })
    $utf8 = [Text.UTF8Encoding]::new($false)
    $inventory = Join-Path $staging 'payload-manifest.json'
    [IO.File]::WriteAllText($inventory, ([ordered]@{ formatVersion=1; version=$baselineVersion; platform='x64'; files=$files } | ConvertTo-Json -Depth 6), $utf8)
    $inventoryHash = Get-HexHash $inventory
    $id = "$baselineVersion-$($inventoryHash.Substring(0,24))"
    $layout = [ordered]@{ formatVersion=1; launcherVersion=1; initial=[ordered]@{ id=$id; inventoryHash=$inventoryHash } }
    $payload = Join-Path $install ("versions\" + $id)
    New-Item -ItemType Directory -Path (Split-Path $payload) -Force | Out-Null
    Copy-Item -LiteralPath $staging -Destination $payload -Recurse
    Copy-Item -LiteralPath $launcher -Destination (Join-Path $install 'LightHostModern.exe')
    Copy-Item -LiteralPath (Join-Path $staging 'release-info.json') -Destination $install
    [IO.File]::WriteAllText((Join-Path $install 'portable-layout.json'), ($layout | ConvertTo-Json -Depth 4), $utf8)
}
$launcher = Join-Path $install 'LightHostModern.exe'
$profiles = Join-Path $work 'Profiles'
$profileFile = ''
$app = $null

function Wait-Until([string] $Failure, [int] $Seconds, [scriptblock] $Condition) {
    $deadline = [DateTime]::UtcNow.AddSeconds($Seconds)
    do {
        if (& $Condition) { return }
        Start-Sleep -Milliseconds 100
    } while ([DateTime]::UtcNow -lt $deadline)
    throw $Failure
}
function Get-ScenarioHost([string] $ExpectedPayload = '') {
    if (!(Test-Path -LiteralPath $profileFile -PathType Leaf)) { return }
    $info = Read-Json $profileFile
    $process = Get-Process -Id $info.pid -ErrorAction SilentlyContinue
    if (!$process.Path -or !$process.Path.StartsWith($install + '\versions\', [StringComparison]::OrdinalIgnoreCase) -or
        !$process.Path.EndsWith('\LightHostModern.exe', [StringComparison]::OrdinalIgnoreCase) -or
        ($ExpectedPayload -and $process.Path -ine (Join-Path $ExpectedPayload 'LightHostModern.exe'))) { return }
    try { $snapshot = Send-HostRequest $info.pipe 'snapshot' -TimeoutMs 1000 } catch { return }
    if ($snapshot.hostPid -ne $process.Id -or !$snapshot.hostSession) { return }
    if (!$info.audioInitiallySuspended -or $snapshot.audioSelection.processingAvailable -or $snapshot.audioSelection.driverAvailable) {
        throw 'The isolated updater scenario opened an audio device.'
    }
    [pscustomobject]@{ process=$process; pipe=$info.pipe; session=$snapshot.hostSession }
}
function Get-ScenarioUi([string] $Payload) {
    Get-Process -Name LightHostModernWinUI -ErrorAction SilentlyContinue |
        Where-Object { $_.Path -ieq (Join-Path $Payload $uiRelative) -and $_.MainWindowHandle -ne 0 }
}
function Invoke-Ui([string[]] $Arguments) {
    $result = & winapp ui @Arguments -a $app.Id --json
    if ($LASTEXITCODE -ne 0) { throw "winapp ui $Arguments failed: $result" }
    $result | ConvertFrom-Json
}
function Get-PartialTransfers {
    Get-ChildItem -LiteralPath (Join-Path $temp 'Updates') -Recurse -File -Filter '*.partial' -ErrorAction SilentlyContinue
}
function Assert-NoPartialTransfers {
    if (@(Get-PartialTransfers).Count) { throw 'The update left a partial download.' }
}
function Assert-NoDownloadedPackage {
    Assert-NoPartialTransfers
    if (@(Get-ChildItem -LiteralPath (Join-Path $temp 'Updates') -Recurse -File -Filter $zipName -ErrorAction SilentlyContinue).Count) {
        throw 'The cancelled or rejected update left a complete ZIP in the cache.'
    }
}
function Read-Selection {
    Get-ChildItem -LiteralPath $install -Filter 'portable-state-*.json' -File |
        ForEach-Object {
            try { (Read-Json $_.FullName).body | ConvertFrom-Json } catch [IO.IOException] {}
        } |
        Sort-Object sequence -Descending | Select-Object -First 1
}
function Assert-BaselineSelection {
    $selection = Read-Selection
    if ($selection -and ($selection.confirmed.id -cne $layout.initial.id -or $selection.candidate.id)) {
        throw 'The cancelled or rejected update changed the portable selection.'
    }
}
function Start-Update {
    Invoke-Ui @('wait-for', 'NavSettings', '-t', '20000') | Out-Null
    Invoke-Ui @('invoke', 'NavSettings') | Out-Null
    Invoke-Ui @('wait-for', 'InstallUpdate', '-p', 'Name', '--value', 'Update options', '-t', '20000') | Out-Null
    Invoke-Ui @('invoke', 'InstallUpdate') | Out-Null
    try {
        Invoke-Ui @('wait-for', 'Update in app', '-t', '8000') | Out-Null
        Invoke-Ui @('invoke', 'Update in app') | Out-Null
    }
    catch { throw "Could not start Update in app. Check the signed manifest, baseline helper and portable layout. $_" }
}
function Wait-Transfer {
    Invoke-Ui @('wait-for', 'UpdateTransferBytes', '-t', '10000') | Out-Null
    Wait-Until 'No partial download received data.' 5 { Get-PartialTransfers | Where-Object Length -GT 0 }
}
function Assert-SameHost {
    $unchanged = Get-ScenarioHost $payload
    if (!$unchanged -or $unchanged.session -cne $initialHost.session) { throw 'The original host session did not stay active.' }
}
function Stop-Scenario {
    try { $running = Get-ScenarioHost } catch { Write-Warning $_; $running = $null }
    if ($running) {
        try { Send-HostRequest $running.pipe 'quit-host' -Session $running.session -TimeoutMs 5000 | Out-Null } catch { Write-Warning $_ }
        $null = $running.process.WaitForExit(10000)
    }
    # Restrict fallback cleanup to processes running from this unique copy.
    $installedProcesses = { Get-Process | Where-Object {
        $_.Path -and $_.Path.StartsWith($install + '\', [StringComparison]::OrdinalIgnoreCase)
    } }
    Wait-Until 'Processes from the disposable portable are still running.' 10 {
        $remaining = @(& $installedProcesses)
        foreach ($process in $remaining) { Stop-Process -InputObject $process -Force -ErrorAction SilentlyContinue }
        !$remaining.Count
    }
}

$results = [Collections.Generic.List[object]]::new()
function Scenario([string] $Name, [int] $Delay, [bool] $Corrupt, [scriptblock] $Test) {
    $profileName = "update-$Name"
    $profile = Join-Path $profiles $profileName
    $script:profileFile = Join-Path $profile 'profile.json'
    $temp = Join-Path $profile 'Temp'
    $source = Join-Path $temp 'Source'
    New-Item -ItemType Directory -Path $source -Force | Out-Null
    $sourceZip = Join-Path $source $zipName
    try {
        Copy-Item -LiteralPath $package.FullName -Destination $sourceZip
        Copy-Item -LiteralPath $manifestPath, $signaturePath -Destination $source
        if ($Corrupt) {
            $file = [IO.File]::Open($sourceZip, [IO.FileMode]::Open, [IO.FileAccess]::ReadWrite)
            try { $byte = $file.ReadByte(); $file.Position = 0; $file.WriteByte($byte -bxor 1) } finally { $file.Dispose() }
        }
        [ordered]@{
            tag_name = "v$version"; html_url = "https://github.com/omneex/Light-Host-Modern/releases/tag/v$version"
            reportedCurrentVersion = $baselineVersion; localPackage = $sourceZip; chunkDelayMs = $Delay
            assets = @(@{ name = $zipName; size = $artifact.size; digest = $artifact.digest
                browser_download_url = "https://github.com/heide-oficial/Light-Host-Modern/releases/download/v$version/$zipName" })
        } | ConvertTo-Json -Depth 5 | Set-Content -LiteralPath (Join-Path $temp 'update-fixture.json') -Encoding UTF8

        $start = Start-Process -FilePath $launcher -ArgumentList @('--show-ui', "--test-profile=$profileName",
            ('"--profile-root=' + $profiles + '"')) -WorkingDirectory $install -WindowStyle Hidden -PassThru
        if (!$start.WaitForExit(30000) -or $start.ExitCode -ne 0) { throw 'The baseline portable launcher failed.' }
        Wait-Until 'The baseline host did not start.' 30 { Get-ScenarioHost $payload }
        $initialHost = Get-ScenarioHost $payload
        Wait-Until 'The baseline UI did not appear.' 30 { Get-ScenarioUi $payload }
        $script:app = Get-ScenarioUi $payload | Select-Object -First 1
        & $Test
        $results.Add([pscustomobject]@{name=$Name; status='passed'; profile=$profile})
    } catch {
        $results.Add([pscustomobject]@{name=$Name; status='failed'; profile=$profile; error=$_.Exception.Message})
    } finally {
        Stop-Scenario
    }
}

try {
    Scenario 'cancel' 50 $false {
        Start-Update
        Wait-Transfer
        Invoke-Ui @('invoke', 'CancelUpdate') | Out-Null
        Invoke-Ui @('wait-for', 'CancelUpdate', '--gone', '-t', '15000') | Out-Null
        Assert-NoDownloadedPackage
        Assert-SameHost
        Assert-BaselineSelection
    }
    Scenario 'corrupt' 0 $true {
        Start-Update
        Invoke-Ui @('wait-for', 'The package checksum did not match. The download was discarded.', '-t', '45000') | Out-Null
        Assert-NoDownloadedPackage
        Assert-SameHost
        Assert-BaselineSelection
    }
    Scenario 'close-during-transfer' 50 $false {
        Start-Update
        Wait-Transfer
        if (!$app.CloseMainWindow() -or !$app.WaitForExit(20000)) { throw 'The UI did not close during transfer.' }
        Assert-NoDownloadedPackage
        Assert-BaselineSelection
    }
    Scenario 'apply' 0 $false {
        Start-Update
        Wait-Until 'The launcher did not confirm the signed candidate.' 120 {
            $selection = Read-Selection
            $selection.confirmed.inventoryHash -ceq $manifest.portableInventorySha256 -and !$selection.candidate.id -and !$selection.launching
        }
        $selection = Read-Selection
        if ($selection.previous.id -cne $layout.initial.id) { throw 'The previous version was not recorded.' }
        if ($selection.confirmed.id -cnotmatch '^\d+\.\d+\.\d+-[a-f0-9]{24}$') { throw 'The confirmed payload identity is invalid.' }
        $candidate = Join-Path $install ("versions\" + $selection.confirmed.id)
        Wait-Until 'The new host session did not appear.' 45 { Get-ScenarioHost $candidate }
        $restarted = Get-ScenarioHost $candidate
        if ($restarted.session -ceq $initialHost.session -or !$initialHost.process.HasExited -or !$app.HasExited) {
            throw 'The update did not replace the original host and UI session.'
        }
        Wait-Until 'The candidate UI did not reopen.' 30 { Get-ScenarioUi $candidate }
        Wait-Until 'The helper did not report the confirmed update as completed.' 30 {
            Get-ChildItem -LiteralPath (Join-Path $temp 'Updates') -Recurse -File -Filter 'update-result.json' |
                Where-Object { (Read-Json $_.FullName).state -ceq 'completed' }
        }
        Assert-NoPartialTransfers
    }
} finally {
    ConvertTo-Json -InputObject @($results.ToArray()) -Depth 5 |
        Set-Content -LiteralPath (Join-Path $work 'results.json') -Encoding UTF8
}
$results | Format-Table -AutoSize
Write-Host "Updater scenario results: $work"
if (@($results | Where-Object status -EQ 'failed').Count) { exit 1 }
