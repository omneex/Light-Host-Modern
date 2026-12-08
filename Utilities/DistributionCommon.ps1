$distributionRepo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..'))
$winUiRuntime = 'WinUI/x64/Release/LightHostModern.WinUI'
$runtimePrograms = @('LightHostModern.exe', 'LightHostModernScanner.exe', 'LightHostModernWorker.exe',
    'LightHostModernUpdateHelper.exe', "$winUiRuntime/LightHostModernWinUI.exe")
$runtimeDependencies = @('msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll',
    "$winUiRuntime/Microsoft.WindowsAppRuntime.dll", "$winUiRuntime/Microsoft.UI.Xaml.dll",
    "$winUiRuntime/MainWindow.xbf", "$winUiRuntime/SettingsPageView.xbf", "$winUiRuntime/resources.pri",
    "$winUiRuntime/Microsoft.UI.Xaml/Assets/map.html", "$winUiRuntime/Microsoft.UI.Xaml/Assets/NoiseAsset_256X256_PNG.png",
    "$winUiRuntime/msvcp140.dll", "$winUiRuntime/vcruntime140.dll", "$winUiRuntime/vcruntime140_1.dll")
$msiUpgradeCode = '{DFBCD0E9-84C5-4423-8CEB-628A48AF6A49}'
$distributionSigningNotice = 'release-signing.txt'

function Get-DistributionSigningNotice([string]$SigningStatus) {
    if ($SigningStatus -eq 'signed') {
        return 'The first-party LightHostModern executables and the Windows installer are Authenticode-signed.'
    }
    'The first-party LightHostModern executables and the Windows installer are unsigned.'
}

function Get-DistributionVersion {
    $version = (Get-Content -LiteralPath (Join-Path $distributionRepo 'VERSION') -Raw).TrimEnd("`r", "`n")
    if ($version -cnotmatch '^(0|[1-9][0-9]{0,2})\.(0|[1-9][0-9]{0,2})\.(0|[1-9][0-9]{0,4})$' -or
        [int]$Matches[1] -gt 255 -or [int]$Matches[2] -gt 255 -or [int]$Matches[3] -gt 65535) {
        throw 'VERSION must be canonical X.Y.Z within MSI limits (255.255.65535).'
    }
    $version
}

function Get-DistributionNames([string]$Version) {
    [ordered]@{ installed = "LightHostModern-$Version-Setup.msi"; portable = "LightHostModern-v$Version-Portable.zip" }
}

function Assert-Distribution([bool]$Condition, [string]$Message) {
    if (!$Condition) { throw $Message }
}

