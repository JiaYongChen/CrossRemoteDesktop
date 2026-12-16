#Requires -Version 5.1
[CmdletBinding()]
param(
    [ValidateSet('Check', 'Install', 'Update', 'Uninstall')]
    [string]$Action = 'Check',
    [string]$Source = (Join-Path $PSScriptRoot '..\..\Release'),
    [ValidateSet('Debug', 'Release')]
    [string]$Configuration = 'Release',
    [ValidatePattern('^\d{1,3}\.\d{1,3}\.\d{1,3}$')]
    [string]$ExpectedVersion,
    [ValidatePattern('^[a-fA-F0-9]{64}$')]
    [string]$ExpectedDigest,
    [ValidatePattern('^[a-fA-F0-9]{64}$')]
    [string]$ExpectedFrontendDigest
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if (-not [Environment]::Is64BitProcess -or $env:OS -ne 'Windows_NT') {
    throw 'Use x64 PowerShell on Windows.'
}
$serviceName = 'UltraDesktopService'
$providerId = '{E2B0B0F2-B052-47F9-B038-F46FB063A1B9}'
$providerKey = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\$providerId"
$classKey = "HKLM:\SOFTWARE\Classes\CLSID\$providerId"
$serverKey = "$classKey\InprocServer32"
$bindingKey = 'HKLM:\SOFTWARE\UltraDesktop\Unattended'
$serviceKey = "HKLM:\SYSTEM\CurrentControlSet\Services\$serviceName"
$destination = Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'UltraDesktop Unattended'
$providerFile = Join-Path $destination 'UltraDesktopCredentialProvider.dll'
$executable = '"' + (Join-Path $destination 'UltraDesktopService.exe') + '"'
function Get-PackageFiles([string]$Build) {
    $suffix = if ($Build -eq 'Debug') { 'd' } else { '' }
    return @(
        'UltraDesktopService.exe', 'UltraDesktopAgent.exe',
        'UltraDesktopCredentialProvider.dll', "Qt6Core$suffix.dll", "Qt6Gui$suffix.dll", "Qt6Network$suffix.dll",
        'libcrypto-3-x64.dll', 'libssl-3-x64.dll', 'turbojpeg.dll',
        "tls\qopensslbackend$suffix.dll", "tls\qcertonlybackend$suffix.dll", "tls\qschannelbackend$suffix.dll",
        "platforms\qwindows$suffix.dll"
    )
}
$files = Get-PackageFiles $Configuration
function Assert-LocalItem([string]$Path) {
    $item = Get-Item -LiteralPath $Path -Force
    if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw "Unexpected link at $Path"
    }
}
function Test-ReleaseFiles {
    $script:Source = (Resolve-Path -LiteralPath $Source).ProviderPath
    Assert-LocalItem $Source
    foreach ($subdir in 'tls','platforms') { Assert-LocalItem (Join-Path $Source $subdir) }
    foreach ($file in $files) {
        $path = Join-Path $Source $file
        Assert-LocalItem $path
        $reader = [IO.BinaryReader]::new([IO.File]::OpenRead($path))
        try {
            if ($reader.ReadUInt16() -ne 0x5a4d) { throw "Invalid binary $file" }
            $reader.BaseStream.Position = 60
            $reader.BaseStream.Position = $reader.ReadUInt32()
            if ($reader.ReadUInt32() -ne 0x4550 -or $reader.ReadUInt16() -ne 0x8664) {
                throw "Expected an x64 binary for $file"
            }
        } finally { $reader.Dispose() }
    }
    Write-Output "Checked $($files.Count) x64 files in $Source"
}
function Get-FileDigest([string]$Path) {
    Assert-LocalItem $Path
    $stream = [IO.File]::OpenRead($Path)
    try {
        $sha = [Security.Cryptography.SHA256]::Create()
        try { return [BitConverter]::ToString($sha.ComputeHash($stream)).Replace('-', '') }
        finally { $sha.Dispose() }
    } finally { $stream.Dispose() }
}
function Get-VerifiedFrontend([string]$Directory, [string]$Expected) {
    $actual = Get-FileDigest (Join-Path $Directory 'UltraDesktop.exe')
    if ($Expected -and $actual -ne $Expected) { throw 'Unexpected frontend executable.' }
    return $actual
}
function Get-VerifiedDigests([string]$Directory) {
    $hashes = [ordered]@{}
    foreach ($file in $files) { $hashes[$file] = Get-FileDigest (Join-Path $Directory $file) }
    if ($ExpectedDigest) {
        $sha = [Security.Cryptography.SHA256]::Create()
        try {
            $combined = [Text.Encoding]::ASCII.GetBytes(($hashes.Values -join '').ToUpperInvariant())
            $actual = [BitConverter]::ToString($sha.ComputeHash($combined)).Replace('-', '')
            if ($actual -ne $ExpectedDigest) { throw 'Package contents differ from the approved build.' }
        } finally { $sha.Dispose() }
    }
    return $hashes
}
function Copy-NewPackage {
    $sourceHashes = Get-VerifiedDigests $Source
    foreach ($subdir in 'tls','platforms') {
        $null = New-Item -Path (Join-Path $destination $subdir) -ItemType Directory
    }
    foreach ($file in $files) {
        [IO.File]::Copy((Join-Path $Source $file), (Join-Path $destination $file))
    }
    # Only the protected copies, never files in the application folder, may run elevated.
    $staged = Get-VerifiedDigests $destination
    foreach ($file in $files) {
        if ($sourceHashes[$file] -ne $staged[$file]) { throw "Staged file changed: $file" }
    }
}
function New-UpdateLock {
    Assert-LocalItem $destination
    return [IO.FileStream]::new((Join-Path $destination '.update.lock'), [IO.FileMode]::CreateNew,
        [IO.FileAccess]::ReadWrite, [IO.FileShare]::None, 1, [IO.FileOptions]::DeleteOnClose)
}
function Get-ServicePhase {
    return (Get-Service -Name $serviceName -ErrorAction Stop).Status.ToString()
}
function Stop-UpdateService {
    $service = Get-Service -Name $serviceName -ErrorAction Stop
    if ($service.Status -ne 'Stopped') {
        if ($service.Status -ne 'StopPending') { $service.Stop() }
        $service.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(20))
    }
}
function Start-UpdateService {
    $service = Get-Service -Name $serviceName -ErrorAction Stop
    if ($service.Status -ne 'Running') {
        if ($service.Status -ne 'StartPending') { $service.Start() }
        $service.WaitForStatus('Running', [TimeSpan]::FromSeconds(20))
    }
}
function Test-UpdatedService {
    # The installed binary only performs an authenticated, read-only local health query.
    $probe = Join-Path $destination 'UltraDesktopService.exe'
    for ($i = 0; $i -lt 5; ++$i) {
        if ((Get-ServicePhase) -ne 'Running') { return $false }
        $process = Start-Process -FilePath $probe -ArgumentList @('--check-update', $ExpectedVersion) `
            -WindowStyle Hidden -WorkingDirectory $destination -PassThru
        try {
            if (!$process.WaitForExit(3000)) {
                # Only this short-lived child probe, never a service or a logon process.
                if (!$process.HasExited) { $process.Kill() }
                $null = $process.WaitForExit(3000)
                return $false
            }
            if ($process.ExitCode -eq 0) { return $true }
        } finally { $process.Dispose() }
        Start-Sleep -Milliseconds 250
    }
    return $false
}

function Invoke-ServiceUpdate {
    # The work directory is on the destination volume with Program Files permissions.
    # No registration, DPAPI identity, access policy or other user data is copied or removed.
    Assert-LocalItem $destination
    Assert-LocalItem (Join-Path $destination 'tls')
    $platforms = Join-Path $destination 'platforms'
    $createPlatforms = !(Test-Path -LiteralPath $platforms)
    if (!$createPlatforms) { Assert-LocalItem $platforms }
    $phase = Get-ServicePhase
    if ($phase -notin 'Running','Stopped') { throw "Service is busy: $phase" }
    $changes = @()
    $hashes = Get-VerifiedDigests $Source
    $originals = @{}
    foreach ($file in $files) {
        $target = Join-Path $destination $file
        if (Test-Path -LiteralPath $target) {
            $originals[$file] = Get-FileDigest $target
        } elseif ($file -like 'UltraDesktop*') {
            throw "Missing installed component: $file"
        }
        if ($hashes[$file] -ne $originals[$file]) { $changes += $file }
    }
    if (!$changes.Count) {
        if ($phase -eq 'Running') {
            # A pending upgrade may have replaced the files but left the old process alive.
            if (Test-UpdatedService) { return }
            Stop-UpdateService
        }
        try {
            Start-UpdateService
            if (!(Test-UpdatedService)) { throw 'Service version, protocol or listener check failed.' }
        } catch {
            if ($phase -eq 'Stopped' -and (Get-ServicePhase) -ne 'Stopped') { Stop-UpdateService }
            throw
        }
        return
    }

    # Never replace an in-use logon component or force LogonUI to exit.
    if ($changes -contains 'UltraDesktopCredentialProvider.dll') {
        $provider = Join-Path $destination 'UltraDesktopCredentialProvider.dll'
        $check = [IO.File]::Open($provider, 'Open', 'ReadWrite', 'None')
        $check.Dispose()
    }
    $work = Join-Path $destination ('.update-' + [guid]::NewGuid().ToString('N'))
    $null = New-Item -Path $work -ItemType Directory
    $staged = @{}
    $backups = @{}
    $attempted = @()
    $restore = $false
    $keepBackup = $false
    $createdPlatforms = $false
    try {
        foreach ($file in $changes) {
            $number = $staged.Count
            $staged[$file] = Join-Path $work "$number.new"
            $backups[$file] = Join-Path $work "$number.old"
            [IO.File]::Copy((Join-Path $Source $file), $staged[$file])
            if ((Get-FileDigest $staged[$file]) -ne $hashes[$file]) { throw "Cannot verify staged file: $file" }
            if ($originals.ContainsKey($file)) {
                [IO.File]::Copy((Join-Path $destination $file), $backups[$file])
                if ((Get-FileDigest $backups[$file]) -ne $originals[$file]) { throw "Cannot verify backup: $file" }
            }
        }
        if ($createPlatforms) {
            $null = New-Item -Path $platforms -ItemType Directory
            $createdPlatforms = $true
        }
        $restore = $true
        if ($phase -eq 'Running') { Stop-UpdateService }
        foreach ($file in $changes) {
            $target = Join-Path $destination $file
            if (!$originals.ContainsKey($file)) {
                [IO.File]::Move($staged[$file], $target)
                $attempted += $file
                continue
            }
            if ((Get-FileDigest $target) -ne $originals[$file]) { throw "Installed file changed: $file" }
            $attempted += $file
            # The session agent can take a moment to release its executable and libraries.
            for ($attempt = 0; ; ++$attempt) {
                try {
                    [IO.File]::Replace($staged[$file], $target, ($backups[$file] + '.replaced'))
                    break
                } catch [IO.IOException] {
                    if ($attempt -ge 12) { throw }
                    Start-Sleep -Milliseconds 200
                }
            }
        }
        foreach ($file in $files) {
            if ((Get-FileDigest (Join-Path $destination $file)) -ne $hashes[$file]) {
                throw "Installed file verification failed: $file"
            }
        }
        Start-UpdateService
        if (!(Test-UpdatedService)) { throw 'Service version, protocol or listener check failed.' }
        $restore = $false
    } catch {
        $failure = $_
        if ($restore) {
            try {
                if ((Get-ServicePhase) -ne 'Stopped') { Stop-UpdateService }
                # ReplaceFile can move the original aside before failing. Include that item, too.
                [array]::Reverse($attempted)
                foreach ($file in $attempted) {
                    $target = Join-Path $destination $file
                    if (!$originals.ContainsKey($file)) {
                        if ((Get-FileDigest $target) -ne $hashes[$file]) { throw "Added file changed: $file" }
                        [IO.File]::Delete($target)
                        continue
                    }
                    if ([IO.File]::Exists($target) -and (Get-FileDigest $target) -eq $originals[$file]) { continue }
                    $copy = $backups[$file] + '.restore'
                    [IO.File]::Copy($backups[$file], $copy)
                    for ($attempt = 0; ; ++$attempt) {
                        try {
                            if ([IO.File]::Exists($target)) {
                                [IO.File]::Replace($copy, $target, ($backups[$file] + '.failed'))
                            } else {
                                [IO.File]::Move($copy, $target)
                            }
                            break
                        } catch [IO.IOException] {
                            if ($attempt -ge 12) { throw }
                            Start-Sleep -Milliseconds 200
                        }
                    }
                }
                if ($createdPlatforms) { [IO.Directory]::Delete($platforms, $false) }
                foreach ($file in $originals.Keys) {
                    if ((Get-FileDigest (Join-Path $destination $file)) -ne $originals[$file]) {
                        throw "Could not restore: $file"
                    }
                }
                if ($phase -eq 'Running') { Start-UpdateService }
            } catch {
                $keepBackup = $true
                throw "Rollback incomplete. Backups retained in $work. $_"
            }
        }
        throw $failure
    } finally {
        if (!$keepBackup) {
            try {
                foreach ($file in $staged.Keys) {
                    [IO.File]::Delete($staged[$file])
                    [IO.File]::Delete($backups[$file])
                    [IO.File]::Delete($backups[$file] + '.replaced')
                    [IO.File]::Delete($backups[$file] + '.failed')
                    [IO.File]::Delete($backups[$file] + '.restore')
                }
                [IO.Directory]::Delete($work, $false)
            } catch { Write-Warning "Could not clean up $work. $_" }
        }
    }
}

function Remove-InstalledFiles {
    foreach ($file in $files) {
        $path = Join-Path $destination $file
        if (Test-Path -LiteralPath $path -PathType Leaf) {
            Assert-LocalItem $path
            Remove-Item -LiteralPath $path -Force
        }
    }
    foreach ($directory in @((Join-Path $destination 'tls'), (Join-Path $destination 'platforms'), $destination)) {
        if (Test-Path -LiteralPath $directory) {
            [IO.Directory]::Delete($directory, $false)
        }
    }
}
function Remove-LocalService {
    if ((Get-Service -Name $serviceName).Status -ne 'Stopped') { Stop-Service -Name $serviceName }
    & (Join-Path ([Environment]::SystemDirectory) 'sc.exe') delete $serviceName
    if ($LASTEXITCODE) { throw "Could not remove $serviceName" }
}
function Remove-ProviderRegistration {
    foreach ($key in @($providerKey, $serverKey, $classKey)) {
        if (Test-Path -LiteralPath $key) {
            if ((Get-Item -LiteralPath $key).SubKeyCount) { throw "Unexpected subkeys at $key" }
            Remove-Item -LiteralPath $key
        }
    }
}

if ($Action -ne 'Uninstall') {
    Test-ReleaseFiles
    $frontend = Get-VerifiedFrontend $Source $ExpectedFrontendDigest
}
if ($Action -eq 'Check') {
    $null = Get-VerifiedDigests $Source
    return
}
$principal = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Installation, update and removal require an elevated x64 console.'
}

if ($Action -eq 'Update' -or $Action -eq 'Install') {
    $candidate = [Diagnostics.FileVersionInfo]::GetVersionInfo((Join-Path $Source $files[0])).ProductVersion
    if ($candidate -notmatch '^\d{1,3}\.\d{1,3}\.\d{1,3}$' -or
        ($ExpectedVersion -and $candidate -ne $ExpectedVersion)) { throw 'Invalid service package version.' }
    $ExpectedVersion = $candidate
}

if ($Action -eq 'Update') {
    $service = Get-ItemProperty -LiteralPath $serviceKey
    if ($service.ImagePath -ne $executable -or $service.ObjectName -ne 'LocalSystem' -or $service.Type -ne 16) {
        throw 'Unexpected installed service identity.'
    }
    if ((Get-Item -LiteralPath $serverKey).GetValue('') -ne $providerFile -or
        (Get-Item -LiteralPath $providerKey).GetValue('') -ne 'UltraDesktop') {
        throw 'Unexpected provider registration.'
    }
    if ((Test-Path -LiteralPath $bindingKey) -and
        $null -ne (Get-Item -LiteralPath $bindingKey).GetValue('Binding1')) {
        throw 'Unsupported legacy binding.'
    }
    Assert-LocalItem $destination
    Assert-LocalItem (Join-Path $destination $files[0])
    $lock = New-UpdateLock
    $restoreStartup = $null
    try {
        $current = [Diagnostics.FileVersionInfo]::GetVersionInfo((Join-Path $destination $files[0])).ProductVersion
        if ($current -and [version]$current -gt [version]$candidate) { throw 'Attempted service downgrade.' }
        # Do not change service startup policy until the package has been verified.
        $null = Get-VerifiedDigests $Source
        if ($service.Start -ne 2) {
            $oldStartup = switch ($service.Start) {
                3 { 'Manual' }
                4 { 'Disabled' }
                default { throw 'Unexpected service startup type.' }
            }
            Set-Service -Name $serviceName -StartupType Automatic
            $restoreStartup = $oldStartup
        }
        Invoke-ServiceUpdate
        New-ItemProperty -LiteralPath $serviceKey -Name FrontendSHA256 -PropertyType String -Value $frontend -Force | Out-Null
    } catch {
        if ($restoreStartup) { Set-Service -Name $serviceName -StartupType $restoreStartup }
        if ($_.Exception.Message -like 'Rollback incomplete*') {
            [Console]::Error.WriteLine($_.Exception.Message)
            exit 23
        }
        throw
    } finally { $lock.Dispose() }
    return
}

if ($Action -eq 'Install') {
    foreach ($path in @($serviceKey, $providerKey, $classKey, $destination)) {
        if (Test-Path -LiteralPath $path) { throw "Already present, refusing to overwrite $path" }
    }
    if (Test-Path -LiteralPath $bindingKey) {
        $existing = Get-Item -LiteralPath $bindingKey
        if ($null -ne $existing.GetValue('Binding1') -or $null -ne $existing.GetValue('Access2')) {
            throw 'An old binding exists. Refusing to reactivate it.'
        }
    }
    $createdService = $false
    $createdRegistration = $false
    New-Item -Path $destination -ItemType Directory | Out-Null
    try {
        Copy-NewPackage
        New-Service -Name $serviceName -BinaryPathName $executable -StartupType Automatic -DisplayName 'UltraDesktop unattended access' | Out-Null
        $createdService = $true
        New-ItemProperty -LiteralPath $serviceKey -Name FrontendSHA256 -PropertyType String -Value $frontend -Force | Out-Null
        Start-UpdateService
        if (!(Test-UpdatedService)) { throw 'Service did not pass startup verification.' }
        $createdRegistration = $true
        New-Item -Path $classKey | Out-Null
        New-Item -Path $serverKey -Value $providerFile | Out-Null
        New-ItemProperty -LiteralPath $serverKey -Name ThreadingModel -PropertyType String -Value Apartment | Out-Null
        New-Item -Path $providerKey -Value 'UltraDesktop' | Out-Null
        Write-Output 'Installed and verified.'
    } catch {
        if ($createdRegistration) { Remove-ProviderRegistration }
        if ($createdService) { Remove-LocalService }
        Remove-InstalledFiles
        throw
    }
    return
}

# Both configurations may have been used on this computer. Only remove known components.
$files = @((Get-PackageFiles 'Debug') + (Get-PackageFiles 'Release') | Select-Object -Unique)
if (Test-Path -LiteralPath $destination) {
    Assert-LocalItem $destination
    foreach ($subdir in 'tls','platforms') {
        $path = Join-Path $destination $subdir
        if (Test-Path -LiteralPath $path) { Assert-LocalItem $path }
    }
}
if ((Test-Path -LiteralPath $classKey) -and
    (!(Test-Path -LiteralPath $serverKey) -or (Get-Item -LiteralPath $serverKey).GetValue('') -ne $providerFile)) {
    throw 'Provider registration does not match this installation.'
}
if ((Test-Path -LiteralPath $providerKey) -and (Get-Item -LiteralPath $providerKey).GetValue('') -ne 'UltraDesktop') {
    throw 'Unexpected provider name.'
}
if ((Test-Path -LiteralPath $serviceKey) -and (Get-Item -LiteralPath $serviceKey).GetValue('ImagePath') -ne $executable) {
    throw 'Unexpected service path.'
}
if (Test-Path -LiteralPath $serviceKey) { Stop-Service -Name $serviceName }
Remove-ProviderRegistration
if ((Test-Path -LiteralPath $bindingKey) -and
    $null -ne (Get-Item -LiteralPath $bindingKey).GetValue('Binding1')) {
    Remove-ItemProperty -LiteralPath $bindingKey -Name Binding1
}
if ((Test-Path -LiteralPath $bindingKey) -and
    $null -ne (Get-Item -LiteralPath $bindingKey).GetValue('Access2')) {
    Remove-ItemProperty -LiteralPath $bindingKey -Name Access2
}
if (Test-Path -LiteralPath $serviceKey) { Remove-LocalService }
Remove-InstalledFiles
Write-Output 'Removed unattended access and its device authorization.'
