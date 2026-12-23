#Requires -Version 5.1
# Read the PE CodeView record and the MSF 7.0 PDB info stream directly.
# This check is offline and requires neither a debugger nor a symbol server.
[CmdletBinding()]
param([string]$BuildPath = (Join-Path $PSScriptRoot '..\..\build\windows'), [string]$SetupPath)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Read-SymbolId([IO.BinaryReader]$Reader, [switch]$Pdb) {
    # The PDB info stream stores age before GUID. RSDS stores GUID before age.
    if ($Pdb) { $age = $Reader.ReadUInt32() }
    $id = [guid]::new($Reader.ReadBytes(16))
    if (!$Pdb) { $age = $Reader.ReadUInt32() }
    if ($id -eq [guid]::Empty -or !$age) { throw 'Missing CodeView ID.' }
    return "$id/$age"
}

function Get-ImageId([string]$Path) {
    $reader = [IO.BinaryReader]::new([IO.File]::OpenRead($Path))
    try {
        if ($reader.ReadUInt16() -ne 0x5a4d) { throw "Invalid DOS header in $Path" }
        $reader.BaseStream.Position = 0x3c
        $pe = $reader.ReadUInt32()
        $reader.BaseStream.Position = $pe
        if ($reader.ReadUInt32() -ne 0x4550 -or $reader.ReadUInt16() -ne 0x8664) { throw "Expected x64 PE in $Path" }
        $sections = $reader.ReadUInt16()
        $reader.BaseStream.Position = $pe + 20
        $optionalSize = $reader.ReadUInt16()
        $optional = $pe + 24
        $reader.BaseStream.Position = $optional
        if ($reader.ReadUInt16() -ne 0x20b -or $optionalSize -lt 168) { throw "Invalid PE32+ header in $Path" }
        # IMAGE_DIRECTORY_ENTRY_DEBUG is data directory index 6.
        $reader.BaseStream.Position = $optional + 112 + 6 * 8
        $rva = $reader.ReadUInt32()
        $size = $reader.ReadUInt32()
        for ($i = 0; $i -lt $sections; $i++) {
            $reader.BaseStream.Position = $optional + $optionalSize + $i * 40 + 12
            $offset = [long]$rva - $reader.ReadUInt32()
            $rawSize = $reader.ReadUInt32()
            if ($offset -lt 0 -or $offset + $size -gt $rawSize) { continue }
            $directory = $reader.ReadUInt32() + $offset
            for ($j = 0; $j + 28 -le $size; $j += 28) {
                $reader.BaseStream.Position = $directory + $j + 12
                if ($reader.ReadUInt32() -ne 2) { continue } # IMAGE_DEBUG_TYPE_CODEVIEW
                $reader.BaseStream.Position = $directory + $j + 24
                $reader.BaseStream.Position = $reader.ReadUInt32()
                if ($reader.ReadUInt32() -eq 0x53445352) { return Read-SymbolId $reader } # RSDS
            }
        }
        throw "Missing CodeView record in $Path"
    } finally { $reader.Dispose() }
}

function Get-PdbId([string]$Path) {
    $reader = [IO.BinaryReader]::new([IO.File]::OpenRead($Path))
    try {
        if ([Text.Encoding]::ASCII.GetString($reader.ReadBytes(24)) -cne 'Microsoft C/C++ MSF 7.00') {
            throw "Unsupported PDB format in $Path"
        }
        $reader.BaseStream.Position = 32
        $blockSize = [long]$reader.ReadUInt32()
        if ($blockSize -lt 512 -or ($blockSize -band ($blockSize - 1))) { throw "Invalid block size in $Path" }
        $reader.BaseStream.Position = 44
        $directorySize = $reader.ReadUInt32()
        $reader.BaseStream.Position = 52
        $map = $blockSize * $reader.ReadUInt32()
        # Directory words can span several non-contiguous blocks.
        function Read-DirectoryWord([long]$Index) {
            $offset = 4 * $Index
            if ($offset + 4 -gt $directorySize) { throw "Invalid stream directory in $Path" }
            $reader.BaseStream.Position = $map + 4 * [math]::Floor($offset / $blockSize)
            $reader.BaseStream.Position = $blockSize * $reader.ReadUInt32() + ($offset % $blockSize)
            return $reader.ReadUInt32()
        }
        $count = Read-DirectoryWord 0
        $oldSize = Read-DirectoryWord 1
        $infoSize = Read-DirectoryWord 2
        if ($count -lt 2 -or $infoSize -lt 28 -or $infoSize -eq [uint32]::MaxValue) { throw "Missing info stream in $Path" }
        # Stream 1 starts after the size table and the block list of stream 0.
        $skip = if ($oldSize -eq [uint32]::MaxValue) { 0 } else { [math]::Ceiling($oldSize / $blockSize) }
        $infoBlock = Read-DirectoryWord (1 + $count + $skip)
        $reader.BaseStream.Position = $blockSize * $infoBlock + 8
        return Read-SymbolId $reader -Pdb
    } finally { $reader.Dispose() }
}

$root = [IO.Path]::GetFullPath("$PSScriptRoot\..\..")
$platform = Get-Item -LiteralPath $BuildPath
if (!$platform.PSIsContainer -or $platform.Name -ne 'windows') { throw 'Expected the shared Windows build directory.' }
$base = $platform.Parent.FullName
if ($base -eq "$root\build") { $base = $root }
$release = Join-Path $base 'bin\release\windows'
$distribution = Join-Path $platform.FullName 'distribution'
$symbols = Join-Path $platform.FullName 'symbols\release'
$images = [ordered]@{
    CrossRemoteDesktop = "$release\UltraDesktop.exe"
    UltraDesktopAgent = "$release\UltraDesktopAgent.exe"
    UltraDesktopService = "$release\UltraDesktopService.exe"
    UltraDesktopCredentialProvider = "$release\UltraDesktopCredentialProvider.dll"
    ud_Installed = "$distribution\Installed\Release\UltraDesktop.exe"
    ud_Portable = "$distribution\Portable\Release\UltraDesktop.exe"
    ud_uninstall = "$distribution\tools\Release\uninstall.exe"
    ud_setup = "$distribution\tools\Release\Setup.exe"
}
foreach ($target in $images.Keys) {
    $binary = $images[$target]
    $pdb = Join-Path "$symbols\$target" ([IO.Path]::GetFileNameWithoutExtension($binary) + '.pdb')
    $id = Get-ImageId $binary
    if ((Get-PdbId $pdb) -ne $id) { throw "PDB GUID or age mismatch for $target" }
    if ($target -eq 'ud_setup' -and $SetupPath) {
        $package = (Resolve-Path -LiteralPath $SetupPath).ProviderPath
        if ((Get-ImageId $package) -ne $id) { throw "Setup package changed the PDB GUID or age: $package" }
        Write-Host "Verified packaged Setup ($id)"
    }
    Write-Host "Verified $target ($id)"
}
