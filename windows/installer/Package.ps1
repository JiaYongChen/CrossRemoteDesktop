#Requires -Version 5.1
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$BuildPath,
    [Parameter(Mandatory)][ValidateSet('Portable','Installer','All')][string]$Kind,
    [string]$VSInstance
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

if (!$VSInstance) { $VSInstance = $env:VSINSTALLDIR }
if (!$VSInstance) { throw 'Run packaging from a Visual Studio x64 environment.' }
$crt = Get-ChildItem -Path (Join-Path $VSInstance 'VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT') -Directory |
    Sort-Object { [version]$_.Parent.Parent.Name } -Descending | Select-Object -First 1
if (!$crt) { throw 'No x64 MSVC runtime found.' }
$release = [IO.Path]::GetFullPath("$PSScriptRoot\..\..\Release")
$distribution = [IO.Path]::GetFullPath("$BuildPath\distribution")
$output = [IO.Path]::GetFullPath("$BuildPath\..\packages")
foreach ($dir in $distribution,$output) {
    [void][IO.Directory]::CreateDirectory($dir)
    if ([IO.File]::GetAttributes($dir) -band [IO.FileAttributes]::ReparsePoint) { throw "Linked directory: $dir" }
}

function Copy-Payload([string]$Source, [string]$Name) {
    $path = Join-Path $Source $Name
    if ([IO.File]::GetAttributes($path) -band [IO.FileAttributes]::ReparsePoint) { throw "Linked file: $path" }
    $destination = Join-Path $stage $Name
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($destination))
    [IO.File]::Copy($path, $destination)
}

function New-Payload([string]$Edition) {
    $bin = Join-Path $distribution "$Edition\Release"
    $stage = Join-Path $workspace $Edition
    # Never enumerate a live application directory for distribution.
    foreach ($file in @('UltraDesktop.exe','Qt6Core.dll','Qt6Gui.dll','Qt6Widgets.dll','Qt6Network.dll',
        'Qt6OpenGL.dll','Qt6OpenGLWidgets.dll','Qt6Concurrent.dll','Qt6Svg.dll',
        'libssl-3-x64.dll','libcrypto-3-x64.dll','turbojpeg.dll','nvjpeg64_12.dll','cudart64_12.dll',
        'platforms\qwindows.dll','imageformats\qjpeg.dll','imageformats\qsvg.dll',
        'iconengines\qsvgicon.dll','styles\qmodernwindowsstyle.dll','tls\qopensslbackend.dll',
        'tls\qcertonlybackend.dll','tls\qschannelbackend.dll')) { Copy-Payload $bin $file }
    foreach ($file in 'zh_CN.qm','en_US.qm','qtbase_zh_CN.qm') { Copy-Payload $release "translations\$file" }
    foreach ($file in Get-ChildItem -LiteralPath $crt.FullName -File) {
        if ($file.Name -match '^(msvcp140|vcruntime140|concrt140)(_\w+)?\.dll$') {
            Copy-Payload $crt.FullName $file.Name
        }
    }
    foreach ($file in 'msvcp140.dll','vcruntime140.dll','vcruntime140_1.dll') {
        if (![IO.File]::Exists("$stage\$file")) { throw "Missing $file" }
    }
    $version = [Diagnostics.FileVersionInfo]::GetVersionInfo("$stage\UltraDesktop.exe")
    if ($version.ProductVersion -notmatch '^\d+\.\d+\.\d+$' -or $version.FileVersion -notmatch '^\d+\.\d+\.\d+\.\d+$') {
        throw 'Invalid application version resource.'
    }
    $name = "UltraDesktop-$($version.ProductVersion)-Windows-x64"
    if ($Edition -eq 'Installed') {
        $tools = Join-Path $distribution 'tools\Release'
        Copy-Payload $tools 'uninstall.exe'
        foreach ($file in 'UltraDesktopAgent.exe','UltraDesktopService.exe','UltraDesktopCredentialProvider.dll') {
            Copy-Payload $release $file
        }
        $name += '.msi'
        # COM stream handles can remain live until PowerShell releases its
        # automation wrappers. Close the writer process before publishing.
        $shell = if ($PSVersionTable.PSEdition -eq 'Core') { 'pwsh.exe' } else { 'powershell.exe' }
        & "$PSHOME\$shell" -NoProfile -NonInteractive -File "$PSScriptRoot\WriteMsi.ps1" -Stage $stage -Actions "$tools\ud_actions.dll" -Destination "$workspace\$name"
        if ($LASTEXITCODE) { throw "MSI writer failed ($LASTEXITCODE)." }
    } else {
        $name += '-Portable.zip'
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        [IO.Compression.ZipFile]::CreateFromDirectory($stage, "$workspace\$name")
    }
    $packages.Add($name)
}

$workspace = Join-Path $distribution ('package-' + [guid]::NewGuid().ToString('N'))
$packages = [Collections.Generic.List[string]]::new()
[void][IO.Directory]::CreateDirectory($workspace)
try {
    if ($Kind -ne 'Installer') { New-Payload Portable }
    if ($Kind -ne 'Portable') { New-Payload Installed }
    $checksums = foreach ($name in $packages) {
        $hash = (Get-FileHash -LiteralPath "$workspace\$name" -Algorithm SHA256).Hash.ToLowerInvariant()
        "$hash  $name"
    }
    [IO.File]::WriteAllLines("$workspace\SHA256SUMS.txt", [string[]]$checksums, [Text.Encoding]::ASCII)
    $packages.Add('SHA256SUMS.txt')
    foreach ($name in $packages) {
        $target = Join-Path $output $name
        if (Test-Path -LiteralPath $target) {
            if ([IO.File]::GetAttributes($target) -band [IO.FileAttributes]::ReparsePoint) { throw "Linked package: $target" }
            [IO.File]::Replace("$workspace\$name",$target,"$workspace\$name.previous")
        } else { [IO.File]::Move("$workspace\$name",$target) }
        Write-Host $target
    }
} finally {
    $actual = (Resolve-Path -LiteralPath $workspace).ProviderPath
    if ($actual -eq $workspace -and [IO.Path]::GetDirectoryName($actual) -eq $distribution -and
        [IO.Path]::GetFileName($actual) -match '^package-[a-f0-9]{32}$' -and
        !([IO.File]::GetAttributes($actual) -band [IO.FileAttributes]::ReparsePoint)) {
        Remove-Item -LiteralPath $actual -Recurse -Force
    }
}
