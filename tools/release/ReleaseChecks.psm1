Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Invoke-ReleaseGit([string]$Root, [string[]]$Arguments) {
    $output = git -C $Root @Arguments
    if ($LASTEXITCODE -ne 0) { throw "git $($Arguments[0]) failed in $Root." }
    return $output
}

function Get-CleanRevision([string]$Root, [string]$Expected) {
    if (!(Test-Path -LiteralPath (Join-Path $Root '.git'))) { throw "Missing checkout: $Root." }
    $revision = Invoke-ReleaseGit $Root @('rev-parse','--verify','HEAD')
    if ($Expected -and $revision -cne $Expected) { throw "Expected $Expected in $Root, found $revision." }
    if (Invoke-ReleaseGit $Root @('status','--porcelain','--untracked-files=all','--ignore-submodules=none')) {
        throw "Commit or remove local changes in $Root before release."
    }
    return $revision
}

function Get-ReleaseSources([string]$Client, [string]$Web, $Expected) {
    $sources = [ordered]@{ client = Get-CleanRevision $Client; pro = $null; private = $null; web = $null }
    foreach ($module in 'pro','private') {
        $entry = Invoke-ReleaseGit $Client @('ls-tree',$sources.client,'--',$module)
        $path = Join-Path $Client $module
        if ($entry -cnotmatch '^160000 commit ([0-9a-f]{40})\t' -or !$entry -or
            !(Test-Path -LiteralPath (Join-Path $path 'CMakeLists.txt') -PathType Leaf)) {
            throw "Initialize the $module submodule at its recorded gitlink before release."
        }
        $sources[$module] = Get-CleanRevision $path $Matches[1]
    }
    if ($Web) {
        $sources.web = Get-CleanRevision $Web
        if (!(Test-Path -LiteralPath (Join-Path $Web 'deploy.ps1') -PathType Leaf)) { throw 'Web deploy script missing.' }
    }
    if ($Expected) {
        foreach ($name in $sources.Keys) {
            if ($sources[$name] -cne $Expected.$name) { throw "Release source changed: $name." }
        }
    }
    return $sources
}

function Get-ReleaseVersion([string]$Client) {
    $version = (Get-Content -LiteralPath (Join-Path $Client 'vcpkg.json') -Raw | ConvertFrom-Json).version
    if ($version -cnotmatch '^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$') { throw 'Expected X.Y.Z in vcpkg.json.' }
    $notes = Get-Content -LiteralPath (Join-Path $Client 'resources/whats-new.txt') -Encoding UTF8 -TotalCount 1
    if (!$notes -or $notes.Trim() -cne $version) { throw "resources/whats-new.txt must start with $version." }
    return $version
}

function Select-ReleaseBump([string]$Version, [string[]]$Log) {
    $bumps = @($Log | Where-Object { $_ -and ($_ -split "`t",2)[1] -ceq "chore(release): bump version to $Version" })
    if ($bumps.Count -ne 1) { throw "No unique release source for v$Version. Fetch the release tag first." }
    return ($bumps[0] -split "`t",2)[0]
}

function Get-ReleaseBlogSource([string]$Client, [string]$Version, [string]$ExpectedCommit) {
    if ($Version -cnotmatch '^[0-9]+\.[0-9]+\.[0-9]+$') { throw 'Expected release version X.Y.Z.' }
    $tag = "refs/tags/v$Version"
    if (Invoke-ReleaseGit $Client @('tag','--list',"v$Version")) {
        $commit = Invoke-ReleaseGit $Client @('rev-parse','--verify',"$tag^{commit}")
    } else {
        $subject = "chore(release): bump version to $Version"
        $log = Invoke-ReleaseGit $Client @('log','--format=%H%x09%s','--fixed-strings',"--grep=$subject",'HEAD')
        $commit = Select-ReleaseBump $Version $log
    }
    if ($ExpectedCommit -and $ExpectedCommit -cne $commit) { throw "Release source does not match $ExpectedCommit." }
    $manifest = (Invoke-ReleaseGit $Client @('show',"${commit}:vcpkg.json")) -join "`n" | ConvertFrom-Json
    if ($manifest.version -cne $Version) { throw "Release source $commit does not contain v$Version." }
    return [pscustomobject]@{
        Commit = $commit
        ReleasedAt = Invoke-ReleaseGit $Client @('show','-s','--format=%cI',$commit)
        Historical = $commit -cne (Invoke-ReleaseGit $Client @('rev-parse','--verify','HEAD'))
    }
}

