function Invoke-ReleaseGitHub {
    param([Parameter(Mandatory)][string[]] $Arguments)
    $result = & gh @Arguments
    if ($LASTEXITCODE -ne 0) { throw "GitHub CLI failed ($LASTEXITCODE): $($Arguments -join ' ')" }
    return $result
}

function Get-RemoteReleaseTag {
    $object = (Invoke-ReleaseGitHub @('api', "repos/$env:GH_REPO/git/ref/tags/$env:RELEASE_TAG") | ConvertFrom-Json).object
    $tagSha = $object.sha
    $depth = 0
    while ($object.type -ceq 'tag' -and $depth -lt 16) {
        $object = (Invoke-ReleaseGitHub @('api', "repos/$env:GH_REPO/git/tags/$($object.sha)") | ConvertFrom-Json).object
        $depth++
    }
    if ($object.type -cne 'commit' -or $object.sha -cnotmatch '^[a-f0-9]{40}$' -or $tagSha -cnotmatch '^[a-f0-9]{40}$') {
        throw 'The remote release tag did not resolve to a commit.'
    }
    [pscustomobject]@{ TagSha = $tagSha; Commit = $object.sha }
}

function Get-ReleaseAssetNames {
    param([Parameter(Mandatory)][string] $Version)
    @("LightHostModern-$Version-Setup.msi", "LightHostModern-v$Version-Portable.zip", 'release-artifacts.json', 'SHA256SUMS.txt')
}

function Get-ReleaseAssetHashes {
    param([Parameter(Mandatory)][string] $Directory, [Parameter(Mandatory)][string[]] $Names)
    $items = @(Get-ChildItem -LiteralPath $Directory -Force)
    $differences = Compare-Object -ReferenceObject $Names -DifferenceObject @($items.Name) -CaseSensitive
    if ($differences -or @($items | Where-Object PSIsContainer).Count) { throw "Unexpected release asset set in $Directory." }
    $hashes = [ordered]@{}
    foreach ($name in $Names) {
        $hashes[$name] = (Get-FileHash -LiteralPath (Join-Path $Directory $name) -Algorithm SHA256).Hash
    }
    $hashes
}
