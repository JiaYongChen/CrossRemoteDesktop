#Requires -Version 5.1
# Parse x64 PE resources directly. Never load a packaged executable.
function Get-PeHeader([byte[]]$ImageBytes) {
    if ($ImageBytes.Length -lt 64 -or [BitConverter]::ToUInt16($ImageBytes, 0) -ne 0x5a4d) {
        throw 'Invalid DOS header.'
    }
    $pe = [BitConverter]::ToInt32($ImageBytes, 0x3c)
    if ($pe -lt 64 -or $pe -gt $ImageBytes.Length - 160 -or
        [BitConverter]::ToUInt32($ImageBytes, $pe) -ne 0x4550 -or
        [BitConverter]::ToUInt16($ImageBytes, $pe + 4) -ne 0x8664 -or
        [BitConverter]::ToUInt16($ImageBytes, $pe + 20) -lt 136 -or
        [BitConverter]::ToUInt16($ImageBytes, $pe + 24) -ne 0x20b) {
        throw 'Expected an x64 PE32+ image.'
    }
    return $pe
}

function Get-RawOffset([byte[]]$ImageBytes, [int]$Pe, [uint32]$Rva, [uint32]$Length = 1) {
    $sections = [BitConverter]::ToUInt16($ImageBytes, $Pe + 6)
    $start = $Pe + 24 + [BitConverter]::ToUInt16($ImageBytes, $Pe + 20)
    if (!$Length -or $start + 40 * $sections -gt $ImageBytes.Length) { throw 'Invalid PE section table.' }
    for ($i = 0; $i -lt $sections; $i++) {
        $section = $start + 40 * $i
        $address = [BitConverter]::ToUInt32($ImageBytes, $section + 12)
        $size = [BitConverter]::ToUInt32($ImageBytes, $section + 16)
        $delta = [long]$Rva - $address
        if ($delta -lt 0 -or $delta + $Length -gt $size) { continue }
        $offset = $delta + [BitConverter]::ToUInt32($ImageBytes, $section + 20)
        if ($offset + $Length -gt $ImageBytes.Length) { throw 'Truncated PE section.' }
        return [int]$offset
    }
    throw "Invalid PE RVA $Rva"
}

function Get-PeResources([byte[]]$ImageBytes) {
    $pe = Get-PeHeader $ImageBytes
    if ([BitConverter]::ToUInt32($ImageBytes, $pe + 132) -lt 3) { throw 'Missing PE resources.' }
    $rva = [BitConverter]::ToUInt32($ImageBytes, $pe + 152)
    $size = [BitConverter]::ToUInt32($ImageBytes, $pe + 156)
    $root = Get-RawOffset $ImageBytes $pe $rva $size
    return @{ Image = $ImageBytes; Root = $root; End = $root + $size; Pe = $pe }
}

# Directory and leaf offsets are relative to the resource root. A language
# directory must have exactly one numeric entry, optionally a specific LANGID.
function Get-ResourceEntry($Resources, [int]$Directory, [int]$Id, [switch]$Leaf) {
    $image = $Resources.Image
    if ($Directory -lt $Resources.Root -or $Directory + 16 -gt $Resources.End) { throw 'Invalid resource directory.' }
    $named = [BitConverter]::ToUInt16($image, $Directory + 12)
    $count = [int]$named + [BitConverter]::ToUInt16($image, $Directory + 14)
    if ($Directory + 16 + 8 * $count -gt $Resources.End) { throw 'Truncated resource directory.' }
    if ($Leaf -and ($named -or $count -ne 1)) { throw 'Expected a single numeric resource language.' }
    for ($n = $named; $n -lt $count; $n++) {
        $entry = $Directory + 16 + 8 * $n
        if ($Id -ge 0 -and [BitConverter]::ToInt32($image, $entry) -ne $Id) { continue }
        $relative = [BitConverter]::ToInt32($image, $entry + 4)
        if (($relative -lt 0) -eq $Leaf.IsPresent) { throw 'Invalid PE resource tree.' }
        return $Resources.Root + ($relative -band 0x7fffffff)
    }
    throw "Missing PE resource entry $Id"
}

function Get-PeResource($Resources, [int]$Parent, [int]$Id, [int]$Language = -1) {
    $languages = Get-ResourceEntry $Resources $Parent $Id
    $leaf = Get-ResourceEntry $Resources $languages $Language -Leaf
    if ($leaf + 16 -gt $Resources.End) { throw "Truncated PE resource entry $Id" }
    $image = $Resources.Image
    $rva = [BitConverter]::ToUInt32($image, $leaf)
    $length = [BitConverter]::ToUInt32($image, $leaf + 4)
    $offset = Get-RawOffset $image $Resources.Pe $rva $length
    if ($offset -lt $Resources.Root -or $offset + $length -gt $Resources.End) { throw "Invalid PE resource $Id" }
    return @{ Offset = $offset; Length = [int]$length }
}

