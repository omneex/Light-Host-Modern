$ErrorActionPreference='Stop'
$repo=(Resolve-Path -LiteralPath "$PSScriptRoot\..").Path
$checked=0
$failures=[Collections.Generic.List[object]]::new()
foreach ($directory in @('Tests','WinUI','Utilities','.github/scripts')) {
    foreach ($file in Get-ChildItem -LiteralPath (Join-Path $repo $directory) -File -Filter '*.ps1') {
        $tokens=$null; $parseErrors=$null
        [Management.Automation.Language.Parser]::ParseFile($file.FullName,[ref]$tokens,[ref]$parseErrors) | Out-Null
        foreach ($parseError in $parseErrors) {
            $failures.Add([pscustomobject]@{file=$file.FullName;line=$parseError.Extent.StartLineNumber;message=$parseError.Message})
        }
        ++$checked
    }
}
if ($failures.Count) { $failures | ConvertTo-Json -Depth 4; exit 1 }
Write-Output "PowerShell syntax passed: $checked scripts."
