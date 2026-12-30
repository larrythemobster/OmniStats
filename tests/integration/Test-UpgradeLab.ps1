<#
.SYNOPSIS
Checks the generated WiX transaction using inert files. Pass -Distributed to test real signed artifacts too.
.EXAMPLE
.\tests\integration\Test-UpgradeLab.ps1 -Distributed .\out\deploy_dist
#>
[CmdletBinding()]
param([string]$Distributed)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$client = (Resolve-Path "$PSScriptRoot\..\..").Path
$lab = "$client\tools\release\upgrade"
Import-Module "$lab\ReleaseInspection.psm1" -Scope Local
Import-Module "$lab\LabDownload.psm1" -Scope Local
$runner = "$lab\Invoke-UpgradeLab.ps1"

function Assert-Rejected([scriptblock]$Action, [string]$Reason) {
    try { & $Action | Out-Null } catch {
        if ($_.Exception.Message -notlike "*$Reason*") { throw }
        return
    }
    throw "Expected rejection: $Reason"
}

function Test-Response([string]$File, [string]$Fault, [string]$Name = [IO.Path]::GetFileName($File)) {
    $request = [Text.Encoding]::ASCII.GetBytes("GET /${name}?t=123 HTTP/1.1`r`nHost: 127.0.0.1`r`n`r`n")
    $stream = [IO.MemoryStream]::new()
    try {
        $stream.Write($request, 0, $request.Length)
        $stream.Position = 0
        Write-LabDownload $stream $name $File $Fault
        $size = (Get-Item -LiteralPath $File).Length
        $status = '200 OK'
        if ($Fault -eq 'unavailable') { $size = 0; $status = '503 Service Unavailable' }
        $header = "HTTP/1.1 $status`r`nContent-Length: $size`r`nConnection: close`r`n`r`n"
        if ([Text.Encoding]::ASCII.GetString($stream.GetBuffer(), $request.Length, $header.Length) -cne $header) {
            throw "Incorrect response header for $Fault."
        }
        $stream.Position = $request.Length + $header.Length
        $received = $stream.Length - $stream.Position
        if ($Fault -in 'truncated', 'interrupt') {
            if ($received -le 0 -or $received -ge $size) { throw 'Expected a partial transfer.' }
        } elseif ($received -ne $size) { throw "Incorrect $Fault response length." }
        elseif ($size) {
            $same = (Get-FileHash -InputStream $stream).Hash -eq (Get-FileHash -LiteralPath $File).Hash
            if ($same -eq ($Fault -eq 'corrupt')) { throw "Unexpected $Fault payload digest." }
        }
    } finally { $stream.Dispose() }
}

Assert-Rejected { & "$lab\Invoke-UpgradeGuest.ps1" } 'Only run this script through Invoke-UpgradeLab'
$work = Join-Path ([IO.Path]::GetTempPath()) "OmniStats test $([guid]::NewGuid())"
[void][IO.Directory]::CreateDirectory($work)
try {
    $version = (Get-Content -LiteralPath "$client\vcpkg.json" -Raw | ConvertFrom-Json).version
    $msi = "$work\sequence.msi"
    foreach ($name in 'OmniStats.exe', 'OmniStatsUpdater.exe', 'THIRD_PARTY_NOTICES.txt',
                      'discord_partner_sdk.dll', 'libcurl-impersonate.dll', 'zlib.dll') {
        [IO.File]::WriteAllText("$work\$name", "Inert test fixture for $name")
    }
    Push-Location $client
    try {
        & wix build -arch x64 -ext WixToolset.UI.wixext -d "Version=$version" -d "SourceDir=$work" `
            -d "ResourceDir=$client\resources" -pdbtype none -out $msi 'tools\installer\wix\installer.wxs'
        if ($LASTEXITCODE) { throw "WiX failed: $LASTEXITCODE" }
    } finally { Pop-Location }
    $info = Get-InstallerInfo $msi
    if (!$info.TransactionalRemoval) { throw 'A failed upgrade can uninstall the working version outside rollback.' }
    if (!$info.BlocksDowngrade) { throw 'The package no longer rejects downgrades.' }
    if (!$info.Windows10X64) { throw "Missing Windows 10 launch condition or wrong MSI platform: $($info.Template)." }
    if (!$info.UninstallCleanup) { throw 'Updater cleanup must run under the user account on committed uninstall only.' }
    Write-Host 'Passed: guest isolation, x64 platform, rollback, uninstall cleanup and downgrade prevention.'
    if (!$Distributed) { return }
    $Distributed = (Resolve-Path -LiteralPath $Distributed).Path
    $release = & $runner -Distributed $Distributed
    Test-Response "$Distributed\meta\release-manifest.json" ''
    Test-Response "$Distributed\meta\release-manifest.json.sig" ''
    foreach ($fault in 'upgrade', 'unavailable', 'interrupt', 'truncated', 'corrupt') {
        Test-Response "$Distributed\bin\OmniStats.msi" $fault $release.MsiPath
    }
    Write-Host 'Passed: exact HTTP payloads, HTTP 503, interrupted, truncated and corrupt responses.'
    Assert-Rejected { & $runner -Distributed $Distributed -Candidate $Distributed } 'strictly increasing versions'
    [void][IO.Directory]::CreateDirectory("$work\bin")
    [void][IO.Directory]::CreateDirectory("$work\meta")
    foreach ($file in 'meta\release-manifest.json', 'meta\release-manifest.json.sig',
                     'bin\OmniStats.msi', 'bin\OmniStats.exe', 'bin\OmniStatsUpdater.exe') {
        Copy-Item -LiteralPath "$Distributed\$file" -Destination "$work\$file"
    }
    Copy-Item -LiteralPath "$work\OmniStatsUpdater.exe" -Destination "$work\bin\OmniStatsUpdater.exe" -Force
    Assert-Rejected { & $runner -Distributed $work } 'Invalid Authenticode signature'
    [IO.File]::AppendAllText("$work\bin\OmniStats.msi", 'corrupt')
    Assert-Rejected { & $runner -Distributed $work } 'MSI does not match signed manifest'
    [IO.File]::AppendAllText("$work\meta\release-manifest.json", ' ')
    Assert-Rejected { & $runner -Distributed $work } 'Invalid release manifest signature'
    Write-Host "Passed: $($release.Version) project trust checks, duplicate version, unsigned updater, modified MSI and modified manifest."
    Write-Host "MSI: $($release.MsiSignature)"
    Write-Host "Client: $($release.AppSignature)"
    Write-Host "Updater: $($release.UpdaterSignature)"
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force
}
