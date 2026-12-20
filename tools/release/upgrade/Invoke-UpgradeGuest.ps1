Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
if ($PSScriptRoot -ne 'C:\Lab' -or $identity.Name -notlike '*\WDAGUtilityAccount' -or
    $identity.User.Value -notlike '*-504' -or !(Test-Path -LiteralPath 'C:\Results')) {
    throw 'Only run this script through Invoke-UpgradeLab in Windows Sandbox.'
}

function Log([string]$Text) {
    Add-Content -LiteralPath 'C:\Results\steps.txt' -Value "$(Get-Date -Format o) $Text"
}

function Assert-Installed($Release) {
    foreach ($item in $plan) {
        $registered = [Upgrade.LabMsi]::MsiQueryProductState($item.ProductCode) -eq 5
        if ($registered -ne ($item.ProductCode -eq $Release.ProductCode)) { throw "Unexpected registration for $($item.Version)." }
    }
    foreach ($name in 'OmniStats.exe', 'OmniStatsUpdater.exe') {
        if ((Get-FileHash -LiteralPath "$install\$name").Hash -ne $Release.Images.$name) { throw "Wrong installed $name." }
    }
    if ((Get-Content -LiteralPath $canary -Raw) -cne $marker) { throw 'Local data changed.' }
}

function Test-Rollback($Current, [string]$Msi, $Target) {
    $options = 'REBOOT=ReallySuppress OMNISTATS_AUTOSTART=0'
    if (!$Target) { $options += ' REMOVE=ALL' }
    $txn = [uint32]0
    $eventHandle = [IntPtr]::Zero
    $rc = [Upgrade.LabMsi]::MsiBeginTransaction('OmniStatsLab', 0, [ref]$txn, [ref]$eventHandle)
    if ($rc) { throw "MsiBeginTransaction: $rc" }
    try {
        $rc = [Upgrade.LabMsi]::MsiInstallProduct($Msi, $options)
        if ($rc) { throw "MSI transaction failed before rollback: $rc" }
        if ($Target) {
            if ((Get-FileHash -LiteralPath $app).Hash -ne $Target.Images.'OmniStats.exe') { throw 'Upgrade did not replace the client.' }
        } elseif (Test-Path -LiteralPath $app) { throw 'Uninstall did not remove the client.' }
    } finally {
        $rc = [Upgrade.LabMsi]::MsiEndTransaction(0) # MSITRANSACTIONSTATE_ROLLBACK
        [void][Upgrade.LabMsi]::MsiCloseHandle($txn)
        [void][Upgrade.LabMsi]::CloseHandle($eventHandle)
    }
    if ($rc) { throw "MSI rollback failed: $rc" }
    Assert-Installed $Current
    Log "Rollback restored $($Current.Version)"
}

function Send-Response([string]$Path, [string]$File, [string]$Fault) {
    $accept = $server.AcceptTcpClientAsync()
    if (!$accept.Wait(10000)) { throw "Updater did not request $Path." }
    $client = $accept.Result
    try {
        $stream = $client.GetStream()
        $stream.ReadTimeout = 5000
        $stream.WriteTimeout = 10000
        Write-LabDownload $stream $Path $File $Fault
        if ($Fault -eq 'interrupt') {
            $limit = [DateTime]::UtcNow.AddSeconds(5)
            while (!(Test-Path -LiteralPath $download) -or !(Get-Item -LiteralPath $download).Length) {
                if ([DateTime]::UtcNow -gt $limit) { throw 'No partial download to interrupt.' }
                Start-Sleep -Milliseconds 50
            }
            $downloader = $process
            if ($prepare) {
                $downloader = Get-Process -Name OmniStatsUpdateWorker
                if ($downloader.Path -ne "$install\updates\OmniStatsUpdateWorker.exe") { throw 'Unexpected worker.' }
            }
            $downloader.Kill()
        }
    } finally { $client.Dispose() }
}

