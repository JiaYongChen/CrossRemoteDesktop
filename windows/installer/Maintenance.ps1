# Extracted from the MSI Binary table into a new, system-owned directory.
[CmdletBinding()]
param(
    [ValidateSet('Prepare','Apply','StopNew','Rollback','Commit')][string]$Action,
    [ValidateSet('Install','Uninstall')][string]$Operation,
    [string]$Transaction, [string]$InstallDir, [string]$UserSid, [switch]$Erase,
    [string]$ExpectedVersion, [string]$FullVersion, [string]$ReleaseVersion,
    [string]$FrontendHash, [string]$ProviderHash, [string]$PackageDigest, [string]$ProviderContract
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

function Confirm-LocalPath([string]$Path) {
    if ($Path -notmatch '^[a-z]:\\[^\\]' -or $Path.Substring(2) -match '[:;|"*?<>/\x00-\x1F]' -or
        $Path -match '\\(\.{1,2}|[^\\]*[. ])(\\|$)' -or $Path.Length -gt 200 -or
        $Path -match '\\(con|conin\$|conout\$|prn|aux|nul|com[1-9\u00b9\u00b2\u00b3]|lpt[1-9\u00b9\u00b2\u00b3]) *(\.|\\|$)' -or
        [IO.Path]::GetFullPath($Path) -ne $Path) { throw 'Invalid installation directory.' }
    $drive = [IO.DriveInfo]::new($Path.Substring(0,3))
    if ($drive.DriveType -ne 'Fixed' -or $drive.DriveFormat -notin 'NTFS','ReFS') { throw 'Select a local fixed drive with ACLs.' }
    $programs = [Environment]::GetFolderPath('ProgramFiles')
    foreach ($system in @([Environment]::GetFolderPath('Windows'), [Environment]::GetFolderPath('CommonApplicationData'),
                           "$programs\UltraDesktop Unattended", "$programs\UltraDesktop Development",
                           "$env:SystemDrive\Users",
                           [Environment]::GetFolderPath('UserProfile'), [IO.Path]::GetTempPath())) {
        if (!$system) { continue }
        if (($Path + '\').StartsWith($system.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) {
            throw 'Protected or temporary system path.'
        }
    }
    foreach ($protected in @([Environment]::GetFolderPath('ProgramFiles'),[Environment]::GetFolderPath('ProgramFilesX86'))) {
        if ($Path -eq $protected) { throw 'A dedicated subdirectory is required.' }
    }
}

function Assert-InstallAcl($Acl, [string]$Directory, [switch]$Ancestor, [switch]$Private) {
    $sid = [Security.Principal.SecurityIdentifier]
    $trusted = @('S-1-5-18','S-1-5-32-544','S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464')
    if ($Acl.GetOwner($sid).Value -notin $trusted) { throw "Untrusted directory owner: $Directory" }
    $descriptor = [Security.AccessControl.RawSecurityDescriptor]::new($Acl.GetSecurityDescriptorBinaryForm(),0)
    if ($null -eq $descriptor.DiscretionaryAcl) { throw "Missing access controls: $Directory" }
    # Reject modification of the directory, including a change into a junction.
    # A drive root may grant creation, but cannot grant removal of protected children.
    $forbidden = 0x500D0150
    if (!$Ancestor) { $forbidden = $forbidden -bor 0x6 }
    foreach ($ace in $Acl.GetAccessRules($true,$true,$sid)) {
        if ($ace.AccessControlType -ne 'Allow' -or $ace.IdentityReference.Value -in $trusted) { continue }
        if (($Ancestor -or $ace.IdentityReference.Value -eq 'S-1-3-0') -and
            ($ace.PropagationFlags -band [Security.AccessControl.PropagationFlags]::InheritOnly)) { continue }
        if ($Private -or ($ace.FileSystemRights.value__ -band $forbidden)) { throw "Unsafe permissions on $Directory" }
    }
}

function Assert-ProtectedDirectory([string]$Directory, [switch]$Ancestor, [switch]$Private) {
    $item = Get-Item -LiteralPath $Directory -Force
    if (!$item.PSIsContainer -or $item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw "Invalid installation path component: $Directory"
    }
    Assert-InstallAcl (Get-Acl -LiteralPath $Directory) $Directory -Ancestor:$Ancestor -Private:$Private
}

function New-PrivateFolder([string]$Path, [string]$Readers) {
    if (Test-Path -LiteralPath $Path) { Assert-ProtectedDirectory $Path -Private:(!$Readers); return }
    $acl = [Security.AccessControl.DirectorySecurity]::new()
    $acl.SetSecurityDescriptorSddlForm("O:SYG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)$Readers")
    [void][IO.Directory]::CreateDirectory($Path,$acl)
    Assert-ProtectedDirectory $Path -Private:(!$Readers)
}

function Initialize-InstallRoot([string]$Path, [bool]$Remove) {
    Confirm-LocalPath $Path
    $chain = @()
    for ($part = [IO.DirectoryInfo]::new($Path); $part; $part = $part.Parent) { $chain = @($part.FullName) + $chain }
    $read = '(A;OICI;GRGX;;;BU)'
    foreach ($folder in $chain) {
        if ($folder -eq $Path) { break }
        if (Test-Path -LiteralPath $folder) { Assert-ProtectedDirectory $folder -Ancestor }
        elseif (!$Remove) { New-PrivateFolder $folder $read }
        else { throw 'Missing parent directory.' }
    }
    if (Test-Path -LiteralPath $Path) {
        Assert-ProtectedDirectory $Path
        $registration = Get-ItemProperty -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Services\UltraDesktopService' -ErrorAction SilentlyContinue
        $owned = $registration -and ($registration.PSObject.Properties.Name -contains 'DeploymentKind') -and
            $registration.DeploymentKind -eq 'Installed' -and $registration.FrontendPath -eq "$Path\UltraDesktop.exe"
        foreach ($file in [IO.Directory]::EnumerateFileSystemEntries($Path)) {
            if ([IO.File]::GetAttributes($file) -band [IO.FileAttributes]::ReparsePoint) { throw 'Linked installation item.' }
            if (!$owned -and [IO.Path]::GetFileName($file) -ne 'Data') { throw 'Use a dedicated, empty directory.' }
            if ([IO.File]::Exists($file)) { Assert-InstallAcl (Get-Acl -LiteralPath $file) $file }
        }
    } elseif (!$Remove) { New-PrivateFolder $Path $read }
    else { throw 'Missing installation.' }
    foreach ($child in 'platforms','styles','imageformats','iconengines','translations','tls','Data') {
        $dir = Join-Path $Path $child
        if (!(Test-Path -LiteralPath $dir)) { continue }
        Assert-ProtectedDirectory $dir
        if ($child -eq 'Data') { continue }
        foreach ($file in [IO.Directory]::EnumerateFileSystemEntries($dir)) {
            if ([IO.File]::GetAttributes($file) -band [IO.FileAttributes]::ReparsePoint) { throw 'Linked application component.' }
            Assert-InstallAcl (Get-Acl -LiteralPath $file) $file
        }
    }
    $users = "$Path\Data\users"
    $store = "$Path\Data\service"
    if (Test-Path -LiteralPath $users) { Assert-ProtectedDirectory $users -Ancestor }
    if (Test-Path -LiteralPath $store) {
        Assert-ProtectedDirectory $store -Private
        $identity = "$store\identity.bin"
        if (Test-Path -LiteralPath $identity) {
            if ([IO.File]::GetAttributes($identity) -band [IO.FileAttributes]::ReparsePoint) { throw 'Linked device identity.' }
            Assert-InstallAcl (Get-Acl -LiteralPath $identity) $identity -Private
        }
    }
    if (!$Remove) {
        New-PrivateFolder "$Path\Data" $read
        # Users can create their own SID folder, but cannot write to the code tree.
        if (!(Test-Path -LiteralPath $users)) {
            $acl = [Security.AccessControl.DirectorySecurity]::new()
            $acl.SetSecurityDescriptorSddlForm('O:SYG:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;;0x1200ad;;;BU)')
            [void][IO.Directory]::CreateDirectory($users,$acl)
            Assert-ProtectedDirectory $users -Ancestor
        }
        New-PrivateFolder $store ''
    }
}

function Initialize-ProfileCleanup {
    if ('UltraDesktop.ProfileItem' -as [type]) { return }
    # The installation tree is administrator-owned, but a user's own profile is
    # writable. Hold each parent without write/delete sharing and delete by the
    # already validated handle. A link, busy item or ambiguous object is retained.
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace UltraDesktop {
    public static class ProfileItem {
        [StructLayout(LayoutKind.Sequential)]
        private struct Info {
            public uint Attributes;
            public System.Runtime.InteropServices.ComTypes.FILETIME Creation, Access, Write;
            public uint Volume, SizeHigh, SizeLow, Links, IndexHigh, IndexLow;
        }

        [DllImport("kernel32.dll", EntryPoint="CreateFileW", CharSet=CharSet.Unicode, ExactSpelling=true)]
        private static extern SafeFileHandle Open(string path, uint access, uint share,
            IntPtr security, uint disposition, uint flags, IntPtr template);

        [DllImport("kernel32.dll")]
        private static extern bool GetFileInformationByHandle(SafeFileHandle file, out Info info);

        [DllImport("kernel32.dll")]
        private static extern bool SetFileInformationByHandle(SafeFileHandle file, int kind, ref int value, uint size);

        public static SafeFileHandle Pin(string path, bool directory) {
            // DELETE + FILE_READ_ATTRIBUTES, SHARE_READ, OPEN_EXISTING,
            // FILE_FLAG_OPEN_REPARSE_POINT + FILE_FLAG_BACKUP_SEMANTICS.
            var handle = Open(path, 0x10080, 1, IntPtr.Zero, 3, 0x02200000, IntPtr.Zero);
            Info details;
            if (handle.IsInvalid || !GetFileInformationByHandle(handle, out details)
                || (details.Attributes & 0x410) != (directory ? 0x10 : 0)
                || (!directory && details.Links != 1)) {
                handle.Dispose();
                return null;
            }
            return handle;
        }

        public static void Delete(SafeFileHandle handle) {
            int remove = 1;
            // FileDispositionInfo cannot remove a nonempty directory.
            if (!SetFileInformationByHandle(handle, 4, ref remove, sizeof(int)))
                throw new System.IO.IOException("Profile item cannot be removed.");
        }
    }
}
'@
}

function Remove-ProfileItems([string]$Directory, [string]$Sid, [switch]$Logs) {
    $folder = [UltraDesktop.ProfileItem]::Pin($Directory, $true)
    if (!$folder) { return }
    try {
        if ((Get-Acl -LiteralPath $Directory).GetOwner([Security.Principal.SecurityIdentifier]).Value -ne $Sid) { return }
        foreach ($file in [IO.Directory]::EnumerateFiles($Directory)) {
            $name = [IO.Path]::GetFileName($file)
            if ($Logs) {
                if ($name -notin 'service-update.log','service-update.log.1','UltraDesktop.log') { continue }
            } elseif ($name -notmatch '\A(config\.json|access-code\.bin|identity\.bin|user-migration\.done|[a-f0-9]{64}\.pin|config\.before-import-[0-9]{8}-[0-9]{6}-[a-f0-9]{10}\.json)\z') {
                continue
            }
            $item = [UltraDesktop.ProfileItem]::Pin($file, $false)
            if (!$item) { continue }
            try { [UltraDesktop.ProfileItem]::Delete($item) }
            finally { $item.Dispose() }
        }
        if (!$Logs) { Remove-ProfileItems (Join-Path $Directory logs) $Sid -Logs }
        if (![IO.Directory]::GetFileSystemEntries($Directory).Length) { [UltraDesktop.ProfileItem]::Delete($folder) }
    } finally { $folder.Dispose() }
}

function Test-UserSid([string]$Sid) {
    if ($Sid -cnotmatch '\AS-1-(5-21|12-1)(-[0-9]{1,10}){4}\z') { return $false }
    try { return [Security.Principal.SecurityIdentifier]::new($Sid).Value -ceq $Sid }
    catch { return $false }
}

function Clear-UserProfile([string]$Root, [string]$Sid) {
    if (!(Test-UserSid $Sid)) { throw 'Invalid user profile identifier.' }
    Assert-ProtectedDirectory $Root
    if (!(Test-Path -LiteralPath "$Root\Data")) { return }
    Assert-ProtectedDirectory "$Root\Data"
    $users = "$Root\Data\users"
    if (Test-Path -LiteralPath $users) {
        Assert-ProtectedDirectory $users -Ancestor
        Initialize-ProfileCleanup
        Remove-ProfileItems "$users\$Sid" $Sid
    }
    # Never erase the service identity, another user's profile or unknown content.
    foreach ($dir in @("$Root\Data\service",$users,"$Root\Data",$Root)) {
        if ([IO.Directory]::Exists($dir) -and !([IO.File]::GetAttributes($dir) -band [IO.FileAttributes]::ReparsePoint) -and
            ![IO.Directory]::GetFileSystemEntries($dir).Length) { [IO.Directory]::Delete($dir,$false) }
    }
}

function Complete-Uninstall([string]$Root, [string]$Sid, [bool]$Purge) {
    if (!(Test-UserSid $Sid)) { return }
    $key = "Registry::HKEY_USERS\$Sid\Software\Microsoft\Windows\CurrentVersion\Run"
    if (Test-Path -LiteralPath $key) {
        $value = (Get-Item -LiteralPath $key).GetValue('CrossRemoteDesktop')
        if ($value -and $value.Trim('"') -eq "$Root\UltraDesktop.exe") {
            Remove-ItemProperty -LiteralPath $key -Name CrossRemoteDesktop
        }
    }
    if ($Purge) { Clear-UserProfile $Root $Sid }
}

if (![Environment]::Is64BitProcess -or ![Security.Principal.WindowsIdentity]::GetCurrent().IsSystem) {
    throw 'MSI deferred execution required.'
}
if ($Action -eq 'Prepare') { Initialize-InstallRoot $InstallDir ($Operation -eq 'Uninstall') }
$parameters = @{} + $PSBoundParameters
$parameters.Remove('Erase')
$parameters.Remove('UserSid')
$global:LASTEXITCODE = 0
& (Join-Path $PSScriptRoot 'ServiceLifecycle.ps1') @parameters
$result = $LASTEXITCODE
if ($Action -eq 'Commit' -and $Operation -eq 'Uninstall' -and $result -in 0,3010) {
    # The service is already removed and the authorization revoked. An open
    # user file must not roll back the MSI into a half-registered installation.
    try { Complete-Uninstall $InstallDir $UserSid $Erase.IsPresent }
    catch { Write-Warning 'Some user files could not be safely removed.' }
}
exit $result
