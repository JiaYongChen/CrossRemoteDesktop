#Requires -Version 5.1
# Called only by the MSI custom action from an ACL-protected, embedded bundle.
# MSI owns files, this helper owns registration. It never runs the legacy updater.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidateSet('Prepare','Apply','StopNew','Rollback','Commit')][string]$Action,
    [Parameter(Mandatory)][ValidateSet('Install','Uninstall')][string]$Operation,
    [Parameter(Mandatory)][string]$InstallDir,
    [Parameter(Mandatory)][ValidatePattern('\A[a-fA-F0-9]{32}\z')][string]$Transaction,
    [Parameter(Mandatory)][ValidatePattern('\A\d+\.\d+\.\d+\z')][string]$ExpectedVersion,
    [Parameter(Mandatory)][ValidatePattern('\A\d+\.\d+\.\d+\.\d+\z')][string]$FullVersion,
    [Parameter(Mandatory)][ValidatePattern('\A\d+\.\d+\.\d+\z')][string]$ReleaseVersion,
    [Parameter(Mandatory)][ValidatePattern('\A[a-fA-F0-9]{64}\z')][string]$FrontendHash,
    [Parameter(Mandatory)][ValidatePattern('\A[a-fA-F0-9]{64}\z')][string]$PackageDigest,
    [Parameter(Mandatory)][ValidatePattern('\A[a-fA-F0-9]{64}\z')][string]$ProviderContract,
    [Parameter(Mandatory)][ValidatePattern('\A[a-fA-F0-9]{64}\z')][string]$ProviderHash
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# Pure ownership and version decision. No administrator-supplied path may
# cause us to take over an unrelated SCM service or credential provider.
function Get-LifecyclePlan($Before, [string]$Operation, [string]$Root, [string]$LegacyRoot,
                           [string]$FullVersion, [string]$ReleaseVersion) {
    if ($Before.UnsupportedBinding) { throw 'Unsupported legacy binding.' }
    if (!$Before.Exists) {
        if ($Before.ClassPath -or $Before.Provider -or $Before.HasGrant) {
            throw 'Unowned provider registration or orphaned authorization.'
        }
        if ($Operation -eq 'Uninstall') { return 'Absent' }
        return 'New'
    }
    if ($Before.Account -ne 'LocalSystem' -or $Before.Type -ne 16 -or $Before.Start -notin 2,3,4 -or
        $Before.Phase -notin 'Running','Stopped') { throw 'Unexpected service identity or state.' }
    $legacy = $null -eq $Before.Values.DeploymentKind
    if ($legacy) {
        if ($Operation -ne 'Install' -or $Root -eq $LegacyRoot) { throw 'Cannot uninstall or overwrite a legacy installation.' }
        $base = $LegacyRoot
    } elseif ($Before.Values.DeploymentKind -ceq 'Installed') {
        $base = $Root
        if ($Before.Values.FrontendPath -ne "$Root\UltraDesktop.exe") {
            throw 'The registered frontend belongs to a different installation directory.'
        }
        if (!$Before.Values.FullVersion -or !$Before.Values.ReleaseVersion -or
            [version]$Before.Values.FullVersion -gt [version]$FullVersion -or
            [version]$Before.Values.ReleaseVersion -gt [version]$ReleaseVersion) {
            throw 'Missing version registration or attempted downgrade.'
        }
    } else {
        throw 'Development or unknown deployment. Remove it with its own deployment tool first.'
    }
    if ($Before.Image -ne ('"' + $base + '\UltraDesktopService.exe"') -or
        $Before.Values.FrontendSHA256 -notmatch '\A[a-fA-F0-9]{64}\z' -or
        ($Before.ClassPath -and $Before.ClassPath -ne "$base\UltraDesktopCredentialProvider.dll") -or
        ($Before.Provider -and $Before.Provider -ne 'UltraDesktop') -or
        ($legacy -and (!$Before.ClassPath -or !$Before.Provider))) {
        throw 'Service or provider registration does not match the expected installation.'
    }
    if ($legacy) { return 'Migrate' }
    return 'Maintain'
}