function Assert-ReleaseNotes([string]$Notes, [string]$Digest) {
    $lines = [regex]::Matches($Notes, '(?im)^SHA-256\s*\(`?OmniStatsInstaller\.msi`?\):\s*`?([a-f0-9]{64})`?\s*$')
    if ($lines.Count -ne 1 -or $lines[0].Groups[1].Value -ne $Digest) {
        throw 'Installer hash in release notes does not match. Never replace a published installer.'
    }
}

function Get-ReleaseDigest([string]$Path) {
    $stream = [IO.File]::OpenRead($Path)
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        return [BitConverter]::ToString($sha.ComputeHash($stream)).Replace('-','').ToLowerInvariant()
    } finally {
        $stream.Dispose()
        $sha.Dispose()
    }
}

function Assert-ReleaseNotices([string]$Bin) {
    $text = [IO.File]::ReadAllText((Join-Path $Bin 'THIRD_PARTY_NOTICES.txt'))
    if ([string]::IsNullOrWhiteSpace($text) -or $text -match 'NOT FOR REDISTRIBUTION') {
        throw 'Incomplete third-party notices. Supply the original license texts before packaging.'
    }
}

function Get-ReleaseChecksums([string]$Bundle) {
    foreach ($name in 'OmniStats.exe','OmniStatsUpdater.exe','THIRD_PARTY_NOTICES.txt','discord_partner_sdk.dll',
        'libcurl-impersonate.dll','zlib.dll','OmniStatsInstaller.msi','OmniStats.msi') {
        $digest = Get-ReleaseDigest "$Bundle/bin/$name"
        "$digest  $name"
        if ($name -match '\.(exe|msi)$') {
            $checksum = "$Bundle/bin/$name.sha256"
            if ([IO.File]::ReadAllText($checksum) -cne $digest) { throw "Invalid checksum for $name." }
            "$(Get-ReleaseDigest $checksum)  $name.sha256"
        }
    }
    foreach ($name in 'version.txt','release-manifest.json','release-manifest.json.sig') {
        "$(Get-ReleaseDigest "$Bundle/meta/$name")  $name"
    }
}

function Assert-ReleaseBundle([string]$Bundle, [string]$Version, $Sources) {
    Assert-ReleaseNotices "$Bundle/bin"
    $manifest = Get-Content -LiteralPath "$Bundle/meta/release-manifest.json" -Raw | ConvertFrom-Json
    if ($manifest.version -cne $Version -or [IO.File]::ReadAllText("$Bundle/meta/version.txt") -cne $Version -or
        $manifest.msi_url -cne "releases/v$Version/OmniStats.msi") { throw 'Wrong release version or installer URL.' }
    foreach ($name in 'client','private','pro','web') {
        if ($manifest.sources.$name -cne $Sources.$name) { throw "Archived release has a different $name revision." }
    }
    $sums = Get-ReleaseChecksums $Bundle
    if ([IO.File]::ReadAllText("$Bundle/release.sha256") -cne (($sums -join "`n") + "`n")) { throw 'Archived artifacts changed.' }
    foreach ($name in 'OmniStats.msi','OmniStatsInstaller.msi') {
        if ([IO.File]::ReadAllText("$Bundle/bin/$name.sha256") -cne $manifest.msi_sha256) { throw 'Installer differs from signed manifest.' }
    }
    Assert-ReleaseNotes ([IO.File]::ReadAllText("$Bundle/release-notes.md")) $manifest.msi_sha256
    return $manifest.msi_sha256
}

