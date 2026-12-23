#Requires -Version 5.1
# Inspect the native setup, extracted cabinet files and portable ZIP offline.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$BuildPath, [switch]$InstallerOnly, [switch]$IncludeDevelopmentIcons)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\SetupPayload.ps1"
$BuildPath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($BuildPath)
$platform = [IO.DirectoryInfo]::new($BuildPath)
if ($platform.Name -ne 'windows') { throw 'Expected the shared Windows build directory.' }
$root = [IO.Path]::GetFullPath("$PSScriptRoot\..\..\..")
$iconPath = Join-Path $root 'resources\windows\app.ico'
$iconSizes = @(16,20,24,32,40,48,64,96,128,256)
$base = $platform.Parent.FullName
if ($base -eq "$root\build") { $base = $root }
$distribution = [IO.Path]::GetFullPath("$BuildPath\distribution")
$output = Join-Path $root 'distribute\windows'
$version = [Diagnostics.FileVersionInfo]::GetVersionInfo("$distribution\Installed\Release\UltraDesktop.exe")
$prefix = "UltraDesktop-$($version.ProductVersion)-Windows-x64"
$work = Join-Path ([IO.Path]::GetTempPath()) ('ud-verify-' + [guid]::NewGuid().ToString('N'))
$tools = "$distribution\tools\Release"
$release = Join-Path $base 'bin\release\windows'
$serviceBinaries = @('UltraDesktopService.exe','UltraDesktopAgent.exe','UltraDesktopCredentialProvider.dll')
$service = $serviceBinaries + @('Qt6Core.dll','Qt6Gui.dll','Qt6Network.dll','libcrypto-3-x64.dll','libssl-3-x64.dll',
    'turbojpeg.dll','tls\qopensslbackend.dll','tls\qcertonlybackend.dll','tls\qschannelbackend.dll','platforms\qwindows.dll')
$requiredCrt = @('msvcp140.dll','msvcp140_1.dll','msvcp140_2.dll','vcruntime140.dll','vcruntime140_1.dll')
$optionalCrt = @('concrt140.dll','msvcp140_atomic_wait.dll',
    'msvcp140_codecvt_ids.dll','vcruntime140_threads.dll')
$common = @('UltraDesktop.exe','Qt6Core.dll','Qt6Gui.dll','Qt6Widgets.dll','Qt6Network.dll',
    'Qt6OpenGL.dll','Qt6OpenGLWidgets.dll','Qt6Concurrent.dll','Qt6Svg.dll',
    'libssl-3-x64.dll','libcrypto-3-x64.dll','turbojpeg.dll','nvjpeg64_12.dll','cudart64_12.dll',
    'platforms\qwindows.dll','imageformats\qjpeg.dll','imageformats\qsvg.dll',
    'iconengines\qsvgicon.dll','styles\qmodernwindowsstyle.dll','tls\qopensslbackend.dll',
    'tls\qcertonlybackend.dll','tls\qschannelbackend.dll','translations\zh_CN.qm',
    'translations\en_US.qm','translations\qtbase_zh_CN.qm')

function Assert-Equal($Value, $Expected, [string]$Label) {
    if ($Value -cne $Expected) { throw "$Label expected '$Expected', got '$Value'." }
}

