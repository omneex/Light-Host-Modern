[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$PackageDirectory,
    [Parameter(Mandatory)][ValidatePattern('^[a-f0-9]{40}$')][string]$SourceSha,
    [string]$Publisher = 'omneex',
    [string]$SignerThumbprint,
    [string]$SignerSubject,
    [ValidatePattern('^[1-9][0-9]*$')][string]$OriginatingRunAttempt = $env:GITHUB_RUN_ATTEMPT,
    [switch]$Smoke
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../Utilities/DistributionCommon.ps1')
$root = Resolve-DistributionOutput $PackageDirectory
$version = Get-DistributionVersion
$names = Get-DistributionNames $version
$expectedNames = @($names.installed, $names.portable, 'release-artifacts.json', 'SHA256SUMS.txt')
$actualNames = @(Get-ChildItem -LiteralPath $root -Force | ForEach-Object Name)
Assert-Distribution (!(Compare-Object $expectedNames $actualNames -CaseSensitive)) 'Package directory does not match the exact release asset set.'
$assets = @(Get-DistributionTree $root)
Assert-Distribution ($assets.Count -eq 4) 'Expected four release files.'

$metadataPath = Join-Path $root 'release-artifacts.json'
$metadata = Get-Content -LiteralPath $metadataPath -Raw | ConvertFrom-Json
Assert-Distribution ($metadata.formatVersion -eq 1 -and $metadata.version -ceq $version -and
    $metadata.sourceSha -ceq $SourceSha -and @($metadata.artifacts).Count -eq 2) 'Invalid release artifact metadata.'
if ($env:GITHUB_RUN_ID) {
    Assert-Distribution ($OriginatingRunAttempt -and $metadata.runId -ceq $env:GITHUB_RUN_ID -and
        $metadata.runAttempt -ceq $OriginatingRunAttempt) 'Metadata belongs to a different GitHub Actions run attempt.'
}
$expectedSums = foreach ($distribution in $names.Keys) {
    $name = $names[$distribution]
    $matching = @($metadata.artifacts | Where-Object { $_.name -ceq $name -and $_.distribution -ceq $distribution })
    Assert-Distribution ($matching.Count -eq 1) "Missing or duplicated release artifact metadata for $name"
    $asset = $assets | Where-Object { $_.path -ceq $name }
    $record = $matching[0]
    Assert-Distribution ($record.version -ceq $version -and $record.architecture -ceq 'x64' -and
        $record.size -eq $asset.size -and $record.digest -ceq ('sha256:' + $asset.sha256)) "Release file differs from metadata: $name"
    $asset.sha256 + '  ' + $name
}
$expectedSums = @($expectedSums) + ((Get-DistributionHash $metadataPath) + '  release-artifacts.json')
$actualSums = @(Get-Content -LiteralPath (Join-Path $root 'SHA256SUMS.txt'))
Assert-Distribution (($expectedSums -join "`n") -ceq ($actualSums -join "`n")) 'SHA256SUMS.txt differs from the actual release files.'

function Assert-CandidateSignature([string]$Path) {
    if (!$SignerThumbprint -and !$SignerSubject) { return }
    $signature = Get-AuthenticodeSignature -LiteralPath $Path
    Assert-Distribution ($signature.Status -eq 'Valid' -and $signature.SignatureType -eq 'Authenticode' -and
        $null -ne $signature.TimeStamperCertificate -and
        (!$SignerThumbprint -or $signature.SignerCertificate.Thumbprint -eq $SignerThumbprint) -and
        (!$SignerSubject -or $signature.SignerCertificate.Subject -ceq $SignerSubject)) "Unexpected signer, trust status or timestamp: $Path ($($signature.Status))"
}

$work = Join-Path $distributionRepo ('out/distribution-inspection-' + [guid]::NewGuid().ToString('N'))
$portable = Join-Path $work 'portable'
$admin = Join-Path $work 'admin'
New-Item -ItemType Directory -Path $admin -Force | Out-Null
Write-Host "Distribution inspection logs and extracted files: $work"
Add-Type -AssemblyName System.IO.Compression.FileSystem
$zipPath = Join-Path $root $names.portable
$archive = [IO.Compression.ZipFile]::OpenRead($zipPath)
try {
    $paths = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    foreach ($entry in $archive.Entries) {
        $path = $entry.FullName.Replace('\', '/').TrimEnd('/')
        Assert-Distribution ($path -and $path -notmatch '(^|/)\.{1,2}(/|$)|^/|//|[:*?"<>|]|[. ](/|$)|(^|/)(CON|AUX|PRN|NUL|COM[1-9]|LPT[1-9])(\.|/|$)' -and
            $paths.Add($path)) "Unsafe or duplicate ZIP path: $path"
    }
} finally { $archive.Dispose() }
[IO.Compression.ZipFile]::ExtractToDirectory($zipPath, $portable)
$layout = Get-Content -LiteralPath (Join-Path $portable 'portable-layout.json') -Raw | ConvertFrom-Json
$idPattern = '^' + [regex]::Escape($version) + '-[a-f0-9]{24}$'
Assert-Distribution ($layout.formatVersion -eq 1 -and $layout.launcherVersion -eq 1 -and $layout.initial.id -cmatch $idPattern) 'Unexpected portable layout.'
$payload = Join-Path $portable ('versions/' + $layout.initial.id)
$manifestPath = Join-Path $payload 'payload-manifest.json'
$manifestHash = Get-DistributionHash $manifestPath
Assert-Distribution ($layout.initial.inventoryHash -ceq $manifestHash -and
    $layout.initial.id -ceq ($version + '-' + $manifestHash.Substring(0, 24))) 'Portable layout inventory digest is incorrect.'
$manifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
Assert-Distribution ($manifest.formatVersion -eq 1 -and $manifest.version -ceq $version -and $manifest.platform -ceq 'x64') 'Portable inventory identity is incorrect.'
$payloadFiles = @(Get-DistributionTree $payload | Where-Object { $_.path -cne 'payload-manifest.json' })
Assert-DistributionInventory $manifest.files $payloadFiles
$releaseInfo = Get-Content -LiteralPath (Join-Path $payload 'release-info.json') -Raw | ConvertFrom-Json
Assert-Distribution ($releaseInfo.version -ceq $version -and $releaseInfo.platform -ceq 'x64' -and
    $releaseInfo.sourceSha -ceq $SourceSha -and $releaseInfo.entryPoint -ceq 'LightHostModern.exe' -and
    $releaseInfo.uiSha256 -ceq (Get-DistributionHash (Join-Path $payload "$winUiRuntime/LightHostModernWinUI.exe"))) 'Invalid packaged release-info.json.'
$versionsPrefix = 'versions/' + $layout.initial.id + '/'
foreach ($file in Get-DistributionTree $portable) {
    if ($file.path.StartsWith($versionsPrefix, [StringComparison]::Ordinal) -or $file.path -cin @('portable-layout.json', 'LightHostModern.exe')) { continue }
    Assert-Distribution ($file.path -cin @('LICENSE', 'README.md', 'THIRD-PARTY-NOTICES.txt', 'release-info.json') -or
        $file.path -cmatch '^Licenses/') "Unexpected ZIP entry outside selected payload: $($file.path)"
    Assert-Distribution ($file.sha256 -ceq ($payloadFiles | Where-Object path -CEQ $file.path).sha256) "ZIP root copy differs from payload: $($file.path)"
}
$launcher = Join-Path $portable 'LightHostModern.exe'
Assert-ReleaseExecutable $launcher $version
Assert-CandidateSignature $launcher
foreach ($file in $runtimePrograms) {
    $path = Join-Path $payload $file
    Assert-ReleaseExecutable $path $version
    Assert-CandidateSignature $path
}
foreach ($file in ($runtimeDependencies + @('LICENSE', 'THIRD-PARTY-NOTICES.txt'))) {
    Assert-Distribution ($payloadFiles.path -contains $file) "Required package dependency or notice is missing: $file"
}
$licenseRoot = Join-Path $distributionRepo 'ThirdParty/Licenses'
foreach ($license in Get-DistributionTree $licenseRoot) {
    $included = $payloadFiles | Where-Object path -CEQ ('Licenses/' + $license.path)
    Assert-Distribution ($included.sha256 -ceq $license.sha256) "Incorrect or missing third-party license: $($license.path)"
}
Assert-Distribution ((Get-DistributionHash (Join-Path $payload 'LICENSE')) -ceq (Get-DistributionHash (Join-Path $distributionRepo 'license')) -and
    (Get-DistributionHash (Join-Path $payload 'THIRD-PARTY-NOTICES.txt')) -ceq (Get-DistributionHash (Join-Path $distributionRepo 'THIRD-PARTY-NOTICES.txt'))) 'Incorrect GPL or third-party notices.'

$msiPath = Join-Path $root $names.installed
Assert-CandidateSignature $msiPath
$installer = New-Object -ComObject WindowsInstaller.Installer
try { $package = Read-DistributionMsi $installer $msiPath }
finally { [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($installer) }
Assert-Distribution ($package.ProductVersion -ceq $version -and $package.Manufacturer -ceq $Publisher -and
    $package.files.Count -eq $payloadFiles.Count) 'MSI version, publisher or file count is incorrect.'
Invoke-DistributionMsi @('/a', ('"' + $msiPath + '"'), ('TARGETDIR="' + $admin + '"')) (Join-Path $work 'msi-admin.log')
$msiPayload = Join-Path $admin 'PFiles64/omneex/LightHostModern'
Assert-DistributionInventory $payloadFiles @(Get-DistributionTree $msiPayload)
foreach ($file in $runtimePrograms) { Assert-CandidateSignature (Join-Path $msiPayload $file) }

if ($Smoke) {
    . (Join-Path $PSScriptRoot 'DistributionSmoke.ps1')
    # Keep test preference paths comparable to the normal AppData layout.
    $profileRoot = Join-Path $distributionRepo ('out/smoke-' + [guid]::NewGuid().ToString('N').Substring(0, 12))
    Invoke-DistributionSmoke $launcher $payload (Join-Path $profileRoot 'portable')
    Invoke-DistributionSmoke (Join-Path $msiPayload 'LightHostModern.exe') $msiPayload (Join-Path $profileRoot 'msi')
}
Write-Host 'MSI and portable distributions passed inspection.'
