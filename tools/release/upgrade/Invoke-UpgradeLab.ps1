<#
.SYNOPSIS
Checks existing deploy_dist artifacts against the project's release key and certificate pins.
.EXAMPLE
.\Invoke-UpgradeLab.ps1 -Distributed D:\shipped -Candidate D:\candidate -Newer D:\next -RunInSandbox
.DESCRIPTION
Uses only the verify command of the local windows-release OmniStatsReleaseSigner.exe. A project
certificate pin does not establish public publisher trust. No signing keys or certificate installs
are needed. Only -RunInSandbox starts a disposable Windows Sandbox. Supply one, two or three
complete releases in order. Only the first can be a legacy Intel package. The first hop uses
--install-update, the second uses --prepare-update. The final release must pass uninstall
rollback, actual uninstall and reinstall with local data intact.
Close the Sandbox window after the result. Only the fresh results folder is writable by the guest.
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Distributed,
    [string]$Candidate,
    [string]$Newer,
    [switch]$RunInSandbox
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
Import-Module "$PSScriptRoot\ReleaseInspection.psm1" -Scope Local
if ($Newer -and !$Candidate) { throw 'A newer release requires a candidate.' }
$root = Join-Path ([IO.Path]::GetTempPath()) "OmniStatsUpgrade-$([guid]::NewGuid())"
$stage = "$root\input"
$results = "$root\results"
$keepResults = $false
try {
    $plan = @()
    foreach ($source in $Distributed, $Candidate, $Newer) {
        if (!$source) { continue }
        $dir = "$stage\$($plan.Count)"
        [void][IO.Directory]::CreateDirectory("$dir\meta")
        [void][IO.Directory]::CreateDirectory("$dir\bin")
        foreach ($file in 'meta\release-manifest.json', 'meta\release-manifest.json.sig',
                         'bin\OmniStats.msi', 'bin\OmniStats.exe', 'bin\OmniStatsUpdater.exe') {
            [IO.File]::Copy((Resolve-Path -LiteralPath "$source\$file").Path, "$dir\$file")
        }
        $release = Get-VerifiedRelease $dir
        if ($plan.Count) {
            if ([version]$release.Version -le [version]$plan[-1].Version -or $plan.ProductCode -contains $release.ProductCode) {
                throw 'Supply strictly increasing versions with distinct MSI product codes.'
            }
            if (!$release.TransactionalRemoval) { throw "MSI $($release.Version) removes the old client outside rollback." }
            if (!$release.Windows10X64) { throw "MSI $($release.Version) must target x64 and require Windows 10 or later." }
            if (!$release.UninstallCleanup) { throw "MSI $($release.Version) must clean up only on committed uninstall." }
        }
        $plan += $release
        Remove-Item -LiteralPath "$dir\bin\OmniStats.exe", "$dir\bin\OmniStatsUpdater.exe" -Force
    }
    $plan
    if (!$RunInSandbox) { return }
    if (!$plan[-1].Windows10X64 -or !$plan[-1].UninstallCleanup) {
        throw 'For a legacy distributed package, supply a Windows 10 x64 candidate with uninstall cleanup.'
    }
    $feature = Get-CimInstance Win32_OptionalFeature -Filter "Name='Containers-DisposableClientVM'"
    if (!$feature -or $feature.InstallState -ne 1) { throw 'Windows Sandbox is not enabled.' }
    foreach ($scope in 'HKEY_CURRENT_USER', 'HKEY_LOCAL_MACHINE') {
        $policy = "$scope\SOFTWARE\Microsoft\Windows Sandbox\Policy"
        if ([Microsoft.Win32.Registry]::GetValue($policy, 'InstallStoreAppInBackground', 0) -eq 1 -and
            !(Get-AppxPackage -Name MicrosoftWindows.WindowsSandbox)) {
            throw 'Sandbox is set to install its missing client through the Store. No sandbox was started.'
        }
    }
    if (Get-Process -Name WindowsSandbox, WindowsSandboxClient -ErrorAction SilentlyContinue) {
        throw 'Close the existing Windows Sandbox before starting a fresh lab.'
    }
    [void][IO.Directory]::CreateDirectory($results)
    ConvertTo-Json -InputObject $plan -Depth 4 | Set-Content -LiteralPath "$stage\plan.json" -Encoding UTF8
    Copy-Item -LiteralPath "$PSScriptRoot\Invoke-UpgradeGuest.ps1" -Destination $stage
    Copy-Item -LiteralPath "$PSScriptRoot\LabDownload.psm1" -Destination $stage
    $config = "$root\lab.wsb"
    @"
<Configuration>
  <Networking>Disable</Networking>
  <ClipboardRedirection>Disable</ClipboardRedirection>
  <AudioInput>Disable</AudioInput>
  <VideoInput>Disable</VideoInput>
  <PrinterRedirection>Disable</PrinterRedirection>
  <MappedFolders>
    <MappedFolder><HostFolder>$([Security.SecurityElement]::Escape($stage))</HostFolder><SandboxFolder>C:\Lab</SandboxFolder><ReadOnly>true</ReadOnly></MappedFolder>
    <MappedFolder><HostFolder>$([Security.SecurityElement]::Escape($results))</HostFolder><SandboxFolder>C:\Results</SandboxFolder><ReadOnly>false</ReadOnly></MappedFolder>
  </MappedFolders>
  <LogonCommand><Command>powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File C:\Lab\Invoke-UpgradeGuest.ps1</Command></LogonCommand>
</Configuration>
"@ | Set-Content -LiteralPath $config -Encoding UTF8
    $watcher = [IO.FileSystemWatcher]::new($results, 'done.json')
    try {
        Write-Host "Sandbox logs: $results"
        $watcher.EnableRaisingEvents = $true
        Start-Process -FilePath "$env:SystemRoot\System32\WindowsSandbox.exe" -ArgumentList "`"$config`""
        $keepResults = $true
        $deadline = [DateTime]::UtcNow.AddSeconds(60 + 90 * $plan.Count)
        while (!(Test-Path -LiteralPath "$results\done.json")) {
            if ([DateTime]::UtcNow -gt $deadline) { throw "Sandbox did not report a result. See $results." }
            [void]$watcher.WaitForChanged([IO.WatcherChangeTypes]::Renamed, 2000)
        }
    } finally { $watcher.Dispose() }
    $result = Get-Content -LiteralPath "$results\done.json" -Raw | ConvertFrom-Json
    if ($result.passed -ne $true) { throw "Sandbox failed: $($result.error)" }
    Write-Host "Sandbox passed $($plan.Count - 1) upgrade hop(s). Close the Sandbox window. Logs: $results"
} finally {
    if ($keepResults) {
        Remove-Item -LiteralPath $stage, $config -Recurse -Force
    } elseif (Test-Path -LiteralPath $root) {
        Remove-Item -LiteralPath $root -Recurse -Force
    }
}