function Assert-ReleaseSuites([string[]]$Registered, [switch]$Public) {
    $required = @('OmniStatsTests')
    if (!$Public) { $required += 'OmniStatsProTests','OmniNetTests' }
    foreach ($suite in $required) {
        if ($Registered -cnotcontains $suite) { throw "Missing release test suite: $suite." }
    }
}

function Get-ReleaseBuildRoot([string]$Client) {
    return Join-Path $Client 'out/official/windows-release'
}

function Enter-ReleaseBuildLock([string]$Client) {
    $directory = Split-Path (Get-ReleaseBuildRoot $Client)
    [void][IO.Directory]::CreateDirectory($directory)
    return [IO.File]::Open((Join-Path $directory 'build.lock'), [IO.FileMode]::OpenOrCreate,
                           [IO.FileAccess]::ReadWrite, [IO.FileShare]::None)
}

function Invoke-ReleaseBuild([string]$Client, [string]$Build, [switch]$Public, [switch]$BuildOnly) {
    $enabled = if ($Public) { 'OFF' } else { 'ON' }
    $oldFilter = $env:GTEST_FILTER
    Push-Location -LiteralPath $Client
    try {
        cmake --preset windows-release -B $Build -DBUILD_TESTING=ON -DOMNISTATS_BUILD_UPDATER=ON `
            "-DOMNISTATS_OFFICIAL_RELEASE=$enabled" "-DOMNISTATS_ENABLE_DISCORD=$enabled" `
            "-DOMNISTATS_USE_PRO_MODULE=$enabled" "-DOMNISTATS_USE_PRIVATE_SERVICES=$enabled"
        if ($LASTEXITCODE -ne 0) { throw 'CMake configuration failed.' }
        cmake --build $Build --config Release --parallel
        if ($LASTEXITCODE -ne 0) { throw 'Release build failed.' }
        $plan = ctest --test-dir $Build -C Release --show-only=json-v1
        if ($LASTEXITCODE -ne 0) { throw 'Could not list CTest suites.' }
        $registered = ($plan -join "`n" | ConvertFrom-Json).tests
        Assert-ReleaseSuites @($registered | ForEach-Object Name) -Public:$Public
        if (!$BuildOnly) {
            $env:GTEST_FILTER = '-CurlRealNetworkTest.*'
            ctest --test-dir $Build -C Release --no-tests=error --output-on-failure
            if ($LASTEXITCODE -ne 0) { throw 'CTest failed.' }
        }
        if (!$Public) {
            Set-Location -LiteralPath replay-analysis
            $cargoArgs = @('test', '--release', '--locked', '--target-dir', (Join-Path $Build 'replay-analysis'))
            if ($BuildOnly) { $cargoArgs += '--no-run' }
            cargo @cargoArgs
            if ($LASTEXITCODE -ne 0) { throw 'Rust replay tests failed to build or run.' }
        }
    } finally {
        $env:GTEST_FILTER = $oldFilter
        Pop-Location
    }
}

function Invoke-ClientReleaseBuilds([string]$Client, [string]$Version, [switch]$BuildOnly) {
    if (!$env:VCPKG_ROOT) { $env:VCPKG_ROOT = 'C:\vcpkg' }
    $build = Get-ReleaseBuildRoot $Client
    Invoke-ReleaseBuild $Client "$build-public" -Public -BuildOnly:$BuildOnly
    Invoke-ReleaseBuild $Client $build -BuildOnly:$BuildOnly
    $bin = Join-Path $build 'Release'
    Assert-ReleaseNotices $bin
    foreach ($exe in 'OmniStats.exe','OmniStatsUpdater.exe') {
        $info = (Get-Item -LiteralPath (Join-Path $bin $exe)).VersionInfo
        if ($info.FileVersion -ne "$Version.0" -or $info.ProductVersion -ne "$Version.0") {
            throw "$exe does not contain version $Version.0."
        }
    }
}
