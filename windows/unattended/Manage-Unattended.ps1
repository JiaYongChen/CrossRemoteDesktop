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
    [string]$ExpectedFrontendDigest,
    [IO.TextWriter]$Diagnostics = $null
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Initialize-UpdateDiagnostics {
    $script:updateStage = 'package'
    $script:updateFile = ''
    $script:reportedFailure = $false
    $script:probeFailure = 'Service version, protocol or listener check failed.'
    $script:probeExit = $null
}

# Only load Restart Manager on a sharing violation. Register the exact installed
# file, not a module name which might also be loaded from a different directory.
function Get-UpdateFileHolders([string]$Path) {
    if (!('UltraDesktop.FileUsage' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;

namespace UltraDesktop {
    public static class FileUsage {
        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        public struct ProcessInfo {
            // RM_UNIQUE_PROCESS is a DWORD followed by a FILETIME (two DWORDs).
            public uint Id, StartLow, StartHigh;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string AppName;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)] public string ServiceName;
            public uint AppType, AppStatus, SessionId;
            public int Restartable;

            public string ImageName() {
                try {
                    using (var process = Process.GetProcessById((int)Id)) {
                        // Never attribute a reused PID to the new process.
                        if (process.StartTime.ToFileTimeUtc() == (((long)StartHigh << 32) | StartLow))
                            return process.MainModule.ModuleName;
                    }
                } catch (System.ComponentModel.Win32Exception) {
                    // A protected process may expose only its Restart Manager name.
                } catch (InvalidOperationException) {
                } catch (ArgumentException) {
                }
                return AppName;
            }
        }

        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
        static extern int RmStartSession(out uint session, uint flags, StringBuilder key);
        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
        static extern int RmRegisterResources(uint session, uint files, string[] paths,
            uint applications, IntPtr processes, uint services, IntPtr names);
        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("rstrtmgr.dll", ExactSpelling = true)]
        static extern int RmGetList(uint session, out uint needed, ref uint count,
            [Out] ProcessInfo[] apps, out uint reasons);
        [DefaultDllImportSearchPaths(DllImportSearchPath.System32)]
        [DllImport("rstrtmgr.dll", ExactSpelling = true)]
        static extern int RmEndSession(uint session);

        public static ProcessInfo[] Query(string path) {
            const int MoreData = 234;
            uint session;
            if (RmStartSession(out session, 0, new StringBuilder(33)) != 0) return null;
            try {
                if (RmRegisterResources(session, 1, new[] { path }, 0, IntPtr.Zero, 0, IntPtr.Zero) != 0)
                    return null;
                // The number of users can change between calls.
                var apps = new ProcessInfo[4];
                for (int attempt = 0; attempt < 3; ++attempt) {
                    uint count = (uint)apps.Length, needed, reasons;
                    int result = RmGetList(session, out needed, ref count, apps, out reasons);
                    if (result == 0) {
                        Array.Resize(ref apps, (int)count);
                        return apps;
                    }
                    if (result != MoreData) break;
                    apps = new ProcessInfo[needed];
                }
                return null;
            } finally {
                RmEndSession(session);
            }
        }
    }
}
'@
    }
    $seen = @{}
    foreach ($app in [UltraDesktop.FileUsage]::Query($Path)) {
        if (!$app.Id -or $seen.ContainsKey($app.Id)) { continue }
        $seen[$app.Id] = $true
        $name = ''
        try { $name = [IO.Path]::GetFileName($app.ImageName()) } catch {}
        if ($name -and $name.Length -gt 100) { $name = $name.Substring(0, 97) + '...' }
        @{ pid = $app.Id; name = $name }
    }
}

