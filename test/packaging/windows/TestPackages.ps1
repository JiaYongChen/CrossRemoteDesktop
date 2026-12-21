#Requires -Version 5.1
# Read-only MSI database access. No administrative install or executable launch.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$BuildPath)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$BuildPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($BuildPath)
$platform = [IO.DirectoryInfo]::new($BuildPath)
if ($platform.Name -ne 'windows') { throw 'Expected the shared Windows build directory.' }
$root = [IO.Path]::GetFullPath("$PSScriptRoot\..\..\..")
$packaging = Join-Path $root 'packaging\windows'
$base = $platform.Parent.FullName
if ($base -eq "$root\build") { $base = $root }
$distribution = [IO.Path]::GetFullPath("$BuildPath\distribution")
$output = Join-Path $root 'distribute\windows'
$version = [Diagnostics.FileVersionInfo]::GetVersionInfo("$distribution\Installed\Release\UltraDesktop.exe")
$prefix = "UltraDesktop-$($version.ProductVersion)-Windows-x64"
$work = Join-Path ([IO.Path]::GetTempPath()) ('ud-verify-' + [guid]::NewGuid().ToString('N'))
$tools = "$distribution\tools\Release"
$release = Join-Path $base 'bin\release\windows'
$service = @('UltraDesktopService.exe','UltraDesktopAgent.exe','UltraDesktopCredentialProvider.dll')
$common = @('UltraDesktop.exe','Qt6Core.dll','Qt6Gui.dll','Qt6Widgets.dll','Qt6Network.dll',
    'Qt6OpenGL.dll','Qt6OpenGLWidgets.dll','Qt6Concurrent.dll','Qt6Svg.dll',
    'libssl-3-x64.dll','libcrypto-3-x64.dll','turbojpeg.dll','nvjpeg64_12.dll','cudart64_12.dll',
    'platforms\qwindows.dll','imageformats\qjpeg.dll','imageformats\qsvg.dll',
    'iconengines\qsvgicon.dll','styles\qmodernwindowsstyle.dll','tls\qopensslbackend.dll',
    'tls\qcertonlybackend.dll','tls\qschannelbackend.dll','translations\zh_CN.qm',
    'translations\en_US.qm','translations\qtbase_zh_CN.qm','msvcp140.dll','vcruntime140.dll','vcruntime140_1.dll')

function Assert-Equal($Value, $Expected, [string]$Label) {
    if ($Value -cne $Expected) { throw "$Label expected '$Expected', got '$Value'." }
}

function Get-Table([string]$Table, [string]$Key, [string]$Value) {
    $view = $db.OpenView(('SELECT `{0}`, `{1}` FROM `{2}`' -f $Key,$Value,$Table))
    [void]$view.Execute()
    $result = @{}
    while ($record = $view.Fetch()) {
        $result.Add($record.StringData(1),$record.StringData(2))
    }
    [void]$view.Close()
    return $result
}

function Export-Stream([string]$Table, [string]$Name, [string]$Path) {
    $view = $db.OpenView(('SELECT `Name`, `Data` FROM `{0}`' -f $Table))
    [void]$view.Execute()
    while ($record = $view.Fetch()) {
        if ($record.StringData(1) -ne $Name) { continue }
        $length = $record.DataSize(2)
        $stream = [IO.File]::Create($Path)
        try {
            while ($length -gt 0) {
                $text = $record.ReadStream(2,[Math]::Min($length,262144),1)
                if (!$text.Length) { throw "Truncated $Name" }
                $bytes = [Text.Encoding]::GetEncoding(28591).GetBytes($text)
                $stream.Write($bytes,0,$bytes.Length)
                $length -= $bytes.Length
            }
        } finally { $stream.Dispose() }
        [void]$view.Close()
        return
    }
    throw "Missing $Name"
}