function Resolve-DistributionOutput([string]$Path) {
    $absolute = [IO.Path]::GetFullPath($Path)
    $allowed = $distributionRepo + '\out\'
    Assert-Distribution ($absolute.StartsWith($allowed, [StringComparison]::OrdinalIgnoreCase)) "Output must be beneath $allowed"
    for ($ancestor = $absolute; $ancestor.Length -ge $allowed.Length - 1; $ancestor = [IO.Path]::GetDirectoryName($ancestor)) {
        if (Test-Path -LiteralPath $ancestor) {
            Assert-Distribution (!( (Get-Item -LiteralPath $ancestor -Force).Attributes -band [IO.FileAttributes]::ReparsePoint)) "Unexpected reparse point: $ancestor"
        }
    }
    $absolute.TrimEnd('\')
}

function Write-DistributionJson([string]$Path, $Value) {
    [IO.File]::WriteAllText($Path, ($Value | ConvertTo-Json -Depth 12), [Text.UTF8Encoding]::new($false))
}

function Get-DistributionHash([string]$Path) {
    (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Assert-ReleaseExecutable([string]$Path, [string]$Version) {
    $file = Get-Item -LiteralPath $Path
    $resource = $file.VersionInfo
    $fileVersion = '{0}.{1}.{2}.{3}' -f $resource.FileMajorPart, $resource.FileMinorPart, $resource.FileBuildPart, $resource.FilePrivatePart
    $productVersion = '{0}.{1}.{2}.{3}' -f $resource.ProductMajorPart, $resource.ProductMinorPart, $resource.ProductBuildPart, $resource.ProductPrivatePart
    Assert-Distribution ($fileVersion -eq "$Version.0" -and $productVersion -eq "$Version.0") "Unexpected version resources in $Path ($fileVersion, $productVersion)"
    $reader = [IO.BinaryReader]::new($file.OpenRead())
    try {
        Assert-Distribution ($reader.ReadUInt16() -eq 0x5a4d) "Missing executable header: $Path"
        $reader.BaseStream.Position = 0x3c
        $reader.BaseStream.Position = $reader.ReadUInt32()
        Assert-Distribution ($reader.ReadUInt32() -eq 0x4550 -and $reader.ReadUInt16() -eq 0x8664) "Executable must be x64: $Path"
    } finally { $reader.Dispose() }
}

function Get-DistributionTree([string]$Root) {
    Assert-Distribution (Test-Path -LiteralPath $Root -PathType Container) "Missing payload directory: $Root"
    $dirs = [Collections.Generic.Stack[string]]::new()
    $dirs.Push($Root)
    $files = while ($dirs.Count) {
        foreach ($item in Get-ChildItem -LiteralPath $dirs.Pop() -Force) {
            Assert-Distribution (!($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) "Unexpected reparse point: $($item.FullName)"
            if ($item.PSIsContainer) { $dirs.Push($item.FullName); continue }
            $path = $item.FullName.Substring($Root.Length + 1).Replace('\', '/')
            [ordered]@{ path = $path; size = $item.Length; sha256 = Get-DistributionHash $item.FullName }
        }
    }
    $files | Sort-Object { $_.path }
}

function Assert-DistributionInventory($Expected, $Actual) {
    Assert-Distribution (@($Expected).Count -eq @($Actual).Count) 'Payload file counts differ.'
    $byPath = @{}
    foreach ($file in $Expected) {
        Assert-Distribution (!$byPath.ContainsKey($file.path)) "Duplicate inventory path: $($file.path)"
        $byPath.Add($file.path, $file)
    }
    foreach ($file in $Actual) {
        $expectedFile = $byPath[$file.path]
        Assert-Distribution ($null -ne $expectedFile -and $file.path -ceq $expectedFile.path -and
            $file.size -eq $expectedFile.size -and $file.sha256 -ceq $expectedFile.sha256) "Payload mismatch: $($file.path)"
        $byPath.Remove($file.path)
    }
}

function Get-StageInventory([string]$Root, [string]$Version, [switch]$Packaged) {
    $firstParty = $runtimePrograms
    $files = @(Get-DistributionTree $Root)
    foreach ($path in ($firstParty + $runtimeDependencies + @('LICENSE', 'THIRD-PARTY-NOTICES.txt', 'Licenses/JUCE-8.0.13/LICENSE.md', 'Licenses/Microsoft/VC-Runtime-2022/LICENSE.txt'))) {
        Assert-Distribution ($files.path -contains $path) "Stage is missing $path"
    }
    foreach ($file in $files) {
        $path = $file.path
        $winUiFile = if ($path.StartsWith($winUiRuntime + '/', [StringComparison]::OrdinalIgnoreCase)) {
            $path.Substring($winUiRuntime.Length + 1)
        }
        $isWinUIRuntime = $winUiFile -and (
            $winUiFile -match '\.(dll|xbf|pri|mui)$' -or
            $winUiFile -match '^Assets/.+\.(png|ico)$' -or
            $winUiFile -in @('Microsoft.UI.Xaml/Assets/map.html', 'Microsoft.UI.Xaml/Assets/NoiseAsset_256X256_PNG.png') -or
            $winUiFile -match '^Locales/[^/]+\.json$' -or $winUiFile -eq 'RestartAgent.exe'
        )
        $allowed = $path -in ($firstParty + @('LICENSE', 'README.md', 'THIRD-PARTY-NOTICES.txt')) -or
            ($Packaged -and $path -ceq $distributionSigningNotice) -or
            $path -match '^(concrt140|msvcp140(?:_1|_2|_atomic_wait|_codecvt_ids)?|vccorlib140|vcruntime140(?:_1|_threads)?)\.dll$' -or
            $path -match '^Licenses/.+\.(md|txt)$' -or
            ($isWinUIRuntime -and $path -notmatch '/(AppX|obj|Tests|fixtures|test-profiles)/|Fixture|LightHostModern[^/]*Tests')
        Assert-Distribution $allowed "Unrecognized staged file: $path"
        $file.firstParty = $path -cin $firstParty
        if ($file.firstParty) { Assert-ReleaseExecutable (Join-Path $Root $path) $Version }
    }
    $files
}

function Read-StageInventory([string]$Path, [string]$Version, [string]$SourceSha) {
    $record = Get-Content -LiteralPath $Path -Raw | ConvertFrom-Json
    Assert-Distribution ($record.formatVersion -eq 1 -and $record.sourceSha -ceq $SourceSha -and
        $record.version -ceq $Version -and $record.architecture -ceq 'x64' -and @($record.files).Count -gt 0) 'Transferred stage identity is incorrect.'
    $record
}

function Get-MsiRows($Database, [string]$Query, [int]$Column = 1) {
    $view = $Database.OpenView($Query)
    try {
        [void]$view.Execute()
        while ($record = $view.Fetch()) {
            try { $record.StringData($Column) }
            finally { [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($record) }
        }
    } finally {
        [void]$view.Close()
        [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($view)
    }
}

function Read-DistributionMsi($Installer, [string]$Path) {
    $database = $Installer.OpenDatabase($Path, 0)
    try {
        $properties = @{}
        foreach ($key in 'ProductCode', 'ProductVersion', 'ProductName', 'Manufacturer', 'UpgradeCode', 'ALLUSERS') {
            $query = 'SELECT ' + [char]96 + 'Value' + [char]96 + ' FROM ' + [char]96 + 'Property' + [char]96 +
                ' WHERE ' + [char]96 + 'Property' + [char]96 + "='$key'"
            $properties[$key] = Get-MsiRows $database $query
        }
        $properties.path = $Path
        $properties.files = @(Get-MsiRows $database 'SELECT `FileName` FROM `File`')
        $summary = $database.SummaryInformation(0)
        try { $properties.architecture = $summary.Property(7) }
        finally { [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($summary) }
        Assert-Distribution ($properties.UpgradeCode -eq $msiUpgradeCode -and $properties.ALLUSERS -eq '1' -and
            $properties.architecture -like 'x64;*' -and $properties.ProductName -ceq 'LightHostModern') 'MSI identity, scope or architecture is incorrect.'
        [pscustomobject]$properties
    } finally { [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($database) }
}

function Invoke-DistributionMsi([string[]]$Arguments, [string]$LogPath, [int[]]$AllowedExitCodes = @(0)) {
    $process = Start-Process -FilePath "$env:SystemRoot\System32\msiexec.exe" -ArgumentList (
        $Arguments + @('/qn', '/norestart', '/L*v', ('"' + $LogPath + '"'))) -WindowStyle Hidden -PassThru
    try {
        $null = $process.Handle
        Assert-Distribution ($process.WaitForExit(180000)) "Windows Installer is still running (PID $($process.Id)). See $LogPath"
        Assert-Distribution ($process.ExitCode -in $AllowedExitCodes) "Windows Installer exited with $($process.ExitCode). See $LogPath"
    } finally { $process.Dispose() }
}