function Get-RegistrationSnapshot {
    $entry = [ordered]@{
        Exists = Test-Path -LiteralPath $serviceKey
        Provider = $null; ClassPath = $null; HasGrant = $false; UnsupportedBinding = $false
        Image = ''; Account = ''; Type = 0; Start = 0; Phase = 'Stopped'; Values = [ordered]@{}
    }
    if (Test-Path -LiteralPath $bindingKey) {
        $binding = Get-Item -LiteralPath $bindingKey
        $entry.HasGrant = $null -ne $binding.GetValue('Access2')
        $entry.UnsupportedBinding = $null -ne $binding.GetValue('Binding1')
    }
    if (Test-Path -LiteralPath $providerKey) {
        $provider = Get-Item -LiteralPath $providerKey
        $entry.Provider = $provider.GetValue('')
        if (!$entry.Provider -or $provider.SubKeyCount) { throw 'Unknown credential provider registration.' }
    }
    if (Test-Path -LiteralPath $classKey) {
        $class = Get-Item -LiteralPath $classKey
        $inproc = Get-Item -LiteralPath $serverKey
        $entry.ClassPath = $inproc.GetValue('')
        if (!$entry.ClassPath -or $class.SubKeyCount -ne 1 -or $inproc.SubKeyCount -or
            $inproc.GetValue('ThreadingModel') -ne 'Apartment') { throw 'Unknown COM registration.' }
    }
    if ($entry.Exists) {
        $key = Get-Item -LiteralPath $serviceKey
        $entry.Account = $key.GetValue('ObjectName')
        $entry.Type = $key.GetValue('Type')
        $entry.Start = $key.GetValue('Start')
        $entry.Image = $key.GetValue('ImagePath', $null, [Microsoft.Win32.RegistryValueOptions]::DoNotExpandEnvironmentNames)
        $entry.Phase = Get-ServicePhase
        foreach ($name in $approvalNames) { $entry.Values[$name] = $key.GetValue($name) }
    }
    return [pscustomobject]$entry
}

# Store no user secrets. This machine-owned journal outlives RemoveFiles and
# is not located in a per-user directory or supplied by a client process.
function Save-LifecycleState($State) {
    $reg = [Microsoft.Win32.Registry]::LocalMachine.CreateSubKey($transactionKey)
    try { $reg.SetValue('Journal', (ConvertTo-Json -InputObject $State -Depth 5 -Compress)) }
    finally { $reg.Dispose() }
}

function Read-LifecycleState {
    $reg = [Microsoft.Win32.Registry]::LocalMachine.OpenSubKey($transactionKey)
    if (!$reg) { return $null }
    try { $state = ConvertFrom-Json -InputObject $reg.GetValue('Journal') }
    finally { $reg.Dispose() }
    if ($state.Root -ne $destination -or $state.Operation -ne $Operation -or $state.Hash -ne $PackageDigest) {
        throw 'Installation transaction mismatch.'
    }
    return $state
}

function Remove-LifecycleState {
    [Microsoft.Win32.Registry]::LocalMachine.DeleteSubKey($transactionKey, $false)
}

function Test-ProviderDeferral($Plan, $Operation, $OldHash, $ProviderHash, $Record) {
    if ($Record -match '\A[a-f0-9]{64}:([a-f0-9]{64}):[a-f0-9]{64}\z' -and
        $Matches[1] -ne $OldHash) { throw 'A previous provider update has not completed.' }
    # A change of path retires the old DLL even when the new bytes are identical.
    $next = if ($Plan -eq 'Migrate' -or $Operation -eq 'Uninstall') { '' } else { $ProviderHash }
    return Get-ProviderDisposition $OldHash $next $Record
}

function Assert-LegacyTree {
    # The old package was installed by an elevated helper. Do not adopt a
    # writable installation, even when its service and COM paths look right.
    Assert-ProtectedDirectory ([IO.Path]::GetDirectoryName($legacyDir)) -Ancestor
    foreach ($path in $legacyDir,"$legacyDir\tls","$legacyDir\platforms") {
        Assert-ProtectedDirectory $path
    }
}

