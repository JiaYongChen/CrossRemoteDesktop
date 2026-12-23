#Requires -Version 5.1
[CmdletBinding()]
param(
    [ValidateSet('Check', 'Deploy', 'Undeploy')]
    [string]$Action = 'Check',
    [string]$Source,
    [string]$DevelopmentDataPath,
    [ValidateSet('Debug', 'Release')]
    [string]$Configuration = 'Release',
    [ValidatePattern('^\d{1,3}\.\d{1,3}\.\d{1,3}$')]
    [string]$ExpectedVersion,
    [ValidatePattern('^[a-fA-F0-9]{64}$')]
    [string]$ExpectedDigest,
    [ValidatePattern('^[a-fA-F0-9]{64}$')]
    [string]$ExpectedFrontendDigest,
    [IO.TextWriter]$Diagnostics = $null,
    [ValidatePattern('^[a-fA-F0-9]{64}$')]
    [string]$ProviderContract
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Initialize-UpdateDiagnostics {
    $script:updateStage = 'package'
    $script:updateFile = ''
    $script:reportedFailure = $false
    $script:rebootRequired = $false
    $script:rollbackFailed = $false
    $script:probeFailure = 'Service version, protocol or listener check failed.'
    $script:probeIssue = ''
    $script:probeExit = $null
}

# Only load Restart Manager on a sharing violation. Register the exact installed
# file, not a module name which might also be loaded from a different directory.
function Get-UpdateFileHolders([string]$Path) {
    if (!('UltraDesktop.FileUsage' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using Microsoft.Win32.SafeHandles;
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

            public string ImagePath() {
                // Query identity and creation time through one limited-access handle.
                // A reused PID or a Restart Manager display name cannot authorize deferral.
                using (var process = OpenProcess(0x1000, false, Id)) {
                    long created, exited, kernel, user;
                    if (process.IsInvalid || !GetProcessTimes(process, out created, out exited, out kernel, out user)
                        || created != (((long)StartHigh << 32) | StartLow)) return null;
                    var path = new StringBuilder(32768);
                    int size = path.Capacity;
                    return QueryFullProcessImageNameW(process, 0, path, ref size) ? path.ToString() : null;
                }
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

        [DllImport("kernel32.dll", SetLastError = true)]
        static extern SafeProcessHandle OpenProcess(uint access, bool inherit, uint id);
        [DllImport("kernel32.dll")]
        static extern bool GetProcessTimes(SafeProcessHandle process, out long created, out long exited,
            out long kernel, out long user);
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, ExactSpelling = true)]
        static extern bool QueryFullProcessImageNameW(SafeProcessHandle process, uint flags,
            StringBuilder image, ref int length);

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
    $logonUI = Join-Path ([Environment]::SystemDirectory) 'LogonUI.exe'
    foreach ($app in [UltraDesktop.FileUsage]::Query($Path)) {
        if (!$app.Id -or $seen.ContainsKey($app.Id)) { continue }
        $seen[$app.Id] = $true
        $name = ''
        $image = $null
        try {
            $image = $app.ImagePath()
            $name = if ($image) { [IO.Path]::GetFileName($image) } else { [IO.Path]::GetFileName($app.AppName) }
        } catch {}
        if ($name -and $name.Length -gt 100) { $name = $name.Substring(0, 97) + '...' }
        @{ pid = $app.Id; name = $name; systemLogonUI = [string]::Equals($image, $logonUI, [StringComparison]::OrdinalIgnoreCase) }
    }
}

function Get-UpdateErrorCode([System.Management.Automation.ErrorRecord]$Failure) {
    $cause = $Failure.Exception.GetBaseException()
    if ($cause -is [ComponentModel.Win32Exception]) { return $cause.NativeErrorCode }
    if ($cause -is [System.Management.Automation.RuntimeException]) { return }
    # File system exceptions often wrap the Win32 error (e.g. sharing violation 32).
    $code = $cause.HResult
    if (($code -band 0xffff0000) -eq 0x80070000) { return ($code -band 0xffff) }
    return $code
}

# The caller owns the writer. Never open a caller-supplied path from the elevated process.
function Write-UpdateEvent([string]$Kind, [string]$Stage = $script:updateStage,
                           [string]$Component = $script:updateFile,
                           [System.Management.Automation.ErrorRecord]$Failure,
                           [string]$Rollback, [string]$Backup, [array]$Holders) {
    # Even without the diagnostics pipe, exit 23 must disable manual retry.
    if ($Rollback -eq 'failed') { $script:rollbackFailed = $true }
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
            $code = Get-UpdateErrorCode $Failure
            if ($null -ne $code) { $entry.code = $code }
            if ($null -eq $Holders -and $Kind -eq 'error' -and $Stage -in 'inventory','inuse','replace' -and
                $code -in 32,33 -and $Component -in $files) {
                # A missing API, restricted PowerShell or a transient lock must not hide the original error.
                $Holders = @()
                try { $Holders = @(Get-UpdateFileHolders (Join-Path $destination $Component)) } catch {}
            }
            if ($null -ne $Holders) {
                # Keep the diagnostic event below the 16 KiB pipe record limit.
                if ($Holders.Count -gt 16) {
                    $entry.holdersOmitted = $Holders.Count - 16
                    $Holders = $Holders[0..15]
                }
                $entry.holders = $Holders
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

# ProductVersion is for display. Only the first three FileVersion fields are
# negotiated with the frontend and the health probe. The revision identifies a build.
function Get-ServiceTechnicalVersion($Info, [string]$Expected = '') {
    $technical = '{0}.{1}.{2}' -f $Info.FileMajorPart, $Info.FileMinorPart, $Info.FileBuildPart
    $revision = $Info.FilePrivatePart
    # Older packages omitted the zero revision in StringFileInfo.
    $legacy = $revision -eq 0 -and $Info.FileVersion -ceq $technical
    if ($technical -notmatch '\A[0-9]{1,3}\.[0-9]{1,3}\.[0-9]{1,3}\z' -or
        (!$legacy -and $Info.FileVersion -cne "$technical.$revision") -or
        ($Expected -and $technical -cne $Expected)) {
        throw 'Invalid service package version.'
    }
    return $technical
}

function Assert-ServiceUpgrade($Installed, [string]$Candidate) {
    # Pre-version-resource installations have no version fields at all.
    if (!$Installed.FileVersion -and !$Installed.ProductVersion -and !$Installed.FileMajorPart -and
        !$Installed.FileMinorPart -and !$Installed.FileBuildPart -and !$Installed.FilePrivatePart) { return }
    $current = Get-ServiceTechnicalVersion $Installed
    if ([version]$current -gt [version]$Candidate) { throw 'Attempted service downgrade.' }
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
    # The installed binary only performs an authenticated, read-only local health query.
    for ($i = 0; $i -lt 5; ++$i) {
        # The MSI consumes only the final attempt's category and private exit code.
        $script:probeIssue = ''
        $script:probeExit = $null
        $status = Get-ServicePhase
        if ($status -ne 'Running') {
            $script:probeIssue = 'NOT_RUNNING'
            $script:probeFailure = "The service is not running (status: $status)."
            return $false
        }
        try {
            $probe = Join-Path $destination 'UltraDesktopService.exe'
            $process = Start-Process -FilePath $probe -ArgumentList @('--check-update', $ExpectedVersion) `
                -WindowStyle Hidden -WorkingDirectory $destination -PassThru -ErrorAction Stop
        } catch {
            $script:probeIssue = 'LAUNCH'
            throw
        }
        try {
            if (!$process.WaitForExit(3000)) {
                $script:probeIssue = 'TIMEOUT'
                # Only this short-lived child probe, never a service or a logon process.
                if (!$process.HasExited) { $process.Kill() }
                $null = $process.WaitForExit(3000)
                $script:probeFailure = 'Service health check timed out after 3000 ms.'
                return $false
            }
            if ($null -eq $process.ExitCode) {
                $script:probeIssue = 'NO_EXIT'
                $script:probeFailure = 'Cannot read the service health check exit code.'
                return $false
            }
            if ($process.ExitCode -eq 0) { return $true }
            $script:probeIssue = 'EXIT'
            $script:probeFailure = Get-ProbeFailure $process.ExitCode
        } finally { $process.Dispose() }
        Start-Sleep -Milliseconds 250
    }
    return $false
}

function Test-ProviderCompatibility([string]$InstalledHash, [string]$Record) {
    if ($ProviderContract -notmatch '\A[a-f0-9]{64}\z' -or $InstalledHash -notmatch '\A[a-f0-9]{64}\z') {
        return $false
    }
    if ($Record) {
        # The third field is historical after reboot. Never authorize another
        # deferral based on that field or on the application version alone.
        if ($Record -notmatch '\A([a-f0-9]{64}):([a-f0-9]{64})(?::[a-f0-9]{64})?\z') { return $false }
        return $Matches[1] -eq $ProviderContract -and $Matches[2] -eq $InstalledHash
    }
    # Pre-record x64 packages verified for the provider/IPC sources at 63e83d3.
    return $ProviderContract -eq '6f21dffe871bd3ccae26db0010afdb77335867b869b846fdaa6200ff5f92346c' -and
        $InstalledHash -in 'AEA388D162DE89980E3DDE36A9531689CFD8F702947EBF46F1C4B21A650B92F0',
                           'B8989422E9C426BAF940B732695C3D804C8280B0EA0B1B7624428D75B3101C10'
}

function Get-ProviderDisposition([string]$InstalledHash, [string]$TargetHash, [string]$Record) {
    if ($InstalledHash -eq $TargetHash) { return $false }
    $name = 'UltraDesktopCredentialProvider.dll'
    $path = Join-Path $destination $name
    Set-UpdateStage inuse $name
    try {
        $check = [IO.File]::Open($path, 'Open', 'ReadWrite', 'None')
        $check.Dispose()
        return $false
    } catch {
        $failure = $_
        if ((Get-UpdateErrorCode $failure) -notin 32,33) { throw }
        $holders = @()
        $confirmed = $false
        try {
            $holders = @(Get-UpdateFileHolders $path)
            $confirmed = $holders.Count -gt 0
            foreach ($holder in $holders) {
                if ($holder.name -ne 'LogonUI.exe' -or !$holder.systemLogonUI) {
                    $confirmed = $false
                    break
                }
            }
        } catch { $confirmed = $false }
        if ($confirmed) {
            Set-UpdateStage compatibility $name
            if (Test-ProviderCompatibility $InstalledHash $Record) {
                Write-UpdateEvent warning -Stage inuse -Failure $failure -Holders $holders
                return $true
            }
        }
        Write-UpdateEvent error -Failure $failure -Holders $holders -Rollback unneeded
        throw $failure
    }
}

function Test-ProviderQueue([string]$ProviderPath) {
    $key = Get-Item -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager'
    foreach ($value in 'PendingFileRenameOperations','PendingFileRenameOperations2') {
        foreach ($entry in $key.GetValue($value)) {
            $path = $entry.TrimStart('!')
            if ($path.StartsWith('\??\')) { $path = $path.Substring(4) }
            if ($path -eq $ProviderPath -or $path -eq "$ProviderPath.pending") { return $true }
        }
    }
    return $false
}

function Assert-ProviderQueueClear {
    $name = 'UltraDesktopCredentialProvider.dll'
    $path = Join-Path $destination $name
    Set-UpdateStage pending $name
    if ((Test-Path -LiteralPath "$path.pending") -or (Test-ProviderQueue $path)) {
        throw 'A pending logon component or conflicting reboot operation exists. Restart Windows and verify the installation.'
    }
}

function Get-UpdateApproval {
    $key = Get-Item -LiteralPath $serviceKey
    if ($key.GetValue('DeploymentKind') -cne 'Development' -or
        ($null -ne $key.GetValue('DevelopmentDataPath') -and $key.GetValueKind('DevelopmentDataPath') -ne 'String')) {
        throw 'Unexpected development service registration.'
    }
    return [pscustomobject]@{
        FrontendSHA256 = $key.GetValue('FrontendSHA256')
        FrontendPath = $key.GetValue('FrontendPath')
        DevelopmentDataPath = $key.GetValue('DevelopmentDataPath')
        MigrateLegacyUserData = $key.GetValue('MigrateLegacyUserData')
        ProviderBuild = $key.GetValue('ProviderBuild')
    }
}

function Save-UpdateApproval([string]$ProviderHash, [string]$OldHash, [switch]$NewService) {
    $kind = (Get-Item -LiteralPath $serviceKey).GetValue('DeploymentKind')
    if (($NewService -and $null -ne $kind) -or (!$NewService -and $kind -cne 'Development')) {
        throw 'Unexpected development service registration.'
    }
    if ((Get-VerifiedFrontend $Source $frontend) -ne $frontend) { throw 'Frontend changed while updating.' }
    if ($NewService) {
        New-ItemProperty -LiteralPath $serviceKey -Name DeploymentKind -PropertyType String -Value 'Development' | Out-Null
    }
    New-ItemProperty -LiteralPath $serviceKey -Name MigrateLegacyUserData -PropertyType DWord -Value 0 -Force | Out-Null
    New-ItemProperty -LiteralPath $serviceKey -Name DevelopmentDataPath -PropertyType String -Value $DevelopmentDataPath -Force | Out-Null
    New-ItemProperty -LiteralPath $serviceKey -Name FrontendPath -PropertyType String -Value (Join-Path $Source 'UltraDesktop.exe') -Force | Out-Null
    New-ItemProperty -LiteralPath $serviceKey -Name FrontendSHA256 -PropertyType String -Value $frontend -Force | Out-Null
    if ($ProviderContract) {
        $record = $ProviderContract + ':' + $ProviderHash
        if ($OldHash) { $record += ':' + $OldHash }
        New-ItemProperty -LiteralPath $serviceKey -Name ProviderBuild -PropertyType String -Value $record -Force | Out-Null
    } elseif ($null -ne (Get-Item -LiteralPath $serviceKey).GetValue('ProviderBuild')) {
        # An unpinned manual installation cannot enroll a provider as compatible.
        Remove-ItemProperty -LiteralPath $serviceKey -Name ProviderBuild
    }
}

function Restore-UpdateApproval($OldApproval) {
    if ((Get-Item -LiteralPath $serviceKey).GetValue('DeploymentKind') -cne 'Development') {
        throw 'Cannot restore an unrelated service registration.'
    }
    foreach ($name in 'FrontendSHA256','FrontendPath','DevelopmentDataPath','MigrateLegacyUserData','ProviderBuild') {
        if ($null -ne $OldApproval.$name) {
            $type = if ($name -eq 'MigrateLegacyUserData') { 'DWord' } else { 'String' }
            New-ItemProperty -LiteralPath $serviceKey -Name $name -PropertyType $type -Value $OldApproval.$name -Force | Out-Null
        } elseif ($null -ne (Get-Item -LiteralPath $serviceKey).GetValue($name)) {
            Remove-ItemProperty -LiteralPath $serviceKey -Name $name
        }
    }
}

function Register-ProviderReplacement([string]$PendingPath, [string]$ProviderPath) {
    if (!('UltraDesktop.ProviderReplacement' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
namespace UltraDesktop {
    public static class ProviderReplacement {
        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, ExactSpelling = true, SetLastError = true)]
        static extern bool MoveFileExW(string source, string destination, uint flags);
        public static void Schedule(string source, string destination) {
            const uint ReplaceExisting = 1, DelayUntilReboot = 4;
            if (!MoveFileExW(source, destination, ReplaceExisting | DelayUntilReboot))
                throw new System.ComponentModel.Win32Exception(Marshal.GetLastWin32Error());
        }
    }
}
'@
    }
    if (Test-ProviderQueue $ProviderPath) { throw 'A conflicting reboot operation exists.' }
    [UltraDesktop.ProviderReplacement]::Schedule($PendingPath, $ProviderPath)
}

function Invoke-ServiceUpdate {
    # The work directory is on the destination volume with Program Files permissions.
    # No registration, DPAPI identity, access policy or other user data is copied or removed.
    Set-UpdateStage inventory
    Assert-LocalItem $destination
    Assert-ProviderQueueClear
    $approval = Get-UpdateApproval
    $providerName = 'UltraDesktopCredentialProvider.dll'
    $provider = Join-Path $destination $providerName
    $pending = "$provider.pending"
    $approvalTouched = $false
    Set-UpdateStage inventory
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
    if ($approval.ProviderBuild -match '\A[a-f0-9]{64}:([a-f0-9]{64}):[a-f0-9]{64}\z' -and
        $originals[$providerName] -ne $Matches[1]) {
        Set-UpdateStage pending $providerName
        throw 'The scheduled provider replacement did not complete. Verify the installed file.'
    }
    if (!$changes.Count) {
        $stoppedForUpdate = $false
        try {
            $healthy = $false
            if ($phase -eq 'Running') {
                # A previous upgrade may have left the old process alive.
                Set-UpdateStage health 'UltraDesktopService.exe'
                $healthy = Test-UpdatedService
                if (!$healthy) {
                    Set-UpdateStage stop
                    Stop-UpdateService
                    $stoppedForUpdate = $true
                }
            }
            # A previous development installation may still lack the data
            # binding even when all binaries match. Enrol it before startup.
            Set-UpdateStage frontend 'UltraDesktop.exe'
            $approvalTouched = $true
            Save-UpdateApproval $hashes[$providerName] ''
            if (!$healthy) {
                Set-UpdateStage start
                Start-UpdateService
                Set-UpdateStage health 'UltraDesktopService.exe'
                if (!(Test-UpdatedService)) { throw $script:probeFailure }
            }
        } catch {
            Write-UpdateEvent error -Failure $_
            if ($approvalTouched -or $phase -eq 'Stopped') {
                Set-UpdateStage rollback
                try {
                    if ($approvalTouched) { Restore-UpdateApproval $approval }
                    if ($phase -eq 'Stopped' -or $stoppedForUpdate) {
                        if ((Get-ServicePhase) -ne 'Stopped') { Stop-UpdateService }
                        if ($stoppedForUpdate) { Start-UpdateService }
                    }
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

    $defer = Get-ProviderDisposition $originals[$providerName] $hashes[$providerName] $approval.ProviderBuild
    $pendingCreated = $false
    $oldHash = ''
    $restart = !($defer -and $changes.Count -eq 1 -and $phase -eq 'Running')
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
            if ($defer -and $file -eq $providerName) { continue }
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
        if ($defer) {
            Set-UpdateStage stageProvider $providerName
            # Create a new file under Program Files, inheriting the protected
            # directory ACL. Never overwrite or follow a pre-existing staging file.
            $stream = [IO.File]::Open($pending, 'CreateNew', 'Write', 'None')
            $pendingCreated = $true
            try {
                $sourceStream = [IO.File]::OpenRead((Join-Path $Source $providerName))
                try { $sourceStream.CopyTo($stream) } finally { $sourceStream.Dispose() }
                $stream.Flush($true)
            } finally { $stream.Dispose() }
            if ((Get-FileDigest $pending) -ne $hashes[$providerName]) { throw 'Staged provider hash mismatch.' }
            $oldHash = $originals[$providerName]
        }
        $restore = $true
        if ($createPlatforms) {
            $script:updateFile = 'platforms'
            $null = New-Item -Path $platforms -ItemType Directory
            $createdPlatforms = $true
        }
        if ($restart -and $phase -eq 'Running') {
            Set-UpdateStage stop
            Stop-UpdateService
        }
        Set-UpdateStage replace
        foreach ($file in $changes) {
            if ($defer -and $file -eq $providerName) { continue }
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
                    if ($file -eq $providerName -or $attempt -ge 12) { throw }
                    Start-Sleep -Milliseconds 200
                }
            }
        }
        Set-UpdateStage verify
        foreach ($file in $files) {
            $script:updateFile = $file
            $expected = $hashes[$file]
            if ($defer -and $file -eq $providerName) { $expected = $oldHash }
            if ((Get-FileDigest (Join-Path $destination $file)) -ne $expected) {
                throw "Installed file verification failed: $file"
            }
        }
        Set-UpdateStage frontend 'UltraDesktop.exe'
        $approvalTouched = $true
        Save-UpdateApproval $hashes[$providerName] $oldHash
        if ($restart) {
            Set-UpdateStage start
            Start-UpdateService
        }
        Set-UpdateStage health 'UltraDesktopService.exe'
        if (!(Test-UpdatedService)) { throw $script:probeFailure }
        if ($defer) {
            Set-UpdateStage scheduleProvider $providerName
            if ((Get-FileDigest $pending) -ne $hashes[$providerName] -or (Get-FileDigest $provider) -ne $oldHash) {
                throw 'The staged or installed provider changed during update.'
            }
            # Commit point. Nothing that can trigger rollback may follow a successful registration.
            Register-ProviderReplacement $pending $provider
            $script:rebootRequired = $true
        }
        $restore = $false
    } catch {
        $failure = $_
        if ($restore -or $pendingCreated) {
            Write-UpdateEvent error -Failure $failure
            Set-UpdateStage rollback
            try {
                $cleanupFailure = $null
                if ($approvalTouched) {
                    try { Restore-UpdateApproval $approval } catch { $cleanupFailure = $_ }
                }
                if ($pendingCreated) {
                    try { [IO.File]::Delete($pending) } catch { $cleanupFailure = $_ }
                }
                if ($restore -and $restart -and (Get-ServicePhase) -ne 'Stopped') { Stop-UpdateService }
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
                            if ($file -eq $providerName -or $attempt -ge 12) { throw }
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
                if ($restore -and $restart -and $phase -eq 'Running') { Start-UpdateService }
                if ($cleanupFailure) { throw $cleanupFailure }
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
    # The old Data\service tree may be the only recoverable copy of a
    # development identity. Neither undeploy nor rollback removes it.
    foreach ($directory in @((Join-Path $destination 'tls'), (Join-Path $destination 'platforms'))) {
        if (Test-Path -LiteralPath $directory) {
            Assert-LocalItem $directory
            [IO.Directory]::Delete($directory, $false)
        }
    }
    if ([IO.Directory]::Exists($destination) -and ![IO.Directory]::Exists("$destination\Data")) {
        [IO.Directory]::Delete($destination, $false)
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

function Get-DevelopmentAction([string]$Requested, [bool]$Registered, [string]$Owner,
                               [string]$Image, [string]$ExpectedImage, [string]$Account, [int]$Type) {
    if ($Requested -notin 'Deploy','Undeploy') { throw 'Unsupported development operation.' }
    if (!$Registered) {
        if ($Requested -eq 'Undeploy') { throw 'No development service is installed.' }
        return 'Install'
    }
    if ($Owner -cne 'Development' -or $Image -ne $ExpectedImage -or $Account -ne 'LocalSystem' -or $Type -ne 16) {
        throw 'An installed, legacy or unknown service already exists. Development deployment cannot replace or remove it.'
    }
    if ($Requested -eq 'Undeploy') { return 'Uninstall' }
    return 'Update'
}

function Get-DevelopmentItem([string]$Path, [switch]$File) {
    try { $attributes = [IO.File]::GetAttributes($Path) }
    catch [IO.FileNotFoundException], [IO.DirectoryNotFoundException] { return $false }
    if (($attributes -band [IO.FileAttributes]::ReparsePoint) -or
        [bool]($attributes -band [IO.FileAttributes]::Directory) -eq $File.IsPresent) {
        throw "Unexpected link or item type at $Path"
    }
    if ($File -and (Get-Item -LiteralPath $Path -Force).LinkType) { throw "Unexpected file link at $Path" }
    return $true
}

function Get-DevelopmentParents([string]$Path) {
    $parents = @()
    for ($part = [IO.DirectoryInfo]::new($Path).Parent; $part; $part = $part.Parent) {
        $parents = @($part.FullName) + $parents
    }
    return $parents
}

function Assert-DevelopmentDataPath([string]$ScriptDirectory, [string]$Build, [string]$Profile, [string]$Binaries) {
    # Re-derive the path after elevation. -B can be anywhere and must not
    # control which access-code record the service will open as the user.
    if ($ScriptDirectory -notmatch '^[a-z]:\\.*\\src\\unattended\\windows$' -or $Build -notin 'Debug','Release') {
        throw 'Use build.ps1 -deploy from a local source tree.'
    }
    $root = [IO.DirectoryInfo]::new($ScriptDirectory).Parent.Parent.Parent.FullName
    $suffix = "$($Build.ToLowerInvariant())\windows"
    if ($Profile -ne "$root\data\$suffix" -or $Binaries -notmatch '^[a-z]:\\' -or
        [IO.Path]::GetFullPath($Profile) -ne $Profile -or [IO.Path]::GetFullPath($Binaries) -ne $Binaries -or
        !$Binaries.EndsWith("\bin\$suffix", [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Unexpected development profile or frontend configuration.'
    }
    foreach ($folder in $Profile,$Binaries) {
        foreach ($path in @((Get-DevelopmentParents $folder)) + $folder) {
            if ($path -match '^[a-z]:\\$') { Assert-DevelopmentVolume $path }
            if (!(Get-DevelopmentItem $path)) {
                if ($folder -eq $Binaries -or $path.Length -le $root.Length) { throw "Missing directory: $path" }
                break
            }
        }
    }
}

# Development deployment is independent of the native installer. Check the volume and
# create protected directories atomically, refusing an intervening claimant.
function Initialize-DevelopmentDirectoryApi {
    if ('UltraDesktop.DevelopmentDirectory' -as [type]) { return }
    Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;
using Microsoft.Win32.SafeHandles;

namespace UltraDesktop {
    public static class DevelopmentDirectory {
        [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
        static extern SafeFileHandle CreateFile(string name, uint access, uint share, IntPtr sa,
                                                uint disposition, uint flags, IntPtr template);
        [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
        static extern uint GetFinalPathNameByHandle(SafeFileHandle handle, StringBuilder name, uint capacity, uint flags);

        public static string VolumePath(string path) {
            using (var h = CreateFile(path, 0x80, 7, IntPtr.Zero, 3, 0x02200000, IntPtr.Zero)) {
                if (h.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error());
                var buffer = new StringBuilder(512);
                uint n = GetFinalPathNameByHandle(h, buffer, (uint)buffer.Capacity, 1);
                if (n == 0) throw new Win32Exception(Marshal.GetLastWin32Error());
                if (n >= buffer.Capacity) throw new Win32Exception(206);
                return buffer.ToString();
            }
        }

        [StructLayout(LayoutKind.Sequential)]
        struct Attributes { public int Length; public IntPtr Security; public int Inherit; }
        [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
        static extern bool CreateDirectory(string name, ref Attributes attributes);

        public static void Create(string path, byte[] descriptor) {
            var buffer = GCHandle.Alloc(descriptor, GCHandleType.Pinned);
            try {
                var sa = new Attributes { Length = Marshal.SizeOf(typeof(Attributes)), Security = buffer.AddrOfPinnedObject() };
                if (!CreateDirectory(path, ref sa)) throw new Win32Exception(Marshal.GetLastWin32Error());
            } finally { buffer.Free(); }
        }
    }
}
'@
}

function Assert-DevelopmentVolume([string]$Path) {
    Initialize-DevelopmentDirectoryApi
    $drive = [IO.DriveInfo]::new($Path)
    if ($drive.DriveType -ne 'Fixed' -or $drive.DriveFormat -notin 'NTFS','ReFS' -or
        [UltraDesktop.DevelopmentDirectory]::VolumePath($Path) -notmatch
            '\A\\\\\?\\Volume\{[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12}\}\\\z') {
        throw "Expected the root of a local volume at $Path"
    }
}

function Assert-DevelopmentAcl([string]$Path, [switch]$Ancestor, [switch]$CommonData) {
    $acl = Get-Acl -LiteralPath $Path -ErrorAction Stop
    $trusted = @('S-1-5-18','S-1-5-32-544','S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464')
    $descriptor = [Security.AccessControl.RawSecurityDescriptor]::new($acl.GetSecurityDescriptorBinaryForm(),0)
    if (!$descriptor.Owner -or $descriptor.Owner.Value -notin $trusted -or
        !$descriptor.DiscretionaryAcl -or !$descriptor.DiscretionaryAcl.Count) {
        throw "Untrusted development service owner or ACL at $Path"
    }
    # Ancestors may allow creating siblings, never replacing a protected child.
    $forbidden = if ($Ancestor) { 0x500D0150 } else { 0x500D0156 }
    if ($Ancestor -and $Path -match '^[a-z]:\\$') {
        Assert-DevelopmentVolume $Path
        $forbidden = 0x500C0040
    } elseif ($Ancestor -and $CommonData) {
        # The shared ProgramData folder can grant Write. Still reject DELETE,
        # DELETE_CHILD and changes to the owner or DACL.
        $forbidden = 0x500D0040
    }
    foreach ($ace in $descriptor.DiscretionaryAcl) {
        $inheritOnly = $ace.AceFlags.HasFlag([Security.AccessControl.AceFlags]::InheritOnly)
        if (($Ancestor -and $inheritOnly) -or $ace.AceType -eq 'AccessDenied') { continue }
        if ($ace.AceType -ne 'AccessAllowed') { throw "Unexpected development service ACL at $Path" }
        if ($ace.SecurityIdentifier.Value -in $trusted -or
            ($inheritOnly -and $ace.SecurityIdentifier.Value -eq 'S-1-3-0')) { continue }
        if ($ace.AccessMask -band $forbidden) { throw "Unsafe development service ACL at $Path" }
    }
}

# Match ServiceIdentity::pinItem for current and legacy machine data. Never
# apply this rule to service binaries, their ancestors or the registry.
function Assert-DevelopmentDataOwner([string]$Path) {
    $owner = (Get-Acl -LiteralPath $Path -ErrorAction Stop).GetOwner([Security.Principal.SecurityIdentifier])
    if (!$owner -or $owner.Value -notin 'S-1-5-18','S-1-5-32-544') {
        throw "Untrusted development service data owner at $Path"
    }
}

function Assert-DevelopmentStore([string]$Path) {
    Assert-DevelopmentDataOwner $Path
    foreach ($file in [IO.Directory]::EnumerateFileSystemEntries($Path)) {
        if ($file -ne "$Path\identity.bin" -or !(Get-DevelopmentItem $file -File)) {
            throw "Unexpected item in development service store at $Path"
        }
        Assert-DevelopmentDataOwner $file
    }
}

function Get-DevelopmentInstallDirectory {
    return Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'UltraDesktop Development'
}

function Assert-DevelopmentLegacyStore([string]$Directory, [switch]$RetainedOnly, [switch]$Uninstall) {
    if ($Directory -ne (Get-DevelopmentInstallDirectory)) { throw 'Unexpected development service directory.' }
    foreach ($dir in Get-DevelopmentParents $Directory) {
        if (!(Get-DevelopmentItem $dir)) { throw "Missing service ancestor at $dir" }
        Assert-DevelopmentAcl $dir -Ancestor
    }
    if (!(Get-DevelopmentItem $Directory)) { throw "Missing development installation at $Directory" }
    $data = "$Directory\Data"
    $legacy = "$data\service"
    Assert-DevelopmentAcl $Directory
    if ($Uninstall) { return }  # Only binaries are removed. Identity data is retained.
    if ($RetainedOnly -and (@([IO.Directory]::EnumerateFileSystemEntries($Directory)) -ne $data)) {
        throw "Unexpected files in retained development installation: $Directory"
    }
    if (!(Get-DevelopmentItem $data)) {
        if ($RetainedOnly) { throw "Not a retained development installation: $Directory" }
        return
    }
    Assert-DevelopmentDataOwner $data
    if ((@([IO.Directory]::EnumerateFileSystemEntries($data)) -ne $legacy) -or !(Get-DevelopmentItem $legacy)) {
        throw "Unexpected development data at $data"
    }
    Assert-DevelopmentStore $legacy
}

function New-DevelopmentStoreDirectory([string]$Path) {
    Initialize-DevelopmentDirectoryApi
    $acl = [Security.AccessControl.DirectorySecurity]::new()
    $acl.SetSecurityDescriptorSddlForm('O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)')
    [UltraDesktop.DevelopmentDirectory]::Create($Path,$acl.GetSecurityDescriptorBinaryForm())
}

function Initialize-DevelopmentStore([string]$ProgramData) {
    if ($ProgramData -notmatch '^[a-z]:\\[^\\]' -or [IO.Path]::GetFullPath($ProgramData) -ne $ProgramData) {
        throw 'Expected a local ProgramData directory.'
    }
    $store = "$ProgramData\UltraDesktop-Development-Service"
    foreach ($dir in Get-DevelopmentParents $store) {
        if (!(Get-DevelopmentItem $dir)) { throw "Missing ProgramData ancestor at $dir" }
        Assert-DevelopmentAcl $dir -Ancestor -CommonData:($dir -eq $ProgramData)
    }
    $create = !(Get-DevelopmentItem $store)
    if ($create) { New-DevelopmentStoreDirectory $store }
    if (!(Get-DevelopmentItem $store)) { throw "Missing development store at $store" }
    Assert-DevelopmentStore $store
    if ($create) { return $store }
}

function Undo-DevelopmentStore([string]$Created) {
    # Never erase an existing or migrated identity, even after failed startup.
    if (!$Created -or !(Get-DevelopmentItem $Created)) { return }
    Assert-DevelopmentStore $Created
    if (![IO.File]::Exists("$Created\identity.bin")) { [IO.Directory]::Delete($Created, $false) }
}

if (!$Source) {
    # The helper is also copied alongside the development binaries.
    if ($PSScriptRoot -match '\\bin\\(debug|release)\\windows$') {
        if ($PSBoundParameters.ContainsKey('Configuration')) {
            $Source = Join-Path $PSScriptRoot "..\..\$($Configuration.ToLowerInvariant())\windows"
        } else {
            $Source = $PSScriptRoot
            if ($Matches[1] -eq 'debug') { $Configuration = 'Debug' }
        }
    } else {
        $Source = Join-Path $PSScriptRoot "..\..\..\bin\$($Configuration.ToLowerInvariant())\windows"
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
    $bindingKey = 'HKLM:\SOFTWARE\UltraDesktop\Development'
    $serviceKey = "HKLM:\SYSTEM\CurrentControlSet\Services\$serviceName"
    $destination = Get-DevelopmentInstallDirectory
    $providerFile = Join-Path $destination 'UltraDesktopCredentialProvider.dll'
    $executable = '"' + (Join-Path $destination 'UltraDesktopService.exe') + '"'
    $files = Get-PackageFiles $Configuration

    if ($ProviderContract -and (!$ExpectedDigest -or !$ExpectedFrontendDigest)) {
        throw 'A provider contract requires both approved package and frontend hashes.'
    }
    if ($Action -ne 'Undeploy') {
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

    $registered = Test-Path -LiteralPath $serviceKey
    if ($registered) {
        $registration = Get-Item -LiteralPath $serviceKey
        $operation = Get-DevelopmentAction $Action $true $registration.GetValue('DeploymentKind') `
            $registration.GetValue('ImagePath') $executable $registration.GetValue('ObjectName') $registration.GetValue('Type')
    } else {
        $operation = Get-DevelopmentAction $Action $false '' '' $executable '' 0
    }
    if ($operation -in 'Update','Install') {
        Assert-DevelopmentDataPath $PSScriptRoot $Configuration $DevelopmentDataPath $Source
        $programData = [Environment]::GetFolderPath([Environment+SpecialFolder]::CommonApplicationData)
        $createdStore = $null
        Set-UpdateStage version $files[0]
        $packageInfo = [Diagnostics.FileVersionInfo]::GetVersionInfo((Join-Path $Source $files[0]))
        $ExpectedVersion = Get-ServiceTechnicalVersion $packageInfo $ExpectedVersion
    }

    if ($operation -eq 'Update') {
        Set-UpdateStage registration
        $service = Get-ItemProperty -LiteralPath $serviceKey
        if ($service.DeploymentKind -cne 'Development' -or $service.ImagePath -ne $executable -or
            $service.ObjectName -ne 'LocalSystem' -or $service.Type -ne 16) {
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
            $installedInfo = [Diagnostics.FileVersionInfo]::GetVersionInfo((Join-Path $destination $files[0]))
            Assert-ServiceUpgrade $installedInfo $ExpectedVersion
            # Do not change service startup policy until the package has been verified.
            Set-UpdateStage package
            $null = Get-VerifiedDigests $Source
            Assert-DevelopmentLegacyStore $destination
            $createdStore = Initialize-DevelopmentStore $programData
            if ($service.Start -ne 2) {
                Assert-ProviderQueueClear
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
            if (!$script:rollbackFailed) { Undo-DevelopmentStore $createdStore }
            throw
        } finally { $lock.Dispose() }
        if ($script:rebootRequired) {
            Write-UpdateEvent success -Stage rebootRequired -Component 'UltraDesktopCredentialProvider.dll'
            exit 3010
        }
        Write-UpdateEvent success -Stage complete -Component ''
        return
    }

    if ($operation -eq 'Install') {
        Assert-ProviderQueueClear
        Set-UpdateStage registration
        foreach ($path in @($serviceKey, $providerKey, $classKey)) {
            if (Test-Path -LiteralPath $path) { throw "Already present, refusing to overwrite $path" }
        }
        $retained = Get-DevelopmentItem $destination
        if ($retained) { Assert-DevelopmentLegacyStore $destination -RetainedOnly }
        if (Test-Path -LiteralPath $bindingKey) {
            $existing = Get-Item -LiteralPath $bindingKey
            if ($null -ne $existing.GetValue('Binding1') -or $null -ne $existing.GetValue('Access2')) {
                throw 'An old binding exists. Refusing to reactivate it.'
            }
        }
        $createdService = $false
        $createdRegistration = $false
        Set-UpdateStage install
        if (!$retained) { New-Item -Path $destination -ItemType Directory | Out-Null }
        try {
            $createdStore = Initialize-DevelopmentStore $programData
            Copy-NewPackage
            Set-UpdateStage install $files[0]
            New-Service -Name $serviceName -BinaryPathName $executable -StartupType Automatic -DisplayName 'UltraDesktop unattended access' | Out-Null
            $createdService = $true
            Set-UpdateStage frontend 'UltraDesktop.exe'
            Save-UpdateApproval (Get-FileDigest $providerFile) '' -NewService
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
                Undo-DevelopmentStore $createdStore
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
    if (Get-DevelopmentItem $destination) {
        Assert-DevelopmentLegacyStore $destination -Uninstall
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
    Assert-ProviderQueueClear
    if ([IO.File]::Exists($providerFile)) {
        $probe = [IO.File]::Open($providerFile, 'Open', 'ReadWrite', 'None')
        $probe.Dispose()
    }
    Set-UpdateStage registration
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
    if ($script:rollbackFailed) {
        [Console]::Error.WriteLine($_.Exception.Message)
        exit 23
    }
    if ($null -eq $Diagnostics) { throw }
    Write-UpdateEvent error -Failure $_
    # The launcher reports exceptions that occur before this script starts.
    exit 1
}
