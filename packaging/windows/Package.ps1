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
$BuildPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($BuildPath)
$platform = [IO.DirectoryInfo]::new($BuildPath)
if ($platform.Name -ne 'windows') { throw 'Expected the shared Windows build directory.' }
$root = [IO.Path]::GetFullPath("$PSScriptRoot\..\..")
$base = $platform.Parent.FullName
if ($base -eq "$root\build") { $base = $root }
$release = Join-Path $base 'bin\release\windows'
$distribution = [IO.Path]::GetFullPath("$BuildPath\distribution")
$publishRoot = Join-Path $root 'distribute'
$output = Join-Path $publishRoot 'windows'

function Assert-PackageDirectory([string]$Path) {
    for ($part = [IO.DirectoryInfo]::new($Path); $part; $part = $part.Parent) {
        if ([IO.File]::GetAttributes($part.FullName) -band [IO.FileAttributes]::ReparsePoint) {
            throw "Linked package directory: $($part.FullName)"
        }
    }
}

foreach ($dir in $PSScriptRoot,$release,$distribution) { Assert-PackageDirectory $dir }
foreach ($dir in $publishRoot,$output) {
    [void][IO.Directory]::CreateDirectory($dir)
    Assert-PackageDirectory $dir
}

function Copy-Payload([string]$Source, [string]$Name, [string]$Target = $stage) {
    $path = Join-Path $Source $Name
    Assert-PackageDirectory ([IO.Path]::GetDirectoryName($path))
    if ([IO.File]::GetAttributes($path) -band [IO.FileAttributes]::ReparsePoint) { throw "Linked file: $path" }
    $destination = Join-Path $Target $Name
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($destination))
    [IO.File]::Copy($path, $destination)
    if ($Target -eq $stage) { $inventory.Add("A|$Name", $destination) }
    elseif ($Target -eq $serviceStage) { $inventory.Add("S|$Name", $destination) }
}

# Only the explicit staging list may enter a cabinet. Its internal names are
# flat ASCII identifiers, independent of the build path and the target drive.
function New-SetupCabinet([string]$Work, [hashtable]$Files, $Version, [string]$Receipt) {
    $header = [IO.File]::ReadAllText($Receipt)
    $digest = [regex]::Match($header, '\bDigest\[\] = "([0-9a-f]{64})";').Groups[1].Value
    $contract = [regex]::Match($header, '\bProviderContract\[\] = "([0-9a-f]{64})";').Groups[1].Value
    if (!$digest -or !$contract -or $header -cnotmatch '\bConfiguration\[\] = "Release";') {
        throw 'Invalid Release service receipt.'
    }
    $rows = @("UD1|$($Version.ProductVersion)|$($Version.FileVersion)|$digest|$contract")
    $ddf = @('.OPTION EXPLICIT','.Set Cabinet=on','.Set Compress=on','.Set CompressionType=MSZIP',
        '.Set CabinetNameTemplate=payload.cab','.Set DiskDirectoryTemplate=.','.Set MaxDiskSize=0',
        '.Set MaxCabinetSize=0','.Set MaxDiskFileCount=0')
    $hashes = @{}
    [string[]]$keys = $Files.Keys
    [Array]::Sort($keys, [StringComparer]::Ordinal)
    foreach ($key in $keys) {
        if ($key.Length -gt 82 -or $key -cnotmatch '\A[AS]\|(?:[a-z]+\\)?[A-Za-z0-9_-][A-Za-z0-9_.-]*\.(?:dll|exe|qm)\z') {
            throw "Invalid package entry: $key"
        }
        $id = 'F{0:D4}' -f $rows.Count
        $path = Join-Path $Work $id
        [IO.File]::Copy($Files[$key], $path)
        $length = [IO.FileInfo]::new($path).Length
        if (!$length -or $length -gt 512MB -or $rows.Count -gt 256) { throw "Invalid file: $key" }
        $hashes[$key] = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash
        $rows += "$id|$key|$length|$($hashes[$key].ToLowerInvariant())"
        $ddf += $id
    }
    # Service health checks hash the ordered, uppercase per-file digests.
    # A stale or mixed service build must fail before publishing the setup.
    $ordered = foreach ($match in [regex]::Matches($header, '(?m)^    "([^"]+)",\r?$')) {
        $key = 'S|' + $match.Groups[1].Value.Replace('/','\')
        if (!$hashes.ContainsKey($key)) { throw "Missing service receipt entry $key" }
        $hashes[$key]
    }
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        $actual = [BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::ASCII.GetBytes($ordered -join '')))
        if (!$ordered -or $actual.Replace('-','').ToLowerInvariant() -cne $digest) {
            throw 'Service files do not match the Release service receipt.'
        }
    } finally { $sha.Dispose() }
    [IO.File]::WriteAllLines("$Work\payload.ddf", $ddf, [Text.Encoding]::ASCII)
    Push-Location -LiteralPath $Work
    try {
        $report = & "$env:SystemRoot\System32\makecab.exe" /F payload.ddf 2>&1
        if ($LASTEXITCODE -or ![IO.File]::Exists("$Work\payload.cab")) { throw "Cabinet creation failed: $report" }
    } finally { Pop-Location }
    return ,([Text.Encoding]::ASCII.GetBytes(($rows -join [char]10) + [char]10))
}