function Invoke-Scenario([string]$Case, [int]$Index, [int]$ParentId = $PID) {
    Log "$Case against $($plan[$Index].Version)"
    $target = $plan[$Index].Version
    $prepare = $Index -eq 2
    $check = $Case -in 'check', 'downgrade', 'badSignature'
    $result = "$work\version.txt"
    if (Test-Path -LiteralPath $result) { Remove-Item -LiteralPath $result }
    if ($check) { $command = "--check --result-file `"$result`"" }
    elseif ($prepare) { $command = "--prepare-update $ParentId --target-version $target" }
    else { $command = "--install-update 0 --target-version $target" }
    $server = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback, 0)
    $server.Start()
    try {
        $endpoint = "http://127.0.0.1:$($server.LocalEndpoint.Port)"
        # Windows PowerShell's Start-Process can return a null ExitCode without -Wait.
        $start = [Diagnostics.ProcessStartInfo]::new($updater, "$command --server $endpoint")
        $start.UseShellExecute = $false
        $process = [Diagnostics.Process]::Start($start)
        $dir = "C:\Lab\$Index"
        Send-Response 'release-manifest.json' "$dir\meta\release-manifest.json" ''
        $fault = if ($Case -eq 'badSignature') { 'corrupt' } else { '' }
        Send-Response 'release-manifest.json.sig' "$dir\meta\release-manifest.json.sig" $fault
        if (!$check) { Send-Response 'OmniStats.msi' "$work\$Index.msi" $Case }
        if (!$process.WaitForExit(20000)) { throw "Updater timed out on $Case." }
        $exitCode = $process.ExitCode
        if ($Case -eq 'check') {
            $expected = if ($Index -eq 0) { 1 } else { 0 }
            if ($exitCode -ne $expected -or (Get-Content -LiteralPath $result) -ne $target) { throw 'Wrong version check result.' }
        } elseif ($Case -eq 'upgrade') {
            if ($exitCode -ne 0) { throw "Update refused: $exitCode" }
        } elseif ($check) {
            if ($exitCode -ne 2 -or (Test-Path -LiteralPath $result)) { throw "$Case was not rejected." }
        } elseif ($exitCode -eq 0 -or ($Case -ne 'interrupt' -and ($exitCode -ne 1 -or (Test-Path -LiteralPath $download)))) {
            throw "$Case was not handled safely: $exitCode"
        }
    } finally {
        $server.Stop()
        Copy-Item -LiteralPath "$data\omnistats_updater_log.txt" -Destination "C:\Results\$Index-$Case.txt" -ErrorAction SilentlyContinue
    }
}

$errorText = ''
try {
    if ([Net.NetworkInformation.NetworkInterface]::GetIsNetworkAvailable() -or
        (Get-ItemPropertyValue 'HKLM:\HARDWARE\DESCRIPTION\System\BIOS' SystemProductName) -ne 'Virtual Machine') {
        throw 'Expected a disconnected Microsoft virtual machine.'
    }
    Import-Module "$PSScriptRoot\LabDownload.psm1" -Scope Local
    $plan = @(Get-Content -LiteralPath 'C:\Lab\plan.json' -Raw | ConvertFrom-Json)
    $work = "$env:TEMP\OmniStatsLab"
    $install = "$env:LOCALAPPDATA\OmniStats"
    $data = "$env:APPDATA\omnistats"
    $app = "$install\OmniStats.exe"
    $updater = "$install\OmniStatsUpdater.exe"
    $download = "$data\updates\OmniStats.msi"
    $canary = "$data\history-preservation.txt"
    $marker = [guid]::NewGuid().ToString()
    if ((Test-Path -LiteralPath $install) -or (Test-Path -LiteralPath $data)) { throw 'Expected a fresh sandbox.' }
    [void][IO.Directory]::CreateDirectory($work)
    Add-Type -Name LabMsi -Namespace Upgrade -MemberDefinition @'
[DllImport("msi.dll", CharSet=CharSet.Unicode)] public static extern int MsiQueryProductState(string product);
[DllImport("msi.dll", CharSet=CharSet.Unicode)] public static extern uint MsiInstallProduct(string path, string args);
[DllImport("msi.dll", CharSet=CharSet.Unicode)] public static extern uint MsiBeginTransaction(string name, uint flags, out uint txn, out IntPtr owner);
[DllImport("msi.dll")] public static extern uint MsiEndTransaction(int state);
[DllImport("msi.dll")] public static extern uint MsiCloseHandle(uint handle);
[DllImport("msi.dll")] public static extern int MsiSetInternalUI(int level, IntPtr hwnd);
[DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr handle);
'@
    [void][Upgrade.LabMsi]::MsiSetInternalUI(2, [IntPtr]::Zero)
    for ($i = 0; $i -lt $plan.Count; ++$i) {
        Copy-Item -LiteralPath "C:\Lab\$i\bin\OmniStats.msi" -Destination "$work\$i.msi"
        if ((Get-FileHash -LiteralPath "$work\$i.msi").Hash -ne $plan[$i].MsiHash) { throw 'Guest copy differs from verified MSI.' }
    }
    Log "Installing $($plan[0].Version)"
    $rc = [Upgrade.LabMsi]::MsiInstallProduct("$work\0.msi", 'REBOOT=ReallySuppress OMNISTATS_AUTOSTART=0')
    if ($rc) { throw "Initial installation failed: $rc" }
    [IO.File]::WriteAllText($canary, $marker)
    Assert-Installed $plan[0]
    $current = $plan[0]
    $first = if ($plan.Count -eq 1) { 0 } else { 1 }
    for ($i = $first; $i -lt $plan.Count; ++$i) {
        $next = if ($i) { $plan[$i] }
        Test-Rollback $current "$work\$i.msi" $next
        Invoke-Scenario check $i
        $parent = $null
        if ($i -eq 2) { $parent = Start-Process -FilePath $app -PassThru }
        foreach ($fault in 'badSignature', 'unavailable', 'truncated', 'interrupt', 'corrupt') {
            if ($parent) { Invoke-Scenario $fault $i $parent.Id }
            else { Invoke-Scenario $fault $i }
            Assert-Installed $current
            if ($parent -and $parent.HasExited) { throw 'Preparation closed the app before download succeeded.' }
        }
        if (!$i) { break }
        if ($parent) {
            Invoke-Scenario upgrade $i $parent.Id
            Assert-Installed $current
            if ($parent.HasExited) { throw 'Client exited before handoff.' }
            $parent.Kill()
            if (!$parent.WaitForExit(5000)) { throw 'Client did not exit after handoff.' }
        } else { Invoke-Scenario upgrade $i }
        $limit = [DateTime]::UtcNow.AddSeconds(40)
        do {
            if ([DateTime]::UtcNow -gt $limit) { throw 'MSI did not relaunch the installed client.' }
            Start-Sleep -Milliseconds 200
            $running = Get-Process -Name OmniStats -ErrorAction SilentlyContinue | Where-Object Path -eq $app
        } until ($running -and [Upgrade.LabMsi]::MsiQueryProductState($plan[$i].ProductCode) -eq 5)
        Assert-Installed $plan[$i]
        Copy-Item -LiteralPath "$data\omnistats_msi_update.log" -Destination "C:\Results\upgrade-$i.log"
        $running.Kill()
        if (!$running.WaitForExit(5000)) { throw 'Client did not exit.' }
        Invoke-Scenario downgrade ($i - 1)
        Assert-Installed $plan[$i]
        Log "Upgrade and downgrade refusal passed for $($plan[$i].Version)"
        $current = $plan[$i]
    }
    Log 'Completed'
} catch {
    $errorText = "$_ $($_.ScriptStackTrace)"
    Log $errorText
} finally {
    @{ passed = !$errorText; error = $errorText } | ConvertTo-Json | Set-Content -LiteralPath 'C:\Results\tmp.json' -Encoding UTF8
    Rename-Item -LiteralPath 'C:\Results\tmp.json' -NewName 'done.json'
}
