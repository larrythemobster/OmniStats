[CmdletBinding()]
param()
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$tools = Join-Path $PSScriptRoot '../../tools/release'
Import-Module "$tools/ReleaseChecks.psm1" -Scope Local
Import-Module "$tools/ReleasePublishing.psm1" -Scope Local

function Assert-Rejected([scriptblock]$Action, [string]$Reason) {
    try { & $Action | Out-Null } catch {
        if ($_.Exception.Message -notlike "*$Reason*") { throw }
        return
    }
    throw "Expected rejection: $Reason"
}

$work = Join-Path ([IO.Path]::GetTempPath()) ([guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null
try {
    New-Item -ItemType Directory -Path "$work/resources","$work/meta","$work/bin" | Out-Null
    [IO.File]::WriteAllText("$work/vcpkg.json", '{"version":"2.10.0"}')
    [IO.File]::WriteAllText("$work/resources/whats-new.txt", "2.9.0`nfix: Example | Old release.")
    Assert-Rejected { Get-ReleaseVersion $work } 'must start with 2.10.0'
    [IO.File]::WriteAllText("$work/resources/whats-new.txt", "2.10.0`nfix: Example | New release.")
    $version = Get-ReleaseVersion $work
    $lock = Enter-ReleaseBuildLock $work
    try {
        try {
            $second = Enter-ReleaseBuildLock $work
            $second.Dispose()
            throw 'A second process could change the build during packaging.'
        } catch [IO.IOException] {}
    } finally {
        $lock.Dispose()
    }
    (Enter-ReleaseBuildLock $work).Dispose()
    $exact = "abc`tchore(release): bump version to $version"
    $later = "def`tchore(release): bump version to ${version}1"
    Assert-Rejected { Select-ReleaseBump $version @() } 'No unique release source'
    Assert-Rejected { Select-ReleaseBump $version @($later) } 'No unique release source'
    Assert-Rejected { Select-ReleaseBump $version @($exact,$exact) } 'No unique release source'
    if ((Select-ReleaseBump $version @($later,$exact)) -cne 'abc') { throw 'Selected the wrong release commit.' }
    Assert-ReleaseSuites @('OmniStatsTests') -Public
    Assert-Rejected { Assert-ReleaseSuites @('OmniStatsTests','OmniNetTests') } 'OmniStatsProTests'
    Assert-Rejected { Assert-ReleaseSuites @('OmniStatsTests','OmniStatsProTests') } 'OmniNetTests'
    Assert-Rejected { Assert-ReleaseSuites @('OmniStatsProTests','OmniNetTests') } 'OmniStatsTests'

    foreach ($name in 'OmniStats.exe','OmniStatsUpdater.exe','THIRD_PARTY_NOTICES.txt','discord_partner_sdk.dll',
        'libcurl-impersonate.dll','zlib.dll','OmniStatsInstaller.msi','OmniStats.msi') {
        $path = "$work/bin/$name"
        [IO.File]::WriteAllText($path, 'inert release data')
        if ($name -match '\.(exe|msi)$') { [IO.File]::WriteAllText("$path.sha256", (Get-ReleaseDigest $path)) }
    }
    $digest = Get-ReleaseDigest "$work/bin/OmniStats.msi"
    $notes = "## Install`nSHA-256 (``OmniStatsInstaller.msi``): ``$digest``"
    $sources = [ordered]@{ client = 'a' * 40; pro = 'b' * 40; private = 'c' * 40; web = 'd' * 40 }
    $manifest = @{ version = $version; msi_url = "releases/v$version/OmniStats.msi"; msi_sha256 = $digest; sources = $sources }
    [IO.File]::WriteAllText("$work/meta/version.txt", $version)
    [IO.File]::WriteAllText("$work/meta/release-manifest.json", ($manifest | ConvertTo-Json))
    [IO.File]::WriteAllText("$work/meta/release-manifest.json.sig", 'inert')
    [IO.File]::WriteAllText("$work/release-notes.md", $notes)
    [IO.File]::WriteAllText("$work/release.sha256", ((Get-ReleaseChecksums $work) -join "`n") + "`n")
    if ((Assert-ReleaseBundle $work $version $sources) -cne $digest) { throw 'Wrong release digest.' }
    [IO.File]::WriteAllText("$work/bin/THIRD_PARTY_NOTICES.txt", "Local build`nNOT FOR REDISTRIBUTION")
    Assert-Rejected { Assert-ReleaseBundle $work $version $sources } 'Incomplete third-party notices'
    [IO.File]::WriteAllText("$work/bin/THIRD_PARTY_NOTICES.txt", 'inert release data')
    $sources.web = 'e' * 40
    Assert-Rejected { Assert-ReleaseBundle $work $version $sources } 'different web revision'
    $sources.web = 'd' * 40
    [IO.File]::WriteAllText("$work/bin/OmniStats.msi", 'new installer')
    Assert-Rejected { Assert-ReleaseBundle $work $version $sources } 'Invalid checksum'
    [IO.File]::WriteAllText("$work/bin/OmniStats.msi.sha256", (Get-ReleaseDigest "$work/bin/OmniStats.msi"))
    Assert-Rejected { Assert-ReleaseBundle $work $version $sources } 'Archived artifacts changed'
    [IO.File]::WriteAllText("$work/release.sha256", ((Get-ReleaseChecksums $work) -join "`n") + "`n")
    Assert-Rejected { Assert-ReleaseBundle $work $version $sources } 'differs from signed manifest'

    $release = @{ tagName = "v$version"; isDraft = $true; isPrerelease = $false; body = $notes;
        assets = @(@{name='OmniStatsInstaller.msi'; state='uploaded'}) }
    $missing = @(Get-MissingReleaseAssets $release "v$version" $digest)
    if ($missing.Count -ne 1 -or $missing[0] -cne 'OmniStatsInstaller.msi.sha256') { throw 'Draft retry replaced an existing installer.' }
    $release.isDraft = $false
    Assert-Rejected { Get-MissingReleaseAssets $release "v$version" $digest } 'incomplete'
    $release.assets += @{name='OmniStatsInstaller.msi.sha256'; state='uploaded'}
    Assert-Rejected { Get-MissingReleaseAssets $release "v$version" ('f' * 64) } 'hash in release notes'
    Assert-Rejected { Assert-ReleaseNotes "$notes`n$notes" $digest } 'hash in release notes'
    if (Get-MissingReleaseAssets $release "v$version" $digest) { throw 'Published assets would be reuploaded.' }
    Write-Host 'Release checks passed.'
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force
}