function Assert-IconSources {
    Add-Type -AssemblyName System.Drawing
    $ico = [IO.File]::ReadAllBytes($iconPath)
    Assert-Equal ([BitConverter]::ToUInt32($ico, 0)) 0x10000 'ICO header'
    Assert-Equal ([BitConverter]::ToUInt16($ico, 4)) $iconSizes.Count 'ICO image count'
    for ($i = 0; $i -lt $iconSizes.Count; $i++) {
        $n = $iconSizes[$i]
        $entry = 6 + 16 * $i
        $length = [BitConverter]::ToInt32($ico, $entry + 8)
        $start = [BitConverter]::ToInt32($ico, $entry + 12)
        Assert-Equal $ico[$entry] ($n % 256) "ICO $n width"
        Assert-Equal $ico[$entry + 1] ($n % 256) "ICO $n height"
        Assert-Equal ([BitConverter]::ToUInt16($ico, $entry + 6)) 32 "ICO $n bit depth"
        $png = [Drawing.Bitmap]::FromFile("$root\resources\icons\app-$n.png")
        $stream = $frame = $null
        try {
            Assert-Equal $png.Width $n "PNG $n width"
            Assert-Equal $png.Height $n "PNG $n height"
            if ($n -eq 256) {
                # The largest layer is a PNG. Compare decoded pixels, ignoring compression.
                $stream = [IO.MemoryStream]::new($ico, $start, $length, $false)
                $frame = [Drawing.Bitmap]::FromStream($stream)
                Assert-Equal $frame.Width $n 'ICO PNG width'
                Assert-Equal $frame.Height $n 'ICO PNG height'
            } else {
                # Bottom-up BGRA pixels followed by a DWORD-aligned 1-bit AND mask.
                $stride = 4 * [int][Math]::Ceiling($n / 32)
                $pixels = $start + 40
                $mask = $pixels + 4 * $n * $n
                Assert-Equal ([BitConverter]::ToInt32($ico, $start)) 40 "ICO $n DIB header"
                Assert-Equal ([BitConverter]::ToInt32($ico, $start + 4)) $n "ICO $n DIB width"
                Assert-Equal ([BitConverter]::ToInt32($ico, $start + 8)) (2 * $n) "ICO $n DIB height"
                Assert-Equal $length (40 + $n * (4 * $n + $stride)) "ICO $n DIB size"
            }
            for ($y = 0; $y -lt $n; $y++) {
                $row = $n - 1 - $y
                for ($x = 0; $x -lt $n; $x++) {
                    $pixel = $png.GetPixel($x, $y)
                    if ($frame) {
                        $argb = $frame.GetPixel($x, $y).ToArgb()
                    } else {
                        $argb = [BitConverter]::ToInt32($ico, $pixels + 4 * ($row * $n + $x))
                        $bit = $ico[$mask + $row * $stride + ($x -shr 3)] -band (128 -shr ($x % 8))
                        if ([bool]$bit -ne ($pixel.A -eq 0)) { throw "ICO $n mask mismatch at $x,$y" }
                    }
                    if ($argb -ne $pixel.ToArgb()) { throw "ICO $n pixel mismatch at $x,$y" }
                }
            }
        } finally {
            if ($frame) { $frame.Dispose() }
            if ($stream) { $stream.Dispose() }
            $png.Dispose()
        }
    }
    Write-Host 'Verified ICO pixels and transparency against the application PNGs.'
}

function Assert-QtIcons([byte[]]$Image, [string]$Label) {
    # rcc stores these PNGs uncompressed after a big-endian length. Include it
    # so the native 256px RT_ICON alone cannot satisfy the Qt check. Latin-1
    # gives an ordinal one-to-one byte search on both Windows PowerShell and Core.
    $latin = [Text.Encoding]::GetEncoding(28591)
    $binary = $latin.GetString($Image)
    foreach ($size in ($iconSizes + @(512,1024))) {
        $png = [IO.File]::ReadAllBytes("$root\resources\icons\app-$size.png")
        $length = [BitConverter]::GetBytes([Net.IPAddress]::HostToNetworkOrder($png.Length))
        $record = $latin.GetString($length) + $latin.GetString($png)
        if ($binary.IndexOf($record, [StringComparison]::Ordinal) -lt 0) {
            throw "$Label missing current Qt icon app-$size.png"
        }
    }
    Write-Host "Verified all 12 Qt PNGs in $Label."
}

function Assert-ExecutableIcon([string]$Path, [string]$Label, [switch]$QtApp) {
    $image = [IO.File]::ReadAllBytes($Path)
    if ($QtApp) { Assert-QtIcons $image $Label }
    $resources = Get-PeResources $image
    function Get-IconOffset([int]$Parent, [int]$Id, [int]$Length) {
        $icon = Get-PeResource $resources $Parent $Id
        Assert-Equal $icon.Length $Length "$Label icon data length"
        return $icon.Offset
    }
    $ico = [IO.File]::ReadAllBytes($iconPath)
    $groups = Get-ResourceEntry $resources $resources.Root 14 # RT_GROUP_ICON
    Assert-Equal ([BitConverter]::ToUInt32($image, $groups + 12)) 0x10000 "$Label single numeric icon group"
    $group = Get-IconOffset $groups 101 (6 + 14 * $iconSizes.Count)
    Assert-Equal ([BitConverter]::ToUInt32($image, $group)) 0x10000 "$Label icon group format"
    Assert-Equal ([BitConverter]::ToUInt16($image, $group + 4)) $iconSizes.Count "$Label image count"
    $icons = Get-ResourceEntry $resources $resources.Root 3 # RT_ICON
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        for ($i = 0; $i -lt $iconSizes.Count; $i++) {
            $source = 6 + 16 * $i
            $entry = $group + 6 + 14 * $i
            $side = $iconSizes[$i] % 256
            Assert-Equal ([int]$image[$entry]) $side "$Label icon width"
            Assert-Equal ([int]$image[$entry + 1]) $side "$Label icon height"
            $length = [BitConverter]::ToInt32($ico, $source + 8)
            $start = [BitConverter]::ToInt32($ico, $source + 12)
            $id = [BitConverter]::ToUInt16($image, $entry + 12)
            $offset = Get-IconOffset $icons $id $length
            $expected = [BitConverter]::ToString($sha.ComputeHash($ico, $start, $length))
            $actual = [BitConverter]::ToString($sha.ComputeHash($image, $offset, $length))
            Assert-Equal $actual $expected "$Label icon image $i"
        }
    } finally { $sha.Dispose() }
    Write-Host "Verified all $($iconSizes.Count) icon images in $Label."
}

