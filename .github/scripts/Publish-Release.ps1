[CmdletBinding()]
param([Parameter(Mandatory)][string] $Directory)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ReleaseAssets.ps1')

function Assert-RemoteTag {
    $tag = Get-RemoteReleaseTag
    if ($tag.TagSha -cne $env:TAG_SHA -or $tag.Commit -cne $env:SOURCE_SHA) {
        throw 'The remote release tag changed after validation.'
    }
}

function Get-ExistingRelease {
    # Listing includes authenticated draft releases. API failures propagate.
    $response = Invoke-ReleaseGitHub @('api', '--paginate', '--slurp', "repos/$env:GH_REPO/releases?per_page=100")
    $pageSet = ('{"pages":' + ($response -join "`n") + '}') | ConvertFrom-Json
    foreach ($set in $pageSet.pages) {
        foreach ($release in $set) {
            if ($release.tag_name -ceq $env:RELEASE_TAG) { $release }
        }
    }
}

$names = Get-ReleaseAssetNames $env:VERSION
$expected = @{}
foreach ($property in (ConvertFrom-Json -InputObject $env:VERIFIED_HASHES).PSObject.Properties) {
    $expected[$property.Name] = $property.Value
}
$local = Get-ReleaseAssetHashes $Directory $names
foreach ($name in $names) {
    if ($local[$name] -cne $expected[$name]) { throw "Verified candidate hash mismatch for $name." }
}
$marker = 'Candidate: {0}/actions/runs/{1} source {2} tag-object {3} metadata {4}' -f $env:GH_REPO, $env:GITHUB_RUN_ID, $env:SOURCE_SHA, $env:TAG_SHA, $local['release-artifacts.json']
Assert-RemoteTag
$releases = @(Get-ExistingRelease)
if (!$releases.Count) {
    Invoke-ReleaseGitHub @('release','create',$env:RELEASE_TAG,'--draft','--verify-tag','--generate-notes','--title',$env:RELEASE_TAG,'--notes',$marker)
    $releases = @(Get-ExistingRelease)
}
if ($releases.Count -ne 1 -or !$releases[0].draft -or
    ($releases[0].body -split '\r?\n') -cnotcontains $marker) {
    throw 'An existing release is public or belongs to a different candidate.'
}

# Resume only a draft with matching existing bytes. Never overwrite or remove assets.
$draft = $releases[0]
$download = Join-Path $env:RUNNER_TEMP ('verified-release-' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $download | Out-Null
$uploaded = @($draft.assets | Where-Object { $_ })
$seen = @{}
foreach ($asset in $uploaded) {
    if ($names -cnotcontains $asset.name -or $seen.ContainsKey($asset.name) -or $asset.state -cne 'uploaded') {
        throw "Unexpected draft asset: $($asset.name)."
    }
    $seen[$asset.name] = $true
    Invoke-ReleaseGitHub @('release','download',$env:RELEASE_TAG,'--dir',$download,'--pattern',$asset.name)
    $hash = (Get-FileHash -LiteralPath (Join-Path $download $asset.name) -Algorithm SHA256).Hash
    if ($hash -cne $expected[$asset.name]) { throw "Existing draft asset hash mismatch for $($asset.name)." }
}
foreach ($name in $names) {
    if (!$seen.ContainsKey($name)) {
        Assert-RemoteTag
        $path = Join-Path $Directory $name
        if ((Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash -cne $expected[$name]) { throw "Candidate changed before upload: $name." }
        Invoke-ReleaseGitHub @('release','upload',$env:RELEASE_TAG,$path)
    }
}

$draftState = Invoke-ReleaseGitHub @('api',"repos/$env:GH_REPO/releases/$($draft.id)") | ConvertFrom-Json
if (!$draftState.draft -or $draftState.tag_name -cne $env:RELEASE_TAG -or
    ($draftState.body -split '\r?\n') -cnotcontains $marker -or
    @(Compare-Object -ReferenceObject $names -DifferenceObject @($draftState.assets.name) -CaseSensitive).Count) {
    throw 'Draft state changed or its assets differ from the allowlist.'
}
# Re-download the entire draft from GitHub after upload, including any resumed assets.
$finalDownload = Join-Path $download 'final'
New-Item -ItemType Directory -Path $finalDownload | Out-Null
foreach ($name in $names) {
    Invoke-ReleaseGitHub @('release','download',$env:RELEASE_TAG,'--dir',$finalDownload,'--pattern',$name)
}
$received = Get-ReleaseAssetHashes $finalDownload $names
foreach ($name in $names) {
    if ($received[$name] -cne $expected[$name]) { throw "Uploaded draft asset hash mismatch for $name." }
}
Assert-RemoteTag
if ($env:PUBLISH_RELEASE -ceq 'true') {
    $published = Invoke-ReleaseGitHub @('api','--method','PATCH',"repos/$env:GH_REPO/releases/$($draft.id)",'-F','draft=false') | ConvertFrom-Json
    if ($published.draft -or $published.tag_name -cne $env:RELEASE_TAG) { throw 'GitHub did not publish the verified draft.' }
    Write-Host $published.html_url
} else {
    Write-Host "Verified draft left unpublished. $($draft.html_url)"
}
