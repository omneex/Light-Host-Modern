[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$selectSigning = Join-Path $PSScriptRoot '../.github/scripts/Get-ReleaseSigningStatus.ps1'
$configuration = [ordered]@{
    AZURE_CLIENT_ID = '00000000-0000-0000-0000-000000000001'
    AZURE_TENANT_ID = '00000000-0000-0000-0000-000000000002'
    AZURE_SUBSCRIPTION_ID = '00000000-0000-0000-0000-000000000003'
    AZURE_SIGNING_ENDPOINT = 'https://eus.codesigning.azure.net'
    AZURE_SIGNING_ACCOUNT = 'test-account'
    AZURE_SIGNING_PROFILE = 'test-profile'
    AZURE_SIGNER_SUBJECT = 'CN=Test Publisher'
}

function Assert-InvalidConfiguration {
    param([string] $Message)
    try {
        & $selectSigning | Out-Null
    } catch {
        if ($_.Exception.Message -notlike "$Message*") { throw }
        return
    }
    throw "Expected a signing configuration error beginning with '$Message'."
}

$original = @{}
foreach ($name in $configuration.Keys) { $original[$name] = [Environment]::GetEnvironmentVariable($name) }
try {
    foreach ($name in $configuration.Keys) { [Environment]::SetEnvironmentVariable($name, $null) }
    if ((& $selectSigning) -cne 'unsigned') { throw 'An empty signing configuration must select unsigned.' }

    $env:AZURE_CLIENT_ID = ' '
    if ((& $selectSigning) -cne 'unsigned') { throw 'Blank signing configuration values must select unsigned.' }

    $env:AZURE_CLIENT_ID = $configuration.AZURE_CLIENT_ID
    Assert-InvalidConfiguration 'Release signing configuration is incomplete'

    foreach ($name in $configuration.Keys) { [Environment]::SetEnvironmentVariable($name, $configuration[$name]) }
    if ((& $selectSigning) -cne 'signed') { throw 'A complete signing configuration must select signed.' }

    $env:AZURE_SIGNING_ENDPOINT = 'http://eus.codesigning.azure.net'
    Assert-InvalidConfiguration 'Use the regional Azure Artifact Signing HTTPS endpoint'

    $env:AZURE_SIGNING_ENDPOINT = $configuration.AZURE_SIGNING_ENDPOINT
    $env:AZURE_SIGNER_SUBJECT = "CN=Test`nPublisher"
    Assert-InvalidConfiguration 'Configure the signer subject on one line'
} finally {
    foreach ($name in $configuration.Keys) { [Environment]::SetEnvironmentVariable($name, $original[$name]) }
}
Write-Host 'Release signing configuration checks passed.'