function Get-LegacyInventory($Service, [string]$ProviderDigest, [string]$ProviderRecord) {
    if ($Service.FileDescription -cne 'UltraDesktop unattended service' -or
        $Service.FileMajorPart -lt 5 -or ($Service.ProductName -and $Service.ProductName -cne 'UltraDesktop')) {
        throw 'Unrecognized legacy service version resource.'
    }
    if ($ProviderRecord) {
        if ($ProviderRecord -notmatch '\A[a-f0-9]{64}:([a-f0-9]{64})(?::[a-f0-9]{64})?\z' -or
            $Matches[1] -ne $ProviderDigest) { throw 'Legacy provider digest mismatch.' }
    } elseif ($ProviderDigest -ne $ProviderHash -and !(Test-ProviderCompatibility $ProviderDigest '')) {
        throw 'Cannot verify an unregistered legacy provider build.'
    }
    Assert-LocalItem "$legacyDir\UltraDesktopAgent.exe"
    $agent = [Diagnostics.FileVersionInfo]::GetVersionInfo("$legacyDir\UltraDesktopAgent.exe")
    # Original three-field service releases had no Agent version resource.
    if ($Service.ProductName -and ($agent.FileDescription -cne 'UltraDesktop desktop agent' -or
        $agent.ProductName -cne 'UltraDesktop' -or $agent.FileVersion -cne $Service.FileVersion)) {
        throw 'Legacy service and desktop agent do not match.'
    }
    $Source = $legacyDir
    $inventory = [ordered]@{}
    foreach ($build in 'Release','Debug') {
        $files = Get-PackageFiles $build
        $complete = $true
        foreach ($name in $files) {
            if (![IO.File]::Exists((Join-Path $legacyDir $name))) { $complete = $false; break }
        }
        if (!$complete) { continue }
        $null = Test-ReleaseFiles
        foreach ($name in $files) {
            $path = Join-Path $legacyDir $name
            Assert-InstallAcl (Get-Acl -LiteralPath $path) $path
            $inventory[$name] = Get-FileDigest $path
        }
    }
    if ($inventory['UltraDesktopCredentialProvider.dll'] -ne $ProviderDigest) {
        throw 'Incomplete or changed legacy package.'
    }
    return [pscustomobject]$inventory
}

function Get-Inventory {
    $before = Get-RegistrationSnapshot
    $plan = Get-LifecyclePlan $before $Operation $destination $legacyDir $FullVersion $ReleaseVersion
    $oldRoot = if ($plan -eq 'Migrate') { $legacyDir } else { $destination }
    $state = [pscustomobject]@{
        Root = $destination; Operation = $Operation; Hash = $PackageDigest; Before = $before; Plan = $plan
        Defer = $false; OldHash = ''; LegacyFiles = $null; CreatedService = $false; StartedApply = $false
        HadIdentity = [IO.File]::Exists((Join-Path $destination 'Data\service\identity.bin'))
    }
    if ($plan -eq 'Migrate') {
        if ($state.HadIdentity) {
            throw 'This destination already has a service identity. Select an empty installation directory.'
        }
        Assert-LegacyTree
    }
    Assert-ProviderQueueClear
    if (!$before.Exists) { return $state }
    $destination = $oldRoot
    Assert-LocalItem $oldRoot
    Assert-ProviderQueueClear
    if (Test-Path -LiteralPath (Join-Path $oldRoot '.update.lock')) { throw 'Another update is in progress.' }
    $binary = Join-Path $oldRoot $files[0]
    if ($plan -eq 'Migrate' -or [IO.File]::Exists($binary)) {
        Assert-LocalItem $binary
        $info = [Diagnostics.FileVersionInfo]::GetVersionInfo($binary)
        Assert-ServiceUpgrade $info $ExpectedVersion
        if ($info.FileVersion -and [version]$info.FileVersion -gt [version]$FullVersion) {
            throw 'The service file is newer than this installer.'
        }
    }
    $provider = Join-Path $oldRoot $files[2]
    if ($plan -eq 'Migrate' -or [IO.File]::Exists($provider)) {
        $state.OldHash = Get-FileDigest $provider
        if ($plan -eq 'Migrate') {
            $state.LegacyFiles = Get-LegacyInventory $info $state.OldHash $before.Values.ProviderBuild
        }
        $state.Defer = Test-ProviderDeferral $plan $Operation $state.OldHash $ProviderHash $before.Values.ProviderBuild
    }
    return $state
}

function Set-ServiceConfiguration([string]$Image, [int]$Start) {
    $mode = switch ($Start) { 2 {'Automatic'} 3 {'Manual'} 4 {'Disabled'} default {throw 'Unknown service startup type.'} }
    $service = Get-CimInstance -ClassName Win32_Service -Filter "Name='UltraDesktopService'"
    $result = Invoke-CimMethod -InputObject $service -MethodName Change -Arguments @{PathName=$Image; StartMode=$mode}
    if ($result.ReturnValue) { throw "Service configuration failed ($($result.ReturnValue))." }
}

