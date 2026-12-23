#Requires -Version 5.1
# Render only the native test window on a private desktop. Never launch a
# release installer or interact with an installation on the test machine.
[CmdletBinding()]
param(
    [string]$WindowPath = "$PSScriptRoot\..\..\..\build\windows\distribution\tools\Release\test_installer_window.exe",
    [Parameter(Mandatory)][string]$OutputDirectory
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$worker = Get-Item -LiteralPath $WindowPath
if ($worker.PSIsContainer -or $worker.Name -ne 'test_installer_window.exe' -or
    ($worker.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
    throw 'Use the native test_installer_window.exe test target.'
}
$out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputDirectory)
$temp = [IO.Path]::GetFullPath([IO.Path]::GetTempPath()).TrimEnd('\')
$out = [IO.Path]::GetFullPath($out).TrimEnd('\')
if (!$out.StartsWith("$temp\", [StringComparison]::OrdinalIgnoreCase)) {
    throw 'Select a dedicated preview directory under the system temporary directory.'
}
for ($part = [IO.DirectoryInfo]::new($out); $part.FullName -ne $temp; $part = $part.Parent) {
    if ($part.Exists -and ($part.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Unexpected link at $part"
    }
}
[void][IO.Directory]::CreateDirectory($out)
if ([IO.Directory]::GetFileSystemEntries($out).Length) { throw 'Use an empty preview directory.' }

& "$PSScriptRoot\Invoke-PreviewDesktop.ps1" -ScriptBlock {
    param($Tool,$Out)
    & $Tool --preview $Out
    if ($LASTEXITCODE) { throw "Native preview failed ($LASTEXITCODE)." }
} -ArgumentList $worker.FullName,$out

$pages = Get-Content -Raw -Encoding UTF8 -LiteralPath "$out\layout.json" | ConvertFrom-Json
$expected = @(
    'Install','Legacy','Upgrade','Repair','Uninstall',
    'Progress','ProgressExpanded','Finish','FinishExpanded','Restart','Elevated','Failure',
    'UninstallProgress','UninstallExpanded','Uninstalled','UninstalledExpanded','UninstallFailure'
)
if ($pages.Count -ne $expected.Count) { throw "Unexpected preview count: $($pages.Count)" }
foreach ($name in $expected) {
    $page = @($pages | Where-Object Name -eq $name)
    if ($page.Count -ne 1 -or !(Test-Path -PathType Leaf -LiteralPath "$out\$name.png")) {
        throw "Missing preview $name"
    }
    Write-Output ("{0}: 1 window, {1}x{2}, {3} controls" -f $name,$page[0].Width,$page[0].Height,$page[0].Controls.Count)
}
$pairs = @{
    Progress = 'ProgressExpanded'
    Finish = 'FinishExpanded'
    UninstallProgress = 'UninstallExpanded'
    Uninstalled = 'UninstalledExpanded'
}
foreach ($base in $pairs.Keys) {
    $collapsed = $pages | Where-Object Name -eq $base
    $expanded = $pages | Where-Object { $_.Name -eq $pairs[$base] }
    if ($expanded.Width -ne $collapsed.Width -or $expanded.Height -le $collapsed.Height) {
        throw "Details did not expand vertically for $base."
    }
}
Write-Output "Preview images and bounds: $out"
