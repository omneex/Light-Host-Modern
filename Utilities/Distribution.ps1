[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidateSet('RecordStage', 'VerifyStage', 'Build', 'Finalize')][string]$Mode,
    [string]$Stage,
    [Parameter(Mandatory)][string]$OutputDirectory,
    [Parameter(Mandatory)][ValidatePattern('^[a-f0-9]{40}$')][string]$SourceSha,
    [ValidatePattern('^[A-Za-z0-9 .,_-]+$')][string]$Publisher = 'omneex'
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'DistributionCommon.ps1')
$version = Get-DistributionVersion
$output = Resolve-DistributionOutput $OutputDirectory
$names = Get-DistributionNames $version
$msi = Join-Path $output $names.installed
$zip = Join-Path $output $names.portable
if ($Mode -ne 'Finalize') {
    Assert-Distribution (![string]::IsNullOrWhiteSpace($Stage)) 'Provide the staged runtime directory with -Stage.'
    $stageRoot = Resolve-DistributionOutput $Stage
    Assert-Distribution (!$output.StartsWith($stageRoot + '\', [StringComparison]::OrdinalIgnoreCase) -and
        !$stageRoot.StartsWith($output + '\', [StringComparison]::OrdinalIgnoreCase) -and $stageRoot -ine $output) 'Stage and output must be separate directories.'
    $files = @(Get-StageInventory $stageRoot $version)
}

switch ($Mode) {
    'RecordStage' {
        New-Item -ItemType Directory -Path $output -Force | Out-Null
        Write-DistributionJson (Join-Path $output 'stage-inventory.json') ([ordered]@{
            formatVersion = 1; sourceSha = $SourceSha; version = $version; architecture = 'x64'; files = $files
        })
    }
    'VerifyStage' {
        $record = Get-Content -LiteralPath (Join-Path $output 'stage-inventory.json') -Raw | ConvertFrom-Json
        Assert-Distribution ($record.formatVersion -eq 1 -and $record.sourceSha -ceq $SourceSha -and $record.version -ceq $version -and
            $record.architecture -ceq 'x64') 'Transferred stage identity is incorrect.'
        Assert-DistributionInventory $record.files $files
        $expectedSigningPaths = @($files | Where-Object { $_.firstParty } | ForEach-Object path)
        $recordedSigningPaths = @($record.files | Where-Object { $_.firstParty -eq $true } | ForEach-Object path)
        Assert-Distribution (!(Compare-Object $expectedSigningPaths $recordedSigningPaths -CaseSensitive)) 'Transferred stage first-party signing list is incorrect.'
    }
    'Build' {
        . (Join-Path $PSScriptRoot 'Portable Layout.ps1')
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        New-Item -ItemType Directory -Path $output -Force | Out-Null
        Assert-Distribution (@(Get-ChildItem -LiteralPath $output -Force).Count -eq 0) 'Use an empty package output directory.'
        $work = Join-Path $distributionRepo ('out/distribution-build-' + [guid]::NewGuid().ToString('N'))
        $payload = Join-Path $work 'payload'
        New-Item -ItemType Directory -Path $payload -Force | Out-Null
        foreach ($file in $files) {
            if ($file.path -ceq $portableLauncher) { continue }
            $destination = Join-Path $payload $file.path
            [IO.Directory]::CreateDirectory((Split-Path -Parent $destination)) | Out-Null
            Copy-Item -LiteralPath (Join-Path $stageRoot $file.path) -Destination $destination
        }
        Write-DistributionJson (Join-Path $payload 'release-info.json') ([ordered]@{
            name = 'LightHostModern'; version = $version; platform = 'x64'; configuration = 'Release'
            entryPoint = 'LightHostModern.exe'; sourceSha = $SourceSha
            uiSha256 = Get-DistributionHash (Join-Path $payload "$winUiRuntime/LightHostModernWinUI.exe")
        })
        # Keep ProductCode stable across rebuilds of the same version. WiX assigns each MSI its own PackageCode.
        $sha = [Security.Cryptography.SHA256]::Create()
        try {
            $uuid = $sha.ComputeHash([Text.Encoding]::UTF8.GetBytes("$msiUpgradeCode/$version"))
            $uuid[7] = ($uuid[7] -band 0x0f) -bor 0x80
            $uuid[8] = ($uuid[8] -band 0x3f) -bor 0x80
            $productCode = [guid]::new([byte[]]($uuid[0..15])).ToString('B').ToUpperInvariant()
        } finally { $sha.Dispose() }
        $licenseRtf = Join-Path $work 'license.rtf'
        $licenseText = [IO.File]::ReadAllText((Join-Path $payload 'LICENSE'))
        $licenseText = $licenseText.Replace('\', '\\').Replace('{', '\{').Replace('}', '\}')
        $licenseRtfText = '{\rtf1\ansi{\fonttbl{\f0 Segoe UI;}}\fs19 ' + ($licenseText -replace '\r?\n', '\par ') + '}'
        [IO.File]::WriteAllText($licenseRtf, $licenseRtfText, [Text.Encoding]::ASCII)

        $project = Join-Path $distributionRepo 'Installer/LightHostModern.wixproj'
        $buildArgs = @($project, '-restore', '-t:Build', '-p:Configuration=Release', '-p:Platform=x64',
            "-p:RuntimePayload=$payload", "-p:Publisher=$Publisher", "-p:LicenseRtf=$licenseRtf", "-p:ProductVersion=$version", "-p:ProductCode=$productCode",
            "-p:OutputPath=$(Join-Path $work 'msi')", "-p:BaseIntermediateOutputPath=$(Join-Path $work 'obj')/",
            "-bl:$(Join-Path $work 'wix.binlog')")
        & msbuild.exe @buildArgs
        Assert-Distribution ($LASTEXITCODE -eq 0) "WiX build failed. See $work\wix.binlog"
        Copy-Item -LiteralPath (Join-Path $work "msi/$($names.installed)") -Destination $msi

        $portable = Join-Path $work 'portable'
        $null = New-VersionedPortable $payload $portable (Join-Path $stageRoot $portableLauncher)
        [IO.Compression.ZipFile]::CreateFromDirectory($portable, $zip, [IO.Compression.CompressionLevel]::Optimal, $false)
    }
    'Finalize' {
        $artifacts = foreach ($distribution in $names.Keys) {
            $name = $names[$distribution]
            $artifact = Get-Item -LiteralPath (Join-Path $output $name)
            [ordered]@{
                name = $name; version = $version; architecture = 'x64'; distribution = $distribution
                size = $artifact.Length; digest = 'sha256:' + (Get-DistributionHash $artifact.FullName)
            }
        }
        $metadataPath = Join-Path $output 'release-artifacts.json'
        $metadata = [ordered]@{ formatVersion = 1; sourceSha = $SourceSha; version = $version; artifacts = @($artifacts) }
        if ($env:GITHUB_RUN_ID) {
            $metadata['runId'] = $env:GITHUB_RUN_ID
            $metadata['runAttempt'] = $env:GITHUB_RUN_ATTEMPT
        }
        Write-DistributionJson $metadataPath $metadata
        $checksums = @($artifacts | ForEach-Object { $_.digest.Substring(7) + '  ' + $_.name })
        $checksums += (Get-DistributionHash $metadataPath) + '  release-artifacts.json'
        [IO.File]::WriteAllLines((Join-Path $output 'SHA256SUMS.txt'), [string[]]$checksums, [Text.UTF8Encoding]::new($false))
    }
}
