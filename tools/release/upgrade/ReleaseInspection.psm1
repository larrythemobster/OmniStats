Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Get-InstallerInfo([string]$Path) {
    $installer = New-Object -ComObject WindowsInstaller.Installer
    $db = $installer.OpenDatabase($Path, 0) # msiOpenDatabaseModeReadOnly
    $fields = @{}
    try {
        $summary = $db.SummaryInformation(0)
        try { $template = $summary.Property(7) }
        finally { [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($summary) }
        foreach ($query in 'SELECT Property, Value FROM Property',
                           'SELECT Action, Sequence FROM InstallExecuteSequence',
                           'SELECT FileName, Version FROM File',
                           'SELECT * FROM LaunchCondition') {
            $view = $db.OpenView($query)
            try {
                [void]$view.Execute()
                while ($row = $view.Fetch()) {
                    $key = $row.StringData(1).Split('|')[-1]
                    $fields[$key] = $row.StringData(2)
                }
            } finally {
                [void]$view.Close()
                [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($view)
            }
        }
        $cleanupOnCommit = $false
        $view = $db.OpenView('SELECT `Type`, `Target` FROM `CustomAction` WHERE `Action` = ''CleanUpOmniStats''')
        try {
            [void]$view.Execute()
            $action = $view.Fetch()
            # In-script, commit, and impersonating the user who installed the package.
            $cleanupOnCommit = $action -and ($action.IntegerData(1) -band 0xE00) -eq 0x600 -and $action.StringData(2) -ceq '--cleanup-uninstall'
        } finally {
            [void]$view.Close()
            [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($view)
        }
        $view = $db.OpenView('SELECT `Condition` FROM `InstallExecuteSequence` WHERE `Action` = ''CleanUpOmniStats''')
        try {
            [void]$view.Execute()
            $sequence = $view.Fetch()
            $cleanupOnCommit = $cleanupOnCommit -and $sequence -and
                $sequence.StringData(1) -ceq 'Installed AND REMOVE~="ALL" AND NOT UPGRADINGPRODUCTCODE'
        } finally {
            [void]$view.Close()
            [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($view)
        }
        $view = $db.OpenView('SELECT VersionMin, Attributes, ActionProperty FROM Upgrade')
        try {
            [void]$view.Execute()
            $detectsNewer = $false
            while ($row = $view.Fetch()) {
                if ($row.StringData(1) -eq $fields.ProductVersion -and $row.IntegerData(2) -eq 2 -and
                    $row.StringData(3) -eq 'WIX_DOWNGRADE_DETECTED') { $detectsNewer = $true }
            }
        } finally {
            [void]$view.Close()
            [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($view)
        }
        [pscustomobject]@{
            ProductName = $fields.ProductName
            ProductCode = $fields.ProductCode
            Template = $template
            Windows10X64 = $template -cmatch '^x64;' -and
                $fields.ContainsKey('Installed OR (VersionNT64 AND MsiAMD64 AND OMNISTATS_WINDOWS_BUILD >= 10240)')
            UninstallCleanup = $cleanupOnCommit
            UpgradeCode = $fields.UpgradeCode
            Version = $fields.ProductVersion
            AppVersion = $fields['OmniStats.exe']
            UpdaterVersion = $fields['OmniStatsUpdater.exe']
            BlocksDowngrade = $detectsNewer -and $fields.ContainsKey('NOT WIX_DOWNGRADE_DETECTED')
            TransactionalRemoval = [int]$fields.InstallInitialize -gt 0 -and
                [int]$fields.RemoveExistingProducts -gt [int]$fields.InstallInitialize -and
                [int]$fields.RemoveExistingProducts -lt [int]$fields.InstallFinalize
        }
    } finally {
        [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($db)
        [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($installer)
    }
}

function Get-Pins([string]$Config, [string]$Name) {
    $pins = [regex]::Matches($Config, "(?:CURRENT|NEXT)_$Name\s*=\s*`"([0-9a-fA-F]{64})`"")
    if (!$pins.Count) { throw "No $Name configured in SigningConfig.hpp." }
    foreach ($pin in $pins) { $pin.Groups[1].Value }
}

function Assert-SignedFile([string]$Path, [string[]]$Pins) {
    $signature = Get-AuthenticodeSignature -LiteralPath $Path
    # PowerShell reports CERT_E_UNTRUSTEDROOT as UnknownError for the pinned self-signed publisher.
    $untrustedRoot = [ComponentModel.Win32Exception]::new(-2146762487).Message
    if (!$signature.SignerCertificate -or ($signature.Status -ne 'Valid' -and
        ($signature.Status -ne 'UnknownError' -or $signature.StatusMessage -ne $untrustedRoot))) {
        throw "Invalid Authenticode signature on $Path. $($signature.StatusMessage)"
    }
    $sha = [Security.Cryptography.SHA256]::Create()
    try { $digest = [BitConverter]::ToString($sha.ComputeHash($signature.SignerCertificate.RawData)).Replace('-', '') }
    finally { $sha.Dispose() }
    if ($Pins -notcontains $digest) { throw "Unrecognized signing certificate on $Path." }
    if ($signature.Status -eq 'Valid') { return 'Project pin matched. Windows accepts the chain on this machine.' }
    return 'Project pin matched. Windows does not trust the certificate root.'
}

function Get-VerifiedRelease([string]$Directory, [ValidateNotNullOrEmpty()][string]$Verifier = "$PSScriptRoot\..\..\..\out\windows-release\Release\OmniStatsReleaseSigner.exe") {
    $client = (Resolve-Path "$PSScriptRoot\..\..\..").Path
    $config = Get-Content -LiteralPath "$client\src\network\http\SigningConfig.hpp" -Raw
    $Verifier = (Resolve-Path -LiteralPath $Verifier).Path
    $manifest = "$Directory\meta\release-manifest.json"
    $valid = $false
    foreach ($key in Get-Pins $config 'RELEASE_PUBLIC_KEY_HEX') {
        $arguments = "verify `"$manifest`" `"$manifest.sig`" $key"
        $start = [Diagnostics.ProcessStartInfo]::new($Verifier, $arguments)
        $start.UseShellExecute = $false
        $start.CreateNoWindow = $true
        $process = [Diagnostics.Process]::Start($start)
        try {
            if (!$process.WaitForExit(10000)) { throw 'Manifest verifier timed out.' }
            if ($process.ExitCode -eq 0) { $valid = $true; break }
        } finally { $process.Dispose() }
    }
    if (!$valid) { throw 'Invalid release manifest signature.' }
    $release = Get-Content -LiteralPath $manifest -Raw | ConvertFrom-Json
    if ($release.version -cnotmatch '^\d+\.\d+\.\d+$' -or
        $release.msi_url -cnotin 'OmniStats.msi', "releases/v$($release.version)/OmniStats.msi") {
        throw 'Expected a three-part version and a local OmniStats.msi URL for that version.'
    }
    $msi = "$Directory\bin\OmniStats.msi"
    if ((Get-FileHash -LiteralPath $msi).Hash -ne $release.msi_sha256) { throw 'MSI does not match signed manifest.' }
    $pins = @(Get-Pins $config 'CERT_SHA256')
    $msiStatus = Assert-SignedFile $msi $pins
    $package = Get-InstallerInfo $msi
    if ($package.ProductName -ne 'OmniStats' -or $package.UpgradeCode -ne '{BF1EA8B0-8C2F-48EB-BF8C-1E24BC30CDFF}' -or
        !$package.BlocksDowngrade -or $package.Version -ne $release.version) { throw 'Wrong MSI identity, version or downgrade policy.' }
    $hashes = @{}
    $imageStatus = @{}
    foreach ($name in 'OmniStats.exe', 'OmniStatsUpdater.exe') {
        $path = "$Directory\bin\$name"
        $imageStatus[$name] = Assert-SignedFile $path $pins
        $version = (Get-Item -LiteralPath $path).VersionInfo.FileVersion
        if ($version -ne "$($release.version).0" -or $package.AppVersion -ne $version -or $package.UpdaterVersion -ne $version) {
            throw "MSI and executable versions disagree for $name."
        }
        $hashes[$name] = (Get-FileHash -LiteralPath $path).Hash
    }
    [pscustomobject]@{
        Version = $release.version
        ProductCode = $package.ProductCode
        MsiPath = $release.msi_url
        Template = $package.Template
        Windows10X64 = $package.Windows10X64
        UninstallCleanup = $package.UninstallCleanup
        TransactionalRemoval = $package.TransactionalRemoval
        Manifest = 'Verified with a project release key. MSI SHA-256 matches.'
        MsiSignature = $msiStatus
        AppSignature = $imageStatus['OmniStats.exe']
        UpdaterSignature = $imageStatus['OmniStatsUpdater.exe']
        MsiHash = $release.msi_sha256
        Images = $hashes
    }
}

Export-ModuleMember -Function Get-InstallerInfo, Get-VerifiedRelease