function Compare-Payload([hashtable]$Paths,[string]$Edition) {
    $expected = if ($Edition -eq 'Service') { $service + $requiredCrt } else { $common + $requiredCrt }
    if ($Edition -eq 'Installed') { $expected += 'uninstall.exe' }
    foreach ($name in $expected) {
        if (!$Paths.ContainsKey($name)) { throw "$Edition missing $name" }
    }
    foreach ($file in $Paths.Keys) {
        if ($file -cnotin $expected -and $file -cnotin $optionalCrt) {
            throw "Unexpected file in $Edition package: $file"
        }
        $source = "$distribution\$Edition\Release\$file"
        if ($file -in $serviceBinaries -or $file.StartsWith('translations\')) { $source = "$release\$file" }
        elseif ($file -eq 'uninstall.exe') { $source = "$tools\$file" }
        elseif ($file -in $requiredCrt -or $file -in $optionalCrt) { continue }
        elseif ($Edition -eq 'Service') { $source = "$distribution\Installed\Release\$file" }
        Assert-Equal (Get-FileHash -LiteralPath $Paths[$file]).Hash (Get-FileHash -LiteralPath $source).Hash $file
        if ($file -like '*.exe') { Assert-ExecutableIcon $Paths[$file] "$Edition $file" -QtApp:($file -eq 'UltraDesktop.exe') }
    }
    Write-Host "Verified $Edition payload ($($Paths.Count) files)"
}

Assert-IconSources
[void][IO.Directory]::CreateDirectory($work)
try {
    if ($IncludeDevelopmentIcons) {
        foreach ($config in 'debug','release') {
            foreach ($file in 'UltraDesktop.exe','UltraDesktopService.exe','UltraDesktopAgent.exe') {
                Assert-ExecutableIcon "$base\bin\$config\windows\$file" "Development $config $file" -QtApp:($file -eq 'UltraDesktop.exe')
            }
        }
    }
    $setupName = "$prefix-Setup.exe"
    $zipName = "$prefix-Portable.zip"
    $checks = @{}
    foreach ($line in [IO.File]::ReadAllLines("$output\SHA256SUMS.txt")) {
        if ($line -cnotmatch '\A([a-fA-F0-9]{64})  (.+)\z' -or $Matches[2] -cnotin $setupName,$zipName) {
            throw "Unexpected SHA256SUMS.txt entry: $line"
        }
        $checks.Add($Matches[2], $Matches[1].ToUpperInvariant())
    }
    $packages = @($setupName)
    if (!$InstallerOnly) { $packages += $zipName }
    foreach ($name in $packages) {
        $hash = (Get-FileHash -LiteralPath "$output\$name" -Algorithm SHA256).Hash
        Assert-Equal $checks[$name] $hash "SHA256SUMS.txt $name"
    }
    $setup = "$output\$setupName"
    $setupVersion = [Diagnostics.FileVersionInfo]::GetVersionInfo($setup)
    Assert-Equal $setupVersion.ProductVersion $version.ProductVersion 'Setup product version'
    Assert-Equal $setupVersion.FileVersion $version.FileVersion 'Setup file version'
    Assert-ExecutableIcon $setup $setupName
    Assert-NativeTool $setup
    $entries = Export-SetupCabinet $setup "$work\payload.cab"
    $header = $entries[0].Split('|')
    Assert-Equal $header.Count 5 'Setup header field count'
    Assert-Equal $header[0] 'UD1' 'Payload format'
    Assert-Equal $header[1] $version.ProductVersion 'Manifest product version'
    Assert-Equal $header[2] $version.FileVersion 'Manifest file version'
    if ($header[3] -cnotmatch '\A[0-9a-f]{64}\z' -or $header[4] -cnotmatch '\A[0-9a-f]{64}\z') {
        throw 'Invalid service digest or provider contract.'
    }
    Write-Host 'Verified x64 Setup.exe version, icon, distribution checksums and CAB/manifest SHA-256.'
    if (!$InstallerOnly) {
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        [IO.Compression.ZipFile]::ExtractToDirectory("$output\$prefix-Portable.zip","$work\zip")
        $portable = @{}
        foreach ($file in Get-ChildItem "$work\zip" -File -Recurse -Force) {
            $portable.Add($file.FullName.Substring($work.Length + 5),$file.FullName)
        }
        Compare-Payload $portable Portable
    }
    [void][IO.Directory]::CreateDirectory("$work\cab")
    & "$env:SystemRoot\System32\expand.exe" '-F:*' "$work\payload.cab" "$work\cab" | Out-Null
    if ($LASTEXITCODE) { throw 'Cannot expand payload.' }
    $paths = @{}
    $servicePaths = @{}
    for ($i = 1; $i -lt $entries.Length; $i++) {
        $row = $entries[$i]
        if ($row -cnotmatch '\A(F[0-9]{4})\|([AS])\|((?:[a-z]+\\)?[A-Za-z0-9_-][A-Za-z0-9_.-]*\.(?:exe|dll|qm))\|([1-9][0-9]{0,9})\|([a-f0-9]{64})\z') {
            throw "Invalid manifest entry $i"
        }
        $id,$kind,$name,$length,$hash = $Matches[1],$Matches[2],$Matches[3],$Matches[4],$Matches[5]
        if ($name.Length -gt 80 -or [long]$length -gt 512MB) { throw "Manifest entry $i exceeds native limits." }
        Assert-Equal $id ('F{0:D4}' -f $i) 'Sequential cabinet file ID'
        $file = "$work\cab\$id"
        Assert-Equal ([IO.FileInfo]::new($file).Length) ([long]$length) "Length of $kind/$name"
        Assert-Equal (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash.ToLowerInvariant() $hash "Digest of $kind/$name"
        if ($kind -ceq 'A') { $paths.Add($name, $file) }
        else { $servicePaths.Add($name, $file) }
    }
    Assert-Equal ($paths.Count + $servicePaths.Count) @([IO.Directory]::GetFileSystemEntries("$work\cab")).Count 'Cabinet count'
    Compare-Payload $paths Installed
    Compare-Payload $servicePaths Service
    $uninstaller = $paths['uninstall.exe']
    Assert-NativeTool $uninstaller
    $uninstallVersion = [Diagnostics.FileVersionInfo]::GetVersionInfo($uninstaller)
    Assert-Equal $uninstallVersion.ProductVersion $version.ProductVersion 'Uninstaller product version'
    Assert-Equal $uninstallVersion.FileVersion $version.FileVersion 'Uninstaller file version'
    foreach ($name in $requiredCrt + $optionalCrt) {
        Assert-Equal $servicePaths.ContainsKey($name) $paths.ContainsKey($name) "Private service runtime $name"
        if (!$InstallerOnly) { Assert-Equal $portable.ContainsKey($name) $paths.ContainsKey($name) "Portable runtime $name" }
        if ($paths.ContainsKey($name)) {
            Assert-Equal (Get-FileHash $paths[$name]).Hash (Get-FileHash $servicePaths[$name]).Hash "Runtime $name"
            if (!$InstallerOnly) {
                Assert-Equal (Get-FileHash $paths[$name]).Hash (Get-FileHash $portable[$name]).Hash "Portable runtime $name"
            }
        }
    }
    # Reconstruct the service's receipt from the actual cabinet in manifest order.
    $manifest = [IO.File]::ReadAllLines("$BuildPath\unattended\Release\UpdateManifest.h")
    if (!($manifest -cmatch '\bConfiguration\[\] = "Release"')) { throw 'Incorrect service configuration.' }
    $digests = foreach ($line in $manifest) {
        if ($line -match '^\s+"([^"]+)",$') {
            $key = $Matches[1].Replace('/','\')
            (Get-FileHash -LiteralPath $servicePaths[$key] -Algorithm SHA256).Hash
        }
    }
    Assert-Equal $digests.Count $service.Count 'Service manifest size'
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        $digest = [BitConverter]::ToString($sha.ComputeHash([Text.Encoding]::ASCII.GetBytes($digests -join ''))).Replace('-','').ToLowerInvariant()
        if ($digest -cne $header[3] -or !($manifest -ccontains ('inline constexpr char Digest[] = "{0}";' -f $digest)) -or
            !($manifest -ccontains ('inline constexpr char ProviderContract[] = "{0}";' -f $header[4]))) {
            throw 'Installed service payload does not match its approved digest.'
        }
    } finally { $sha.Dispose() }
    if (!$InstallerOnly -and (Get-FileHash $paths['UltraDesktop.exe']).Hash -eq (Get-FileHash $portable['UltraDesktop.exe']).Hash) {
        throw 'Same executable packaged for two different profiles.'
    }
    Write-Host "Verified native setup $($version.ProductVersion) / $($version.FileVersion), uninstall.exe and service receipt."
} finally {
    $actual = (Resolve-Path -LiteralPath $work).ProviderPath
    if ($actual -eq $work -and [IO.Path]::GetFileName($actual) -match '^ud-verify-[0-9a-f]{32}$' -and
        !([IO.File]::GetAttributes($actual) -band [IO.FileAttributes]::ReparsePoint)) {
        Remove-Item -LiteralPath $actual -Recurse -Force
    }
}
