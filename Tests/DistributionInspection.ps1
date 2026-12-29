[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$PackageDirectory,
    [Parameter(Mandatory)][ValidatePattern('^[a-f0-9]{40}$')][string]$SourceSha,
    [string]$Stage,
    [string]$StageInventory,
    [string]$Publisher = 'omneex',
    [string]$SignerThumbprint,
    [string]$SignerSubject,
    [ValidateSet('signed', 'unsigned')][string]$SigningStatus = 'unsigned',
    [ValidatePattern('^[1-9][0-9]*$')][string]$OriginatingRunAttempt = $env:GITHUB_RUN_ATTEMPT,
    [switch]$Smoke
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../Utilities/DistributionCommon.ps1')
$SigningStatus = $SigningStatus.ToLowerInvariant()
if ($SigningStatus -eq 'signed') {
    Assert-Distribution ($SignerThumbprint -or $SignerSubject) 'Provide the expected Authenticode signer for signed packages.'
} else {
    Assert-Distribution (!$SignerThumbprint -and !$SignerSubject) 'Specify -SigningStatus signed when providing an expected signer.'
}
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
    $metadata.sourceSha -ceq $SourceSha -and $metadata.signingStatus -ceq $SigningStatus -and
    @($metadata.artifacts).Count -eq 2) 'Invalid release artifact metadata.'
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
    $signature = Get-AuthenticodeSignature -LiteralPath $Path
    if ($SigningStatus -eq 'unsigned') {
        Assert-Distribution ($signature.Status -eq 'NotSigned') "Expected an unsigned release file: $Path ($($signature.Status))"
        return
    }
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
Assert-Distribution (!($Stage -and $StageInventory)) 'Choose -Stage or -StageInventory as the expected payload source.'
$noticePath = Join-Path $portable $distributionSigningNotice
$notice = @(Get-Content -LiteralPath $noticePath)
Assert-Distribution ($notice.Count -eq 1 -and $notice[0] -ceq (Get-DistributionSigningNotice $SigningStatus)) 'Package signing notice differs from the expected signing status.'
$payloadFiles = @(Get-StageInventory $portable $version -Packaged)
$runtimeFiles = @($payloadFiles | Where-Object path -CNE $distributionSigningNotice)
if ($Stage) {
    $stageFiles = @(Get-StageInventory (Resolve-DistributionOutput $Stage) $version)
    Assert-DistributionInventory $stageFiles $runtimeFiles
}
if ($StageInventory) {
    $record = Read-StageInventory (Resolve-DistributionOutput $StageInventory) $version $SourceSha
    Assert-DistributionInventory $record.files $runtimeFiles
}
foreach ($file in $runtimePrograms) { Assert-CandidateSignature (Join-Path $portable $file) }
$licenseRoot = Join-Path $distributionRepo 'ThirdParty/Licenses'
foreach ($license in Get-DistributionTree $licenseRoot) {
    $included = $payloadFiles | Where-Object path -CEQ ('Licenses/' + $license.path)
    Assert-Distribution ($included.sha256 -ceq $license.sha256) "Incorrect or missing third-party license: $($license.path)"
}
Assert-Distribution ((Get-DistributionHash (Join-Path $portable 'LICENSE')) -ceq (Get-DistributionHash (Join-Path $distributionRepo 'license')) -and
    (Get-DistributionHash (Join-Path $portable 'THIRD-PARTY-NOTICES.txt')) -ceq (Get-DistributionHash (Join-Path $distributionRepo 'THIRD-PARTY-NOTICES.txt'))) 'Incorrect GPL or third-party notices.'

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
    Invoke-DistributionSmoke $portable (Join-Path $profileRoot 'portable')
    Invoke-DistributionSmoke $msiPayload (Join-Path $profileRoot 'msi')
}
Write-Host 'MSI and portable distributions passed inspection.'