# The caller owns the writer. Never open a caller-supplied path from the elevated process.
function Write-UpdateEvent([string]$Kind, [string]$Stage = $script:updateStage,
                           [string]$Component = $script:updateFile,
                           [System.Management.Automation.ErrorRecord]$Failure,
                           [string]$Rollback, [string]$Backup) {
    if ($null -eq $Diagnostics) { return }
    try {
        if ($Kind -eq 'error' -and $script:reportedFailure) { return }
        $entry = [ordered]@{ kind = $Kind; stage = $Stage }
        if ($Component) { $entry.file = $Component }
        if ($Failure) {
            # Do not serialize ErrorRecord, invocation text, arguments or environment data.
            $entry.message = $Failure.Exception.Message
            if ($Stage -eq 'health' -and $null -ne $script:probeExit -and
                $entry.message -eq $script:probeFailure) { $entry.probe = $script:probeExit }
            if ($Failure.InvocationInfo) { $entry.line = $Failure.InvocationInfo.ScriptLineNumber }
            $cause = $Failure.Exception.GetBaseException()
            if ($cause -is [ComponentModel.Win32Exception]) {
                $entry.code = $cause.NativeErrorCode
            } elseif ($cause -isnot [System.Management.Automation.RuntimeException]) {
                $entry.code = $cause.HResult
                # File system exceptions often wrap the Win32 error (e.g. sharing violation 32).
                if (($entry.code -band 0xffff0000) -eq 0x80070000) { $entry.code = $entry.code -band 0xffff }
            }
            if ($Kind -eq 'error' -and $Stage -in 'inventory','inuse','replace' -and
                $entry.Contains('code') -and $entry.code -in 32,33 -and $Component -in $files) {
                # A missing API, restricted PowerShell or a transient lock must not hide the original error.
                $entry.holders = @()
                try {
                    $holders = @(Get-UpdateFileHolders (Join-Path $destination $Component))
                    # Keep the diagnostic event below the 16 KiB pipe record limit.
                    if ($holders.Count -gt 16) {
                        $entry.holdersOmitted = $holders.Count - 16
                        $holders = $holders[0..15]
                    }
                    $entry.holders = $holders
                } catch {}
            }
        }
        if ($Rollback) { $entry.rollback = $Rollback }
        if ($Backup) { $entry.backup = $Backup }
        $Diagnostics.WriteLine((ConvertTo-Json -InputObject $entry -Depth 4 -Compress))
        $Diagnostics.Flush()
        if ($Kind -eq 'error') { $script:reportedFailure = $true }
    } catch {
        # A broken diagnostics channel must never interrupt an update or rollback.
    }
}

