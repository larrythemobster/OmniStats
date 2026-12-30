param(
    [Parameter(Mandatory)][string]$KeyPath,
    [string]$SignerPath = ""
)

$ErrorActionPreference = "Stop"

if (-not $SignerPath) {
    $SignerPath = Join-Path $PSScriptRoot "..\..\out\windows-release\Release\OmniStatsReleaseSigner.exe"
}

if (Test-Path $KeyPath) {
    $bytes = [System.IO.File]::ReadAllBytes($KeyPath)
    if ($bytes.Length -ne 64) { throw "Existing key at $KeyPath has unexpected length $($bytes.Length) bytes." }
    # libsodium secret keys are seed || public key.
    $pubHex = -join ($bytes[32..63] | ForEach-Object { $_.ToString("x2") })
    Write-Host "Release signing key already exists at: $KeyPath"
    Write-Host "CURRENT_RELEASE_PUBLIC_KEY_HEX = `"$pubHex`""
    return
}

$certDir = Split-Path -Parent $KeyPath
if (-not (Test-Path $certDir)) { New-Item -ItemType Directory -Force -Path $certDir | Out-Null }

& $SignerPath generate-key $KeyPath
if ($LASTEXITCODE -ne 0) { throw "OmniStatsReleaseSigner generate-key failed." }
