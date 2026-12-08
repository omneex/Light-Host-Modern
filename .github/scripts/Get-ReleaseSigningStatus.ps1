[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$variables = @(
    'AZURE_CLIENT_ID',
    'AZURE_TENANT_ID',
    'AZURE_SUBSCRIPTION_ID',
    'AZURE_SIGNING_ENDPOINT',
    'AZURE_SIGNING_ACCOUNT',
    'AZURE_SIGNING_PROFILE',
    'AZURE_SIGNER_SUBJECT'
)
$missing = @($variables | Where-Object { [string]::IsNullOrWhiteSpace([Environment]::GetEnvironmentVariable($_)) })
if ($missing.Count -eq $variables.Count) { return 'unsigned' }
if ($missing.Count) { throw "Release signing configuration is incomplete. Missing variables: $($missing -join ', ')." }
if ($env:AZURE_SIGNING_ENDPOINT -cnotmatch '^https://[a-z0-9.-]+\.codesigning\.azure\.net/?$') { throw 'Use the regional Azure Artifact Signing HTTPS endpoint.' }
if ($env:AZURE_SIGNER_SUBJECT -match '[\r\n]') { throw 'Configure the signer subject on one line.' }
return 'signed'