function Set-ServiceApproval($Values) {
    foreach ($name in $approvalNames) {
        if ($null -ne $Values.$name) {
            $type = if ($name -eq 'MigrateLegacyUserData') { 'DWord' } else { 'String' }
            $null = New-ItemProperty -LiteralPath $serviceKey -Name $name -Value $Values.$name -PropertyType $type -Force
        } elseif ($null -ne (Get-Item -LiteralPath $serviceKey).GetValue($name)) {
            Remove-ItemProperty -LiteralPath $serviceKey -Name $name
        }
    }
}

function Set-ProviderRegistration([string]$Path, [string]$Name) {
    if ($Path) {
        if (!(Test-Path -LiteralPath $classKey)) { $null = New-Item -Path $classKey }
        if (!(Test-Path -LiteralPath $serverKey)) { $null = New-Item -Path $serverKey }
        Set-Item -LiteralPath $serverKey -Value $Path
        $null = New-ItemProperty -LiteralPath $serverKey -Name ThreadingModel -Value Apartment -PropertyType String -Force
    } else {
        foreach ($key in $serverKey,$classKey) {
            if (Test-Path -LiteralPath $key) { Remove-Item -LiteralPath $key }
        }
    }
    if ($Name) {
        if (!(Test-Path -LiteralPath $providerKey)) { $null = New-Item -Path $providerKey }
        Set-Item -LiteralPath $providerKey -Value $Name
    } elseif (Test-Path -LiteralPath $providerKey) { Remove-Item -LiteralPath $providerKey }
}


function Assert-InstalledPackage($State) {
    Test-ReleaseFiles
    $null = Get-VerifiedFrontend $destination $FrontendHash
    $service = [Diagnostics.FileVersionInfo]::GetVersionInfo((Join-Path $destination $files[0]))
    $null = Get-ServiceTechnicalVersion $service $ExpectedVersion
    if ($service.FileVersion -ne $FullVersion) { throw 'Installed build number mismatch.' }
    # Only Windows Installer may queue an in-place replacement. No second
    # competing rename is issued by this script.
    $actual = Get-FileDigest $providerFile
    if ($actual -ne $ProviderHash) {
        if ($State.Plan -ne 'Maintain' -or !$State.Defer -or $actual -ne $State.OldHash -or
            !(Test-ScheduledProvider $providerFile $ProviderHash)) {
            throw 'The requested provider was neither installed nor safely staged.'
        }
        $combined = foreach ($file in $files) {
            if ($file -eq $files[2]) { $ProviderHash } else { Get-FileDigest (Join-Path $destination $file) }
        }
        $sha = [Security.Cryptography.SHA256]::Create()
        try {
            $content = [Text.Encoding]::ASCII.GetBytes(($combined -join '').ToUpperInvariant())
            if ([BitConverter]::ToString($sha.ComputeHash($content)).Replace('-', '') -ne $PackageDigest) {
                throw 'Installed service package mismatch.'
            }
        } finally { $sha.Dispose() }
    } else {
        $null = Get-VerifiedDigests $destination
    }
}

