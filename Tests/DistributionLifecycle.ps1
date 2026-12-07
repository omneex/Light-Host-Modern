[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$CurrentMsi,
    [string]$PreviousMsi,
    [Parameter(Mandatory)][string]$DisposableComputerName,
    [string]$OutputDirectory = 'out/msi-lifecycle'
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../Utilities/DistributionCommon.ps1')
. (Join-Path $PSScriptRoot 'DistributionSmoke.ps1')
Assert-Distribution ($env:COMPUTERNAME -ieq $DisposableComputerName -and [Environment]::Is64BitProcess) 'Provide the exact disposable Windows computer name and use 64-bit PowerShell.'
$principal = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
Assert-Distribution ($principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) 'The disposable Windows machine test requires an elevated process.'
$output = Resolve-DistributionOutput $OutputDirectory
New-Item -ItemType Directory -Path $output -Force | Out-Null
Assert-Distribution (@(Get-ChildItem -LiteralPath $output -Force).Count -eq 0) 'Choose a new lifecycle evidence directory.'
$installRoot = Join-Path $env:ProgramFiles 'omneex/LightHostModern'
$shortcut = Join-Path ([Environment]::GetFolderPath('CommonPrograms')) 'LightHostModern (omneex).lnk'
$userData = Join-Path $env:APPDATA 'LightHostModern'
Assert-Distribution (!(Test-Path -LiteralPath $installRoot) -and !(Test-Path -LiteralPath $shortcut) -and
    !(Test-Path -LiteralPath $userData)) 'Use a disposable Windows account and machine with no existing installation, shortcuts or user data.'

function Assert-Installed($Package) {
    Assert-Distribution ($installer.ProductState($Package.ProductCode) -eq 5 -and
        $installer.ProductInfo($Package.ProductCode, 'VersionString') -ceq $Package.ProductVersion) 'Installed registration differs from the package.'
    foreach ($file in $runtimePrograms) {
        Assert-ReleaseExecutable (Join-Path $installRoot $file) $Package.ProductVersion
    }
    Assert-Distribution (Test-Path -LiteralPath $shortcut -PathType Leaf) 'Start menu shortcut is missing.'
    $shortcutTarget = $installer.ShortcutTarget($shortcut)
    try {
        Assert-Distribution ($shortcutTarget.StringData(1) -eq $Package.ProductCode -and
            $shortcutTarget.StringData(2) -ceq 'Runtime') 'Advertised Start menu shortcut targets the wrong product or feature.'
    } finally { [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($shortcutTarget) }
}

function Invoke-LifecycleStep([string]$Name, [string[]]$Arguments, [int[]]$AllowedExitCodes = @(0)) {
    $path = Join-Path $output ($Name + '.log')
    Invoke-DistributionMsi $Arguments $path $AllowedExitCodes
    $path
}

function Assert-Uninstalled($Package, $Files) {
    Assert-Distribution ($installer.ProductState($Package.ProductCode) -ne 5 -and
        !(Test-Path -LiteralPath $shortcut)) 'Uninstall left registration or a shortcut.'
    foreach ($file in $Files) {
        Assert-Distribution (!(Test-Path -LiteralPath (Join-Path $installRoot $file.path))) "Uninstall retained application file: $($file.path)"
    }
    Assert-DistributionInventory $userFixture @(Get-DistributionTree $userData)
}

function New-DamagedUpgrade($Package, [string]$Path) {
    # Modify a disposable copy only. A missing embedded cabinet causes InstallFiles to fail inside the transaction.
    Copy-Item -LiteralPath $Package.path -Destination $Path
    $database = $installer.OpenDatabase($Path, 1)
    try {
        $cabinets = @(Get-MsiRows $database 'SELECT `Cabinet` FROM `Media`')
        Assert-Distribution ($cabinets.Count -gt 0 -and $cabinets[0] -match '^#[A-Za-z0-9._-]+$') 'Expected an embedded cabinet for the rollback fixture.'
        $cabinet = $cabinets[0].Substring(1)
        $view = $database.OpenView(('DELETE FROM `_Streams` WHERE `Name` = ''{0}''' -f $cabinet))
        try { [void]$view.Execute(); [void]$view.Close() }
        finally { [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($view) }
        [void]$database.Commit()
    } finally { [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($database) }
}

$installer = New-Object -ComObject WindowsInstaller.Installer
try {
    $current = Read-DistributionMsi $installer (Resolve-Path -LiteralPath $CurrentMsi).Path
    $previous = if ($PreviousMsi) { Read-DistributionMsi $installer (Resolve-Path -LiteralPath $PreviousMsi).Path }
    Assert-Distribution (@($installer.RelatedProducts($msiUpgradeCode)).Count -eq 0) 'An installer from this upgrade family is already registered.'
    if ($previous) {
        Assert-Distribution ([version]$previous.ProductVersion -lt [version]$current.ProductVersion -and
            $previous.ProductCode -ne $current.ProductCode -and $previous.Manufacturer -ceq $current.Manufacturer) 'Supply an older MSI from the same installer baseline.'
    }
    $previousHash = if ($previous) { Get-DistributionHash $previous.path }
    Write-DistributionJson (Join-Path $output 'inputs.json') ([ordered]@{
        currentMsi = $current.path; currentHash = Get-DistributionHash $current.path
        previousMsi = $previous.path; previousHash = $previousHash
        computer = $env:COMPUTERNAME
    })
    New-Item -ItemType Directory -Path $userData | Out-Null
    Set-Content -LiteralPath (Join-Path $userData 'LightHostModern.settings') -Value ('settings-fixture-' + [guid]::NewGuid())
    Set-Content -LiteralPath (Join-Path $userData 'LightHostModern.settings.session.json') -Value ('session-fixture-' + [guid]::NewGuid())
    $userFixture = @(Get-DistributionTree $userData)
    $null = Invoke-LifecycleStep 'install-current' @('/i', ('"' + $current.path + '"'))
    Assert-Installed $current
    $currentFiles = @(Get-DistributionTree $installRoot)
    Invoke-DistributionSmoke (Join-Path $installRoot 'LightHostModern.exe') $installRoot (Join-Path $output 'installed-profile')
    $target = Join-Path $installRoot 'LightHostModernScanner.exe'
    $saved = Join-Path $output 'removed-scanner.exe'
    Move-Item -LiteralPath $target -Destination $saved
    $null = Invoke-LifecycleStep 'repair-current' @('/fa', $current.ProductCode)
    Assert-DistributionInventory $currentFiles @(Get-DistributionTree $installRoot)
    $null = Invoke-LifecycleStep 'uninstall-current' @('/x', $current.ProductCode)
    Assert-Uninstalled $current $currentFiles
    Write-Host 'Clean install, repair and uninstall passed.'

    if ($previous) {
        $null = Invoke-LifecycleStep 'install-previous' @('/i', ('"' + $previous.path + '"'))
        Assert-Installed $previous
        $previousFiles = @(Get-DistributionTree $installRoot)
        $damaged = Join-Path $output 'rollback-fixture.msi'
        New-DamagedUpgrade $current $damaged
        $rollbackLog = Invoke-LifecycleStep 'rollback-upgrade' @('/i', ('"' + $damaged + '"')) @(1603)
        $log = Get-Content -LiteralPath $rollbackLog -Raw
        Assert-Distribution ($log -match 'Action start .*RemoveExistingProducts' -and $log -match 'Action start .*InstallFiles' -and
            $log -match '1334|1335|1311|2350|2356|cabinet') 'Expected a cabinet failure during the upgrade transaction.'
        Assert-Installed $previous
        Assert-Distribution ($installer.ProductState($current.ProductCode) -ne 5) 'Failed upgrade left the current version registered.'
        Assert-DistributionInventory $previousFiles @(Get-DistributionTree $installRoot)
        Assert-DistributionInventory $userFixture @(Get-DistributionTree $userData)
        $null = Invoke-LifecycleStep 'upgrade-current' @('/i', ('"' + $current.path + '"'))
        Assert-Installed $current
        Assert-Distribution ($installer.ProductState($previous.ProductCode) -ne 5) 'Upgrade left the previous version registered.'
        $downgradeLog = Invoke-LifecycleStep 'reject-downgrade' @('/i', ('"' + $previous.path + '"')) @(1603)
        Assert-Distribution ((Get-Content -LiteralPath $downgradeLog -Raw) -match 'A later version of LightHostModern is already installed') 'Downgrade failed for an unexpected reason.'
        Assert-Installed $current
        Assert-Distribution ($installer.ProductState($previous.ProductCode) -ne 5) 'Downgrade registered the previous version.'
        Assert-DistributionInventory $currentFiles @(Get-DistributionTree $installRoot)
        Assert-DistributionInventory $userFixture @(Get-DistributionTree $userData)
        $null = Invoke-LifecycleStep 'uninstall-upgraded-current' @('/x', $current.ProductCode)
        Assert-Uninstalled $current $currentFiles
        Write-Host 'Major upgrade, downgrade rejection and transactional rollback passed.'
    }
} finally { [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($installer) }
