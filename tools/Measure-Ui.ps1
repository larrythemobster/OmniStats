<#
.SYNOPSIS
Compare native Settings routes and capture the client UI with sample data.
.EXAMPLE
./tools/Measure-Ui.ps1 -Name baseline -Gallery
# Rebuild OmniStatsTests after each UI change, then compare against the best run.
./tools/Measure-Ui.ps1 -Name compact -Against baseline -Gallery
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidatePattern('^[A-Za-z0-9][A-Za-z0-9_-]*$')][string]$Name,
    [ValidatePattern('^[A-Za-z0-9][A-Za-z0-9_-]*$')][string]$Against,
    [switch]$Gallery,
    [string]$TestExe = 'out/windows-release/Release/OmniStatsTests.exe'
)
$ErrorActionPreference = 'Stop'
$previousCapture = $env:OMNISTATS_CAPTURE_DIR
Push-Location (Split-Path $PSScriptRoot)
try {
    $root = Join-Path $PWD 'out/windows-release/ui-climb'
    $output = Join-Path $root $Name
    if (Test-Path $output) { throw "Run '$Name' exists. Choose a new name to preserve its results." }
    if ($Against) {
        $previous = Get-Content -Raw -LiteralPath (Join-Path $root "$Against/metrics.json") | ConvertFrom-Json
    }
    $null = New-Item -Type Directory -Path $output
    $filter = 'RmlUiControllerStateTest.SettingsTaskPaths'
    $env:OMNISTATS_CAPTURE_DIR = $null
    if ($Gallery) {
        $env:OMNISTATS_CAPTURE_DIR = Join-Path $output 'captures'
        $filter += ':UiCapture.EmitGuideScreenshots:UiCapture.EmitOverlayAndDashboardScreenshots:UiCapture.EmitHistoryAndDetailScreenshots:UiCapture.EmitInsights*:UiCapture.EmitProPanel*:RmlUiControllerStateTest.StreamingSettingsShowBrowserSourceControls'
    }
    & $TestExe "--gtest_filter=$filter" "--gtest_output=xml:$output/measure.xml" --gtest_brief=1
    if ($LASTEXITCODE) { throw 'Native UI checks failed.' }
    [xml]$report = Get-Content -Raw -LiteralPath "$output/measure.xml"
    if ($report.SelectNodes('//skipped').Count) { throw 'A required native UI check was skipped.' }
    $metrics = [ordered]@{}
    foreach ($entry in $report.SelectNodes("//testcase[@name='SettingsTaskPaths']/properties/property")) {
        $metrics[$entry.name] = [int]$entry.value
    }
    if (!$metrics.Contains('home_choices')) { throw 'Missing SettingsTaskPaths metrics. Rebuild OmniStatsTests.' }
    $metrics | ConvertTo-Json | Set-Content -LiteralPath "$output/metrics.json" -Encoding UTF8
    Write-Host "Results: $output"
    if (!$Against) { $metrics; return }
    if (Compare-Object @($previous.psobject.Properties.Name) @($metrics.Keys)) { throw 'Different task sets. Recapture the baseline.' }
    $increased = @()
    $reduced = $false
    $changes = foreach ($key in $metrics.Keys) {
        $old = $previous.$key
        $new = $metrics[$key]
        if ($new -eq $old) { continue }
        if ($new -gt $old) { $increased += $key }
        if ($new -lt $old) { $reduced = $true }
        [PSCustomObject]@{ Metric = $key; Before = $old; After = $new }
    }
    $changes | Format-Table -AutoSize
    if ($increased) { throw "Regression: $($increased -join ', '). Review the tradeoff before keeping this run." }
    if (!$reduced) { Write-Host 'Tie. Keep the incumbent.'; return }
    Write-Host 'Fewer controls or navigation steps, with no measured regression. Review the captures before promoting.'
} finally {
    $env:OMNISTATS_CAPTURE_DIR = $previousCapture
    Pop-Location
}