# Keep the native setup's manifest, version and icons. Embed data only into
# the workspace copy, using language-neutral RT_RCDATA entries.
function Set-SetupPayload([string]$Launcher, [string]$Cabinet, [byte[]]$Manifest) {
    foreach ($path in $Launcher,$Cabinet) {
        if ([IO.File]::GetAttributes($path) -band [IO.FileAttributes]::ReparsePoint) { throw "Linked file: $path" }
    }
    if (!('UltraDesktop.SetupResources' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;

namespace UltraDesktop {
    public static class SetupResources {
        [DllImport("kernel32.dll", CharSet=CharSet.Unicode, ExactSpelling=true, SetLastError=true)]
        static extern IntPtr BeginUpdateResourceW(string path, bool deleteExisting);
        [DllImport("kernel32.dll", ExactSpelling=true, SetLastError=true)]
        static extern bool UpdateResourceW(IntPtr handle, IntPtr type, IntPtr name, ushort language,
                                           byte[] data, uint size);
        [DllImport("kernel32.dll", ExactSpelling=true, SetLastError=true)]
        static extern bool EndUpdateResourceW(IntPtr handle, bool discard);

        static Win32Exception Failure(string operation) {
            int code = Marshal.GetLastWin32Error();
            return new Win32Exception(code, operation + " failed (Win32 " + code + "): " +
                                      new Win32Exception(code).Message);
        }

        static void Put(IntPtr handle, int id, byte[] data) {
            if (!UpdateResourceW(handle, new IntPtr(10), new IntPtr(id), 0, data, (uint)data.Length))
                throw Failure("UpdateResourceW #" + id);
        }

        public static void Embed(string launcher, string cabinet, byte[] manifest) {
            byte[] payload = File.ReadAllBytes(cabinet);
            if (payload.Length < 36 || BitConverter.ToUInt32(payload, 0) != 0x4643534d ||
                BitConverter.ToUInt32(payload, 8) != payload.Length || BitConverter.ToUInt16(payload, 30) != 0)
                throw new InvalidDataException("Expected a single complete cabinet.");
            byte[] digest, manifestDigest;
            using (var sha = SHA256.Create()) {
                digest = sha.ComputeHash(payload);
                manifestDigest = sha.ComputeHash(manifest);
            }
            IntPtr handle = BeginUpdateResourceW(launcher, false);
            if (handle == IntPtr.Zero) throw Failure("BeginUpdateResourceW");
            try {
                Put(handle, 201, payload);
                Put(handle, 202, digest);
                Put(handle, 203, manifest);
                Put(handle, 204, manifestDigest);
            } catch {
                EndUpdateResourceW(handle, true);
                throw;
            }
            if (!EndUpdateResourceW(handle, false)) throw Failure("EndUpdateResourceW");
        }
    }
}
'@
    }
    [UltraDesktop.SetupResources]::Embed($Launcher, $Cabinet, $Manifest)
}

function New-Payload([string]$Edition) {
    $bin = Join-Path $distribution "$Edition\Release"
    $stage = Join-Path $workspace $Edition
    $serviceStage = Join-Path $workspace 'Service'
    $inventory = @{}
    # Never enumerate a live application directory for distribution.
    foreach ($file in @('UltraDesktop.exe','Qt6Core.dll','Qt6Gui.dll','Qt6Widgets.dll','Qt6Network.dll',
        'Qt6OpenGL.dll','Qt6OpenGLWidgets.dll','Qt6Concurrent.dll','Qt6Svg.dll',
        'libssl-3-x64.dll','libcrypto-3-x64.dll','turbojpeg.dll','nvjpeg64_12.dll','cudart64_12.dll',
        'platforms\qwindows.dll','imageformats\qjpeg.dll','imageformats\qsvg.dll',
        'iconengines\qsvgicon.dll','styles\qmodernwindowsstyle.dll','tls\qopensslbackend.dll',
        'tls\qcertonlybackend.dll','tls\qschannelbackend.dll')) { Copy-Payload $bin $file }
    foreach ($file in 'zh_CN.qm','en_US.qm','qtbase_zh_CN.qm') { Copy-Payload $release "translations\$file" }
    $runtime = @('concrt140.dll','msvcp140.dll','msvcp140_1.dll','msvcp140_2.dll','msvcp140_atomic_wait.dll',
        'msvcp140_codecvt_ids.dll','vcruntime140.dll','vcruntime140_1.dll','vcruntime140_threads.dll')
    foreach ($file in $runtime) {
        if ([IO.File]::Exists((Join-Path $crt.FullName $file))) {
            Copy-Payload $crt.FullName $file
            if ($Edition -eq 'Installed') { Copy-Payload $crt.FullName $file $serviceStage }
        }
    }
    # Qt Core and Gui also import the _1 and _2 C++ runtime libraries. A
    # working desktop installation must not mask an incomplete service tree.
    foreach ($file in 'msvcp140.dll','msvcp140_1.dll','msvcp140_2.dll','vcruntime140.dll','vcruntime140_1.dll') {
        if (![IO.File]::Exists("$stage\$file")) { throw "Missing $file" }
        if ($Edition -eq 'Installed' -and ![IO.File]::Exists("$serviceStage\$file")) {
            throw "Missing service dependency $file"
        }
    }
    $version = [Diagnostics.FileVersionInfo]::GetVersionInfo("$stage\UltraDesktop.exe")
    if ($version.ProductVersion -notmatch '^\d+\.\d+\.\d+$' -or $version.FileVersion -notmatch '^\d+\.\d+\.\d+\.\d+$') {
        throw 'Invalid application version resource.'
    }
    $name = "UltraDesktop-$($version.ProductVersion)-Windows-x64"
    if ($Edition -eq 'Installed') {
        $tools = Join-Path $distribution 'tools\Release'
        Copy-Payload $tools 'uninstall.exe'
        # Package the service files independently, never copy dependencies
        # from the installed client or rely on its DLL search path at runtime.
        foreach ($file in 'UltraDesktopAgent.exe','UltraDesktopService.exe','UltraDesktopCredentialProvider.dll') {
            Copy-Payload $release $file $serviceStage
        }
        foreach ($file in 'Qt6Core.dll','Qt6Gui.dll','Qt6Network.dll','libcrypto-3-x64.dll','libssl-3-x64.dll',
            'turbojpeg.dll','tls\qopensslbackend.dll','tls\qcertonlybackend.dll','tls\qschannelbackend.dll',
            'platforms\qwindows.dll') {
            Copy-Payload $bin $file $serviceStage
        }
        Copy-Payload $tools 'Setup.exe' $workspace
        $launcher = Join-Path $workspace 'Setup.exe'
        foreach ($tool in $launcher,"$stage\uninstall.exe") {
            $info = [Diagnostics.FileVersionInfo]::GetVersionInfo($tool)
            if ($info.ProductVersion -cne $version.ProductVersion -or $info.FileVersion -cne $version.FileVersion) {
                throw "Installer tool and application versions do not match: $tool"
            }
        }
        $manifest = New-SetupCabinet $workspace $inventory $version "$BuildPath\unattended\Release\UpdateManifest.h"
        Set-SetupPayload $launcher "$workspace\payload.cab" $manifest
        $name += '-Setup.exe'
        [IO.File]::Move($launcher, "$workspace\$name")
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
    Assert-PackageDirectory $output
    foreach ($name in $packages) {
        $target = Join-Path $output $name
        if ((Test-Path -LiteralPath $target) -and
            ([IO.File]::GetAttributes($target) -band ([IO.FileAttributes]::ReparsePoint -bor [IO.FileAttributes]::Directory))) {
            throw "Unsafe package destination: $target"
        }
    }
    # A custom build root can be on a different volume. Copy to a unique
    # sibling first, then publish by same-volume rename, checksums last.
    foreach ($name in $packages) {
        $target = Join-Path $output $name
        $pending = Join-Path $output ('.package-' + [guid]::NewGuid().ToString('N') + '.tmp')
        [IO.File]::Copy("$workspace\$name",$pending)
        try {
            if ([IO.File]::Exists($target)) {
                [IO.File]::Replace($pending,$target,"$pending.previous")
                [IO.File]::Delete("$pending.previous")
            } else { [IO.File]::Move($pending,$target) }
        } finally { [IO.File]::Delete($pending) }
        Write-Host $target
    }
} finally {
    # Newly written executable images can remain briefly locked. Only retry
    # disposal of this invocation's private workspace, never the installer.
    for ($attempt = 0; $attempt -le 5; $attempt++) {
        $actual = (Resolve-Path -LiteralPath $workspace).ProviderPath
        if ($actual -ne $workspace -or [IO.Path]::GetDirectoryName($actual) -ne $distribution -or
            [IO.Path]::GetFileName($actual) -notmatch '^package-[a-f0-9]{32}$') {
            throw 'Unexpected package workspace path.'
        }
        Assert-PackageDirectory $actual
        try {
            Remove-Item -LiteralPath $actual -Recurse -Force -ErrorAction Stop
            break
        } catch [UnauthorizedAccessException], [IO.IOException] {
            if ($attempt -eq 5) { throw }
            Start-Sleep -Milliseconds (100 * (1 -shl $attempt))
        }
    }
}