function Test-ScheduledProvider([string]$Target, [string]$Expected) {
    $key = Get-Item -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager'
    $matchesFound = 0
    foreach ($value in 'PendingFileRenameOperations','PendingFileRenameOperations2') {
        $pairs = $key.GetValue($value)
        if (!$pairs) { continue }
        for ($i = 0; $i + 1 -lt $pairs.Length; $i += 2) {
            if ($pairs[$i + 1] -ne "!\??\$Target") { continue }
            $sourceFile = $pairs[$i]
            if (!$sourceFile.StartsWith('\??\')) { return $false }
            $sourceFile = $sourceFile.Substring(4)
            if ($sourceFile -notmatch '^[a-z]:\\' -or (Get-FileDigest $sourceFile) -ne $Expected) {
                return $false
            }
            ++$matchesFound
        }
    }
    return $matchesFound -eq 1
}

function Start-InstalledPackage($State) {
    Assert-InstalledPackage $State
    # The service accepts only read-only health probes until MSI commits.
    $file = [IO.File]::Open($lockFile, 'CreateNew', 'Write', 'None')
    try {
        $bytes = [Text.Encoding]::ASCII.GetBytes($Transaction)
        $file.Write($bytes, 0, $bytes.Length)
    } finally { $file.Dispose() }
    if ($State.Before.Exists) {
        Set-ServiceConfiguration $executable 2
    } else {
        $null = New-Service -Name $serviceName -BinaryPathName $executable -StartupType Automatic -DisplayName 'UltraDesktop unattended access'
        $State.CreatedService = $true
        Save-LifecycleState $State
    }
    $migrate = $State.Plan -eq 'Migrate' -or ($State.Before.Exists -and $State.Before.Values.MigrateLegacyUserData -eq 1)
    Set-ServiceApproval ([pscustomobject]@{
        FrontendSHA256 = $FrontendHash; FrontendPath = Join-Path $destination 'UltraDesktop.exe'
        DeploymentKind = 'Installed'; MigrateLegacyUserData = [int]$migrate
        ProviderBuild = "$($ProviderContract):$ProviderHash"; FullVersion = $FullVersion; ReleaseVersion = $ReleaseVersion
    })
    Set-ProviderRegistration $providerFile 'UltraDesktop'
    Start-UpdateService
    if (!(Test-UpdatedService)) { throw $script:probeFailure }
}

function Unlock-Installation {
    if ([IO.File]::Exists($lockFile)) {
        Assert-LocalItem $lockFile
        if ([IO.File]::ReadAllText($lockFile) -ne $Transaction) { throw 'Update lock is owned by another transaction.' }
        [IO.File]::Delete($lockFile)
    }
}

function Undo-Installation($State) {
    $prior = $State.Before
    if ($State.StartedApply) {
        if ($State.CreatedService) { Remove-LocalService }
        if ($prior.Exists) {
            Set-ServiceConfiguration $prior.Image $prior.Start
            Set-ServiceApproval $prior.Values
        }
        Set-ProviderRegistration $prior.ClassPath $prior.Provider
        if ($Operation -eq 'Install') {
            Unlock-Installation
            if (!$State.HadIdentity) {
                $identity = Join-Path $destination 'Data\service\identity.bin'
                if ([IO.File]::Exists($identity)) {
                    Assert-LocalItem $identity
                    [IO.File]::Delete($identity)
                }
            }
        }
    }
    if ($prior.Exists -and $prior.Phase -eq 'Running' -and (Get-ServicePhase) -ne 'Running') {
        Start-UpdateService
    }
}

function Get-RetiredFiles($State) {
    # Never use arbitrary paths from the journal. Require both a fixed package
    # name and the exact digest recorded before stopping the old service.
    Assert-LegacyTree
    foreach ($file in @((Get-PackageFiles 'Debug') + (Get-PackageFiles 'Release') | Select-Object -Unique)) {
        $entry = $State.LegacyFiles.PSObject.Properties[$file]
        if (!$entry -or $entry.Value -notmatch '\A[a-f0-9]{64}\z') { continue }
        $path = Join-Path $legacyDir $file
        if (![IO.File]::Exists($path)) { continue }
        Assert-LocalItem $path
        Assert-InstallAcl (Get-Acl -LiteralPath $path) $path
        if ((Get-FileDigest $path) -eq $entry.Value) { $path }
    }
}

function Remove-LegacyPackage($State) {
    $retired = @(Get-RetiredFiles $State)
    $legacyProvider = Join-Path $legacyDir 'UltraDesktopCredentialProvider.dll'
    if ($legacyProvider -notin $retired) { throw 'Legacy provider changed during installation.' }
    foreach ($path in $retired) {
        if ($path -eq $legacyProvider) { continue }
        $file = [IO.Path]::GetFileName($path)
        try { [IO.File]::Delete($path) } catch { Write-Warning "Legacy component still in use: $file" }
    }
    if ((Get-FileDigest $legacyProvider) -ne $State.OldHash) { throw 'Legacy provider changed during installation.' }
    if (!$State.Defer) {
        [IO.File]::Delete($legacyProvider)
    } else {
        # The only deferred operation here is deletion of the obsolete DLL.
        # No pending rename is scheduled until the MSI transaction succeeds.
        if (Test-ProviderQueue $legacyProvider) { throw 'Conflicting provider operation.' }
        Add-Type -Name RetiredComponent -Namespace UltraDesktop -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode, SetLastError = true)]
private static extern bool MoveFileEx(string oldFile, string newFile, uint flags);
public static void ScheduleDeletion(string path) {
    if (!MoveFileEx(path, null, 4))
        throw new System.ComponentModel.Win32Exception(System.Runtime.InteropServices.Marshal.GetLastWin32Error());
}
'@
        [UltraDesktop.RetiredComponent]::ScheduleDeletion($legacyProvider)
    }
}