function Compare-Payload([hashtable]$Paths,[string]$Edition) {
    $expected = $common
    if ($Edition -eq 'Installed') { $expected += $service + @('uninstall.exe') }
    foreach ($name in $expected) {
        if (!$Paths.ContainsKey($name)) { throw "$Edition missing $name" }
    }
    foreach ($file in $Paths.Keys) {
        if ($file -notin $expected -and $file -notmatch '^(msvcp140|vcruntime140|concrt140)(_\w+)?\.dll$') {
            throw "Unexpected file in $Edition package: $file"
        }
        $source = "$distribution\$Edition\Release\$file"
        if ($file -in $service -or $file.StartsWith('translations\')) { $source = "$release\$file" }
        elseif ($file -eq 'uninstall.exe') { $source = "$tools\$file" }
        elseif ($file -match '^(msvcp140|vcruntime140|concrt140)') { continue }
        Assert-Equal (Get-FileHash -LiteralPath $Paths[$file]).Hash (Get-FileHash -LiteralPath $source).Hash $file
    }
    Write-Host "Verified $Edition payload ($($Paths.Count) files)"
}

[void][IO.Directory]::CreateDirectory($work)
try {
    $checks = [IO.File]::ReadAllLines("$output\SHA256SUMS.txt")
    foreach ($name in "$prefix.msi","$prefix-Portable.zip") {
        $hash = (Get-FileHash -LiteralPath "$output\$name").Hash
        if ("$hash  $name" -notin $checks) { throw "Checksum mismatch for $name" }
    }
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    [IO.Compression.ZipFile]::ExtractToDirectory("$output\$prefix-Portable.zip","$work\zip")
    $portable = @{}
    foreach ($file in Get-ChildItem "$work\zip" -File -Recurse -Force) {
        $portable.Add($file.FullName.Substring($work.Length + 5),$file.FullName)
    }
    Compare-Payload $portable Portable
    $installer = New-Object -ComObject WindowsInstaller.Installer
    $db = $installer.OpenDatabase("$output\$prefix.msi",0)
    Assert-Equal $db.SummaryInformation(0).Property(7) 'x64;2052' Template
    $properties = Get-Table Property Property Value
    Assert-Equal $properties.ProductVersion $version.ProductVersion ProductVersion
    Assert-Equal $properties.UDTechnicalVersion $version.FileVersion FileVersion
    Assert-Equal $properties.ALLUSERS '1' Machine
    if ($properties['UDERASE'] -or $properties['ARPNOREMOVE']) { throw 'Unexpected uninstall defaults' }
    $header = [IO.File]::ReadAllText("$packaging\Products.h")
    if (!$header.Contains($properties.UpgradeCode)) { throw 'UpgradeCode mismatch' }
    $actions = Get-Table CustomAction Action Target
    Assert-Equal $actions.UDOptions 'ShowOptions' Dialog
    $ui = Get-Table InstallUISequence Action Condition
    Assert-Equal $ui.UDOptions 'UILevel = 5' Interactive
    $steps = Get-Table InstallExecuteSequence Action Sequence
    $last = 0
    foreach ($step in 'UDPlan','InstallInitialize','UDRollback','UDPrepare','UDRemove','RemoveFiles','InstallFiles',
            'UDStopNew','UDApply','UDCommit','InstallExecute','RemoveExistingProducts','InstallFinalize') {
        $current = [int]$steps[$step]
        if ($current -le $last) { throw "Invalid transaction order at $step" }
        $last = $current
    }
    Export-Stream Binary Actions "$work\actions.dll"
    Assert-Equal (Get-FileHash "$work\actions.dll").Hash (Get-FileHash "$tools\ud_actions.dll").Hash Maintenance
    $data = [IO.File]::ReadAllBytes("$work\actions.dll")
    $strings = [Text.Encoding]::Unicode.GetString($data)
    $bytes = [Text.Encoding]::GetEncoding(28591)
    $resources = $bytes.GetString($data)
    $scripts = @("$packaging\installer\Maintenance.ps1", "$packaging\installer\ServiceLifecycle.ps1",
                 "$root\src\unattended\windows\Manage-Unattended.ps1")
    foreach ($scriptFile in $scripts) {
        if (!$resources.Contains($bytes.GetString([IO.File]::ReadAllBytes($scriptFile)))) {
            throw "Missing or obsolete embedded maintenance script: $scriptFile"
        }
    }
    if (!$strings.Contains('同时删除个人数据') -or !$strings.Contains('选择安装目录') -or
        $strings.Contains('卸载后将移除以下组件')) { throw 'Unexpected dialog resources' }
    Export-Stream _Streams payload.cab "$work\payload.cab"
    [void][IO.Directory]::CreateDirectory("$work\cab")
    & "$env:SystemRoot\System32\expand.exe" '-F:*' "$work\payload.cab" "$work\cab" | Out-Null
    if ($LASTEXITCODE) { throw 'Cannot expand payload.' }
    $dirs = Get-Table Directory Directory DefaultDir
    $components = Get-Table Component Component Directory_
    $guids = Get-Table Component Component ComponentId
    $keys = Get-Table File File Component_
    $names = Get-Table File File FileName
    $paths = @{}
    foreach ($id in $names.Keys) {
        $dir = $components[$keys[$id]]
        $name = $names[$id].Split('|')[-1]
        if ($dir -ne 'INSTALLDIR') { $name = $dirs[$dir].Split('|')[-1] + '\' + $name }
        if ($name -eq 'uninstall.exe' -and !$header.Contains($guids[$keys[$id]])) { throw 'Launcher GUID mismatch' }
        $paths.Add($name,"$work\cab\$id")
    }
    Assert-Equal $paths.Count @(Get-ChildItem "$work\cab" -File).Count 'Cabinet count'
    Compare-Payload $paths Installed
    # Reconstruct the service's receipt from the actual cabinet in manifest order.
    $manifest = [IO.File]::ReadAllLines("$BuildPath\unattended\Release\UpdateManifest.h")
    if (!($manifest -cmatch '\bConfiguration\[\] = "Release"')) { throw 'Incorrect service configuration.' }
    $digests = foreach ($line in $manifest) {
        if ($line -match '^\s+"([^"]+)",$') {
            $key = $Matches[1].Replace('/','\')
            (Get-FileHash -LiteralPath $paths[$key] -Algorithm SHA256).Hash
        }
    }
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        $digest = [BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::ASCII.GetBytes($digests -join ''))).Replace('-','').ToLowerInvariant()
        if (!($manifest -match $digest) -or !$resources.Contains($digest)) {
            throw 'Installed service payload does not match its approved digest.'
        }
    } finally { $sha.Dispose() }
    if ((Get-FileHash $paths['UltraDesktop.exe']).Hash -eq (Get-FileHash $portable['UltraDesktop.exe']).Hash) {
        throw 'Same executable packaged for two different profiles.'
    }
    Write-Host "Verified x64 MSI $($version.ProductVersion) / $($version.FileVersion), uninstall entry, UI and transaction order."
} finally {
    $actual = (Resolve-Path -LiteralPath $work).ProviderPath
    if ($actual -eq $work -and [IO.Path]::GetFileName($actual) -match '^ud-verify-[0-9a-f]{32}$' -and
        !([IO.File]::GetAttributes($actual) -band [IO.FileAttributes]::ReparsePoint)) {
        Remove-Item -LiteralPath $actual -Recurse -Force
    }
}