function Set-UpdateStage([string]$Name, [string]$Component = '') {
    $script:updateStage = $Name
    $script:updateFile = $Component
    Write-UpdateEvent stage
}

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
function Assert-LocalItem([string]$Path) {
    $item = Get-Item -LiteralPath $Path -Force
    if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw "Unexpected link at $Path"
    }
}
function Test-ReleaseFiles {
    Set-UpdateStage package
    $script:Source = (Resolve-Path -LiteralPath $Source).ProviderPath
    Assert-LocalItem $Source
    foreach ($subdir in 'tls','platforms') { Assert-LocalItem (Join-Path $Source $subdir) }
    foreach ($file in $files) {
        $script:updateFile = $file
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
    $script:updateFile = ''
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
    Set-UpdateStage frontend 'UltraDesktop.exe'
    $actual = Get-FileDigest (Join-Path $Directory 'UltraDesktop.exe')
    if ($Expected -and $actual -ne $Expected) { throw 'Unexpected frontend executable.' }
    return $actual
}
function Get-VerifiedDigests([string]$Directory) {
    $hashes = [ordered]@{}
    foreach ($file in $files) {
        $script:updateFile = $file
        $hashes[$file] = Get-FileDigest (Join-Path $Directory $file)
    }
    $script:updateFile = ''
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
    Set-UpdateStage package
    $sourceHashes = Get-VerifiedDigests $Source
    Set-UpdateStage install
    foreach ($subdir in 'tls','platforms') {
        $null = New-Item -Path (Join-Path $destination $subdir) -ItemType Directory
    }
    foreach ($file in $files) {
        $script:updateFile = $file
        [IO.File]::Copy((Join-Path $Source $file), (Join-Path $destination $file))
    }
    # Only the protected copies, never files in the application folder, may run elevated.
    Set-UpdateStage verify
    $staged = Get-VerifiedDigests $destination
    foreach ($file in $files) {
        $script:updateFile = $file
        if ($sourceHashes[$file] -ne $staged[$file]) { throw "Staged file changed: $file" }
    }
}
function New-UpdateLock {
    Set-UpdateStage lock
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
function Get-ProbeFailure([int]$ExitCode) {
    # These are private --check-update results, not Win32 errors or updater exit codes.
    $script:probeExit = $ExitCode
    $reason = switch ($ExitCode) {
        2 { 'Invalid health check arguments.' }
        3 { 'The probe version does not match the expected package version.' }
        4 { 'Cannot communicate with the running service.' }
        5 { 'Invalid service health protocol response.' }
        6 { 'The running service version does not match the package.' }
        7 { 'The service is not listening on its configured port.' }
        default { 'Service version, protocol or listener check failed.' }
    }
    return "$reason (probe exit $ExitCode)"
}

function Test-UpdatedService {
    $script:probeExit = $null
    # The installed binary only performs an authenticated, read-only local health query.
    $probe = Join-Path $destination 'UltraDesktopService.exe'
    for ($i = 0; $i -lt 5; ++$i) {
        $status = Get-ServicePhase
        if ($status -ne 'Running') {
            $script:probeFailure = "The service is not running (status: $status)."
            return $false
        }
        $process = Start-Process -FilePath $probe -ArgumentList @('--check-update', $ExpectedVersion) `
            -WindowStyle Hidden -WorkingDirectory $destination -PassThru
        try {
            if (!$process.WaitForExit(3000)) {
                # Only this short-lived child probe, never a service or a logon process.
                if (!$process.HasExited) { $process.Kill() }
                $null = $process.WaitForExit(3000)
                $script:probeFailure = 'Service health check timed out after 3000 ms.'
                return $false
            }
            if ($null -eq $process.ExitCode) {
                $script:probeFailure = 'Cannot read the service health check exit code.'
                return $false
            }
            if ($process.ExitCode -eq 0) { return $true }
            $script:probeFailure = Get-ProbeFailure $process.ExitCode
        } finally { $process.Dispose() }
        Start-Sleep -Milliseconds 250
    }
    return $false
}

function Invoke-ServiceUpdate {
    # The work directory is on the destination volume with Program Files permissions.
    # No registration, DPAPI identity, access policy or other user data is copied or removed.
    Set-UpdateStage inventory
    Assert-LocalItem $destination
    Assert-LocalItem (Join-Path $destination 'tls')
    $platforms = Join-Path $destination 'platforms'
    $createPlatforms = !(Test-Path -LiteralPath $platforms)
    if (!$createPlatforms) { Assert-LocalItem $platforms }
    $phase = Get-ServicePhase
    if ($phase -notin 'Running','Stopped') { throw "Service is busy: $phase" }
    $changes = @()
    Set-UpdateStage package
    $hashes = Get-VerifiedDigests $Source
    Set-UpdateStage inventory
    $originals = @{}
    foreach ($file in $files) {
        $script:updateFile = $file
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
            Set-UpdateStage health 'UltraDesktopService.exe'
            if (Test-UpdatedService) { return }
            Set-UpdateStage stop
            Stop-UpdateService
        }
        try {
            Set-UpdateStage start
            Start-UpdateService
            Set-UpdateStage health 'UltraDesktopService.exe'
            if (!(Test-UpdatedService)) { throw $script:probeFailure }
        } catch {
            Write-UpdateEvent error -Failure $_
            if ($phase -eq 'Stopped') {
                Set-UpdateStage rollback
                try {
                    if ((Get-ServicePhase) -ne 'Stopped') { Stop-UpdateService }
                    Write-UpdateEvent rollback -Rollback succeeded
                } catch {
                    Write-UpdateEvent rollback -Failure $_ -Rollback failed
                    throw
                }
            }
            throw
        }
        return
    }

    # Never replace an in-use logon component or force LogonUI to exit.
    if ($changes -contains 'UltraDesktopCredentialProvider.dll') {
        Set-UpdateStage inuse 'UltraDesktopCredentialProvider.dll'
        $provider = Join-Path $destination 'UltraDesktopCredentialProvider.dll'
        $check = [IO.File]::Open($provider, 'Open', 'ReadWrite', 'None')
        $check.Dispose()
    }
    Set-UpdateStage backup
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
            $script:updateFile = $file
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
            $script:updateFile = 'platforms'
            $null = New-Item -Path $platforms -ItemType Directory
            $createdPlatforms = $true
        }
        $restore = $true
        if ($phase -eq 'Running') {
            Set-UpdateStage stop
            Stop-UpdateService
        }
        Set-UpdateStage replace
        foreach ($file in $changes) {
            $script:updateFile = $file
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
        Set-UpdateStage verify
        foreach ($file in $files) {
            $script:updateFile = $file
            if ((Get-FileDigest (Join-Path $destination $file)) -ne $hashes[$file]) {
                throw "Installed file verification failed: $file"
            }
        }
        Set-UpdateStage start
        Start-UpdateService
        Set-UpdateStage health 'UltraDesktopService.exe'
        if (!(Test-UpdatedService)) { throw $script:probeFailure }
        $restore = $false
    } catch {
        $failure = $_
        if ($restore) {
            Write-UpdateEvent error -Failure $failure
            Set-UpdateStage rollback
            try {
                if ((Get-ServicePhase) -ne 'Stopped') { Stop-UpdateService }
                # ReplaceFile can move the original aside before failing. Include that item, too.
                [array]::Reverse($attempted)
                foreach ($file in $attempted) {
                    $script:updateFile = $file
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
                $script:updateFile = ''
                if ($createdPlatforms) { [IO.Directory]::Delete($platforms, $false) }
                foreach ($file in $originals.Keys) {
                    $script:updateFile = $file
                    if ((Get-FileDigest (Join-Path $destination $file)) -ne $originals[$file]) {
                        throw "Could not restore: $file"
                    }
                }
                $script:updateFile = ''
                if ($phase -eq 'Running') { Start-UpdateService }
                Write-UpdateEvent rollback -Rollback succeeded
            } catch {
                $keepBackup = $true
                Write-UpdateEvent rollback -Failure $_ -Rollback failed -Backup $work
                throw "Rollback incomplete. Backups retained in $work. $_"
            }
        } else {
            Write-UpdateEvent error -Failure $failure -Rollback unneeded
        }
        throw $failure
    } finally {
        if (!$keepBackup) {
            Set-UpdateStage cleanup
            try {
                foreach ($file in $staged.Keys) {
                    $script:updateFile = $file
                    [IO.File]::Delete($staged[$file])
                    [IO.File]::Delete($backups[$file])
                    [IO.File]::Delete($backups[$file] + '.replaced')
                    [IO.File]::Delete($backups[$file] + '.failed')
                    [IO.File]::Delete($backups[$file] + '.restore')
                }
                $script:updateFile = ''
                [IO.Directory]::Delete($work, $false)
            } catch {
                Write-UpdateEvent warning -Failure $_
                Write-Warning "Could not clean up $work. $_"
            }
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

Initialize-UpdateDiagnostics
try {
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
    $files = Get-PackageFiles $Configuration

    if ($Action -ne 'Uninstall') {
        Test-ReleaseFiles
        $frontend = Get-VerifiedFrontend $Source $ExpectedFrontendDigest
    }
    if ($Action -eq 'Check') {
        Set-UpdateStage package
        $null = Get-VerifiedDigests $Source
        Write-UpdateEvent success -Stage complete -Component ''
        return
    }
    Set-UpdateStage elevation
    $principal = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
    if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
        throw 'Installation, update and removal require an elevated x64 console.'
    }

    if ($Action -eq 'Update' -or $Action -eq 'Install') {
        Set-UpdateStage version $files[0]
        $candidate = [Diagnostics.FileVersionInfo]::GetVersionInfo((Join-Path $Source $files[0])).ProductVersion
        if ($candidate -notmatch '^\d{1,3}\.\d{1,3}\.\d{1,3}$' -or
            ($ExpectedVersion -and $candidate -ne $ExpectedVersion)) { throw 'Invalid service package version.' }
        $ExpectedVersion = $candidate
    }

    if ($Action -eq 'Update') {
        Set-UpdateStage registration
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
            Set-UpdateStage version $files[0]
            $current = [Diagnostics.FileVersionInfo]::GetVersionInfo((Join-Path $destination $files[0])).ProductVersion
            if ($current -and [version]$current -gt [version]$candidate) { throw 'Attempted service downgrade.' }
            # Do not change service startup policy until the package has been verified.
            Set-UpdateStage package
            $null = Get-VerifiedDigests $Source
            if ($service.Start -ne 2) {
                Set-UpdateStage registration
                $oldStartup = switch ($service.Start) {
                    3 { 'Manual' }
                    4 { 'Disabled' }
                    default { throw 'Unexpected service startup type.' }
                }
                Set-Service -Name $serviceName -StartupType Automatic
                $restoreStartup = $oldStartup
            }
            Invoke-ServiceUpdate
            Set-UpdateStage frontend 'UltraDesktop.exe'
            New-ItemProperty -LiteralPath $serviceKey -Name FrontendSHA256 -PropertyType String -Value $frontend -Force | Out-Null
        } catch {
            Write-UpdateEvent error -Failure $_
            if ($restoreStartup) {
                try {
                    Set-Service -Name $serviceName -StartupType $restoreStartup
                } catch {
                    Write-UpdateEvent rollback -Stage rollback -Component '' -Failure $_ -Rollback failed
                    throw
                }
            }
            if ($_.Exception.Message -like 'Rollback incomplete*') {
                [Console]::Error.WriteLine($_.Exception.Message)
                exit 23
            }
            throw
        } finally { $lock.Dispose() }
        Write-UpdateEvent success -Stage complete -Component ''
        return
    }

    if ($Action -eq 'Install') {
        Set-UpdateStage registration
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
        Set-UpdateStage install
        New-Item -Path $destination -ItemType Directory | Out-Null
        try {
            Copy-NewPackage
            Set-UpdateStage install $files[0]
            New-Service -Name $serviceName -BinaryPathName $executable -StartupType Automatic -DisplayName 'UltraDesktop unattended access' | Out-Null
            $createdService = $true
            Set-UpdateStage frontend 'UltraDesktop.exe'
            New-ItemProperty -LiteralPath $serviceKey -Name FrontendSHA256 -PropertyType String -Value $frontend -Force | Out-Null
            Set-UpdateStage start
            Start-UpdateService
            Set-UpdateStage health 'UltraDesktopService.exe'
            if (!(Test-UpdatedService)) { throw $script:probeFailure }
            Set-UpdateStage registration 'UltraDesktopCredentialProvider.dll'
            $createdRegistration = $true
            New-Item -Path $classKey | Out-Null
            New-Item -Path $serverKey -Value $providerFile | Out-Null
            New-ItemProperty -LiteralPath $serverKey -Name ThreadingModel -PropertyType String -Value Apartment | Out-Null
            New-Item -Path $providerKey -Value 'UltraDesktop' | Out-Null
            Write-Output 'Installed and verified.'
        } catch {
            Write-UpdateEvent error -Failure $_
            Set-UpdateStage rollback
            try {
                if ($createdRegistration) { Remove-ProviderRegistration }
                if ($createdService) { Remove-LocalService }
                Remove-InstalledFiles
                Write-UpdateEvent rollback -Rollback succeeded
            } catch {
                Write-UpdateEvent rollback -Failure $_ -Rollback failed
                throw
            }
            throw
        }
        Write-UpdateEvent success -Stage complete -Component ''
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
    Write-UpdateEvent success -Stage complete -Component ''
} catch {
    if ($null -eq $Diagnostics) { throw }
    Write-UpdateEvent error -Failure $_
    # The launcher reports exceptions that occur before this script starts.
    exit 1
}
