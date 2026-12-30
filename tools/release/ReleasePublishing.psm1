Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
Import-Module (Join-Path $PSScriptRoot 'ReleaseChecks.psm1') -Scope Local

function Get-GitHubRelease([string]$Repo, [string]$Tag) {
    # A failed view can mean an outage or missing permissions, not necessarily a missing release.
    $tags = gh api "repos/$Repo/releases?per_page=100" --paginate --jq '.[].tag_name'
    if ($LASTEXITCODE -ne 0) { throw 'Could not list GitHub releases.' }
    if ($tags -cnotcontains $Tag) { return }
    $json = gh release view $Tag --repo $Repo --json tagName,isDraft,isPrerelease,body,assets
    if ($LASTEXITCODE -ne 0) { throw "Cannot inspect $Tag." }
    return ($json -join "`n" | ConvertFrom-Json)
}

function Get-MissingReleaseAssets($Release, [string]$Tag, [string]$Hash) {
    if ($Release.tagName -cne $Tag -or $Release.isPrerelease) { throw "Unexpected GitHub release for $Tag." }
    Assert-ReleaseNotes $Release.body $Hash
    foreach ($name in 'OmniStatsInstaller.msi','OmniStatsInstaller.msi.sha256') {
        $matchesByName = @($Release.assets | Where-Object { $_.name -ceq $name })
        if (!$matchesByName.Count -and $Release.isDraft) { $name; continue }
        if ($matchesByName.Count -ne 1 -or $matchesByName[0].state -ne 'uploaded') {
            throw "Missing or incomplete $name for $Tag. Do not replace a published asset."
        }
    }
}

function Publish-GitHubInstaller([string]$Repo, [string]$Version, [string]$Bundle, [string]$Hash, [switch]$VerifyOnly) {
    $tag = "v$Version"
    $release = Get-GitHubRelease $Repo $tag
    if (!$release) {
        if ($VerifyOnly) { return }
        gh release create $tag --repo $Repo --verify-tag --draft --title "OmniStats $Version" --notes-file "$Bundle/release-notes.md"
        if ($LASTEXITCODE -ne 0) { throw "Could not create draft $tag." }
        $release = Get-GitHubRelease $Repo $tag
    }
    $missing = @(Get-MissingReleaseAssets $release $tag $Hash)
    if ($missing.Count -and !$VerifyOnly) {
        foreach ($name in $missing) {
            gh release upload $tag "$Bundle/bin/$name" --repo $Repo
            if ($LASTEXITCODE -ne 0) { throw "Upload of $name failed. Retry with the same bundle." }
        }
        $release = Get-GitHubRelease $Repo $tag
        if (Get-MissingReleaseAssets $release $tag $Hash) { throw 'GitHub upload incomplete.' }
        $missing = @()
    }
    $download = Join-Path ([IO.Path]::GetTempPath()) ([guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $download | Out-Null
    try {
        foreach ($name in 'OmniStatsInstaller.msi','OmniStatsInstaller.msi.sha256') {
            if ($missing -ccontains $name) { continue }
            gh release download $tag --repo $Repo --pattern $name --dir $download
            if ($LASTEXITCODE -ne 0 -or (Get-ReleaseDigest "$download/$name") -cne (Get-ReleaseDigest "$Bundle/bin/$name")) {
                throw "GitHub $name does not match the original release. Bump the version instead of replacing it."
            }
        }
    } finally {
        Remove-Item -LiteralPath $download -Recurse -Force
    }
    if ($release.isDraft -and !$VerifyOnly) {
        gh release edit $tag --repo $Repo --draft=false --latest
        if ($LASTEXITCODE -ne 0) { throw "Could not publish $tag." }
        $published = Get-GitHubRelease $Repo $tag
        if (!$published -or $published.isDraft -or (Get-MissingReleaseAssets $published $tag $Hash)) {
            throw "GitHub did not confirm publication of $tag."
        }
    }
}

function Assert-WebsiteDownloads([string]$Version, [string]$Bundle) {
    $probe = [guid]::NewGuid().ToString('N')
    $download = Join-Path ([IO.Path]::GetTempPath()) $probe
    try {
        foreach ($name in 'version.txt','release-manifest.json','release-manifest.json.sig',
            'OmniStatsInstaller.msi',"releases/v$Version/OmniStatsInstaller.msi", "releases/v$Version/OmniStats.msi",
            "releases/v$Version/release-manifest.json") {
            $folder = if ($name.EndsWith('.msi')) { 'bin' } else { 'meta' }
            $expected = Get-ReleaseDigest "$Bundle/$folder/$([IO.Path]::GetFileName($name))"
            Invoke-WebRequest -UseBasicParsing -Uri "https://omnistats.org/${name}?verify=$probe" -OutFile $download -TimeoutSec 180
            if ((Get-ReleaseDigest $download) -cne $expected) { throw "Website $name differs from v$Version." }
        }
    } finally {
        if (Test-Path -LiteralPath $download) { Remove-Item -LiteralPath $download }
    }
}