function Complete-Installation($State) {
    if ($Operation -eq 'Uninstall') {
        if ($State.Before.Exists) {
            Remove-LocalService
            if ($State.Before.HasGrant) { Remove-ItemProperty -LiteralPath $bindingKey -Name Access2 }
        }
    } else {
        Unlock-Installation
        if ($State.Plan -eq 'Migrate') {
            # Failure to clean obsolete binaries must never undo a healthy
            # service or cause a partially deleted package to be restarted.
            try { Remove-LegacyPackage $State }
            catch { Write-Warning "Legacy cleanup needs attention: $($_.Exception.Message)" }
        }
    }
}

function Invoke-Lifecycle([string]$Step) {
    $state = Read-LifecycleState
    if ($Step -eq 'Prepare') {
        if ($state) { throw 'Duplicate installation transaction.' }
        $state = Get-Inventory
        Save-LifecycleState $state
        if ($state.Before.Exists) { Stop-UpdateService }
        return
    }
    if (!$state) {
        if ($Step -in 'StopNew','Rollback') { return }
        throw 'Missing installation transaction.'
    }
    switch ($Step) {
        'Apply' {
            if ($state.StartedApply) { throw 'Duplicate service activation.' }
            $state.StartedApply = $true
            Save-LifecycleState $state
            if ($Operation -eq 'Install') {
                Start-InstalledPackage $state
            } elseif ($state.Before.Exists) {
                Set-ServiceConfiguration $state.Before.Image 4
                Set-ProviderRegistration '' ''
            }
        }
        'StopNew' {
            if ($state.StartedApply -and ($state.Before.Exists -or $state.CreatedService)) { Stop-UpdateService }
        }
        'Rollback' {
            Undo-Installation $state
            Remove-LifecycleState
        }
        'Commit' {
            if (!$state.StartedApply) { throw 'Installation was not activated.' }
            Complete-Installation $state
            Remove-LifecycleState
            if ($state.Defer) { $script:rebootRequired = $true }
        }
    }
}

function Invoke-EmbeddedLifecycle([string]$Step) {
    # Load only the signed-off helper functions; do not run Deploy or Undeploy.
    . (Join-Path $PSScriptRoot 'Manage-Unattended.ps1') -Action Library -Source $InstallDir -ExpectedVersion $ExpectedVersion -ExpectedDigest $PackageDigest -ExpectedFrontendDigest $FrontendHash -ProviderContract $ProviderContract
    Initialize-UpdateDiagnostics
    $destination = [IO.Path]::GetFullPath($InstallDir).TrimEnd('\')
    if ($destination -notmatch '^[a-z]:\\[^:]' -or $destination.Contains('"') -or
        ([version]$FullVersion).ToString(3) -ne $ExpectedVersion) { throw 'Invalid installation path or version.' }
    $legacyDir = Join-Path ([Environment]::GetFolderPath('ProgramFiles')) 'UltraDesktop Unattended'
    if ($destination -eq $legacyDir -or $destination.StartsWith("$legacyDir\", [StringComparison]::OrdinalIgnoreCase)) {
        throw 'Select a separate directory for the new installation.'
    }
    $serviceName = 'UltraDesktopService'
    $providerId = '{E2B0B0F2-B052-47F9-B038-F46FB063A1B9}'
    $providerKey = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Authentication\Credential Providers\$providerId"
    $classKey = "HKLM:\SOFTWARE\Classes\CLSID\$providerId"
    $serverKey = "$classKey\InprocServer32"
    $bindingKey = 'HKLM:\SOFTWARE\UltraDesktop\Unattended'
    $serviceKey = "HKLM:\SYSTEM\CurrentControlSet\Services\$serviceName"
    $transactionKey = "SOFTWARE\UltraDesktop\InstallerTransactions\$Transaction"
    $approvalNames = 'FrontendSHA256','FrontendPath','DeploymentKind','MigrateLegacyUserData','ProviderBuild','FullVersion','ReleaseVersion'
    $files = Get-PackageFiles Release
    $lockFile = Join-Path $destination '.update.lock'
    $providerFile = Join-Path $destination $files[2]
    $executable = '"' + (Join-Path $destination $files[0]) + '"'
    Invoke-Lifecycle $Step
}

if (![Environment]::Is64BitProcess -or ![Security.Principal.WindowsIdentity]::GetCurrent().IsSystem) {
    throw 'The lifecycle operation requires the x64 Windows Installer service.'
}
Invoke-EmbeddedLifecycle $Action
if ($script:rebootRequired) { exit 3010 }