function Assert-NativeTool([string]$Path) {
    $image = [IO.File]::ReadAllBytes($Path)
    $pe = Get-PeHeader $image
    # Inspect IMAGE_IMPORT_DESCRIPTOR names, not arbitrary strings. An upgrade
    # can mention a former installer without linking its runtime.
    $rva = [BitConverter]::ToUInt32($image, $pe + 144)
    $size = [BitConverter]::ToUInt32($image, $pe + 148)
    $start = Get-RawOffset $image $pe $rva $size
    for ($entry = $start; $entry + 20 -le $start + $size; $entry += 20) {
        $name = [BitConverter]::ToUInt32($image, $entry + 12)
        if (!$name -and $entry -gt $start) { return }
        $offset = Get-RawOffset $image $pe $name
        $end = [Array]::IndexOf($image, [byte]0, [int]$offset)
        if ($end -le $offset) { throw "Bad import name in $Path" }
        $library = [Text.Encoding]::ASCII.GetString($image, $offset, $end - $offset)
        if ($library -match '^(?:msi\.dll|Qt[56]|vcruntime|msvcp[0-9]|msvcr[0-9]|ucrtbase|api-ms-win-crt-)') {
            throw "Unexpected import $library in $Path"
        }
    }
    throw "Invalid import directory in $Path"
}

function Get-VerifiedResource($Resources, [int]$Parent, [int]$Id) {
    $item = Get-PeResource $Resources $Parent $Id 0
    $digest = Get-PeResource $Resources $Parent ($Id + 1) 0
    if ($digest.Length -ne 32) { throw "Missing raw SHA-256 digest for setup resource $Id" }
    $expected = [BitConverter]::ToString($Resources.Image, $digest.Offset, $digest.Length)
    $sha = [Security.Cryptography.SHA256]::Create()
    try { $actual = [BitConverter]::ToString($sha.ComputeHash($Resources.Image, $item.Offset, $item.Length)) }
    finally { $sha.Dispose() }
    if ($actual -cne $expected) { throw "Setup resource $Id failed SHA-256 verification." }
    return $item
}

# Inspect CFFOLDER and CFFILE before invoking expand.exe. The cabinet must
# contain only F0001, F0002, ... with no paths, spanning or duplicate names.
function Assert-CabinetIndex([byte[]]$Image, [int]$Start, [int]$Length, [int]$Count) {
    if ($Length -lt 44 -or [BitConverter]::ToUInt32($Image, $Start) -ne 0x4643534d -or
        [BitConverter]::ToUInt32($Image, $Start + 8) -ne $Length -or
        [BitConverter]::ToUInt16($Image, $Start + 28) -ne $Count -or
        [BitConverter]::ToUInt16($Image, $Start + 30) -ne 0 -or
        [BitConverter]::ToUInt16($Image, $Start + 34) -ne 0) { throw 'Expected a single cabinet.' }
    $folders = [BitConverter]::ToUInt16($Image, $Start + 26)
    $files = [BitConverter]::ToUInt32($Image, $Start + 16)
    if (!$folders -or $files -ne 36 + 8 * $folders -or $files + 22 * $Count -gt $Length) {
        throw 'Invalid cabinet file directory.'
    }
    for ($i = 0; $i -lt $folders; $i++) {
        if ([BitConverter]::ToUInt16($Image, $Start + 42 + 8 * $i) -ne 1) { throw 'Expected MSZIP compression.' }
    }
    for ($i = 0; $i -lt $Count; $i++) {
        $entry = $Start + $files + 22 * $i
        if ([BitConverter]::ToUInt16($Image, $entry + 8) -ge $folders -or $Image[$entry + 21] -ne 0 -or
            [Text.Encoding]::ASCII.GetString($Image, $entry + 16, 5) -cne ('F{0:D4}' -f ($i + 1))) {
            throw 'Unexpected cabinet entry.'
        }
    }
}

function Export-SetupCabinet([string]$Setup, [string]$Destination) {
    $image = [IO.File]::ReadAllBytes($Setup)
    $resources = Get-PeResources $image
    $data = Get-ResourceEntry $resources $resources.Root 10 # RT_RCDATA
    if ([BitConverter]::ToUInt32($image, $data + 12) -ne 0x40000) { throw 'Unexpected setup resources.' }
    $cab = Get-VerifiedResource $resources $data 201
    $manifest = Get-VerifiedResource $resources $data 203
    $text = [Text.Encoding]::ASCII.GetString($image, $manifest.Offset, $manifest.Length)
    if ($manifest.Length -gt 65536 -or $text -cnotmatch '\A(?:[!-~]+\n){2,257}\z') {
        throw 'Expected a bounded ASCII manifest with LF line endings.'
    }
    $lines = $text.TrimEnd([char]10).Split([char]10)
    Assert-CabinetIndex $image $cab.Offset $cab.Length ($lines.Length - 1)
    $stream = [IO.File]::Open($Destination, 'CreateNew', 'Write', 'None')
    try { $stream.Write($image, $cab.Offset, $cab.Length) }
    finally { $stream.Dispose() }
    return ,$lines
}
