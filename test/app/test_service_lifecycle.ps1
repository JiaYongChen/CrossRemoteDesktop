#Requires -Version 5.1
# The entry points are deliberately never evaluated. Only the listed functions
# are loaded, with in-memory adapters for the registry, SCM and system files.
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$base = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '..\..'))
$imports = @{
    'packaging\windows\installer\Maintenance.ps1' = @('Confirm-LocalPath','Assert-InstallAcl','Assert-ProtectedDirectory',
        'Initialize-ProfileCleanup','Remove-ProfileItems','Test-UserSid','Clear-UserProfile','Complete-Uninstall')
    'packaging\windows\installer\ServiceLifecycle.ps1' = @('Get-LifecyclePlan','Invoke-Lifecycle','Undo-Installation',
        'Start-InstalledPackage','Unlock-Installation','Complete-Installation','Test-ProviderDeferral',
        'Assert-LegacyTree','Get-LegacyInventory','Get-RetiredFiles')
    'src\unattended\windows\Manage-Unattended.ps1' = @('Get-DevelopmentAction','Test-ProviderCompatibility',
        'Get-ProviderDisposition','Get-UpdateErrorCode','Get-FileDigest','Get-PackageFiles','Test-ReleaseFiles')
}
foreach ($entry in $imports.GetEnumerator()) {
    $errors = $null
    $tokens = $null
    $ast = [Management.Automation.Language.Parser]::ParseFile((Join-Path $base $entry.Key), [ref]$tokens, [ref]$errors)
    if ($errors.Count) { throw $errors[0] }
    foreach ($name in $entry.Value) {
        $functionNode = @($ast.EndBlock.Statements | Where-Object {
            $_ -is [Management.Automation.Language.FunctionDefinitionAst] -and $_.Name -eq $name
        })
        if ($functionNode.Count -ne 1) { throw "Missing function $name" }
        $commands = $functionNode[0].Body.FindAll({
            param($node)
            $node -is [Management.Automation.Language.CommandAst]
        }, $true)
        foreach ($command in $commands) {
            if ($command.GetCommandName() -notin @(
                'Read-LifecycleState','Get-Inventory','Save-LifecycleState','Stop-UpdateService','Start-InstalledPackage',
                'Set-ServiceConfiguration','Set-ProviderRegistration','Undo-Installation','Complete-Installation',
                'Remove-LifecycleState','Remove-LocalService','Set-ServiceApproval','Unlock-Installation',
                'Assert-LocalItem','Get-ServicePhase','Start-UpdateService','Assert-InstalledPackage','New-Service',
                'Join-Path','Test-UpdatedService','Remove-ItemProperty','Remove-LegacyPackage','Write-Warning',
                'Get-ProviderDisposition','Set-UpdateStage','Get-UpdateErrorCode','Get-UpdateFileHolders',
                'Test-ProviderCompatibility','Write-UpdateEvent','Get-Acl','Get-Item','Test-Path','Resolve-Path',
                'Get-PackageFiles','Get-FileDigest','Test-ReleaseFiles','Select-Object','Write-Output',
                'Assert-LegacyTree','Assert-ProtectedDirectory','Assert-InstallAcl','Initialize-ProfileCleanup',
                'Remove-ProfileItems','Test-UserSid','Clear-UserProfile','Add-Type')) {
                throw "Unexpected command $($command.GetCommandName()) in $name"
            }
        }
        . ([scriptblock]::Create($functionNode[0].Extent.Text))
    }
}

function Assert-Result([bool]$Condition, [string]$Message) {
    if (!$Condition) { throw $Message }
}
function Assert-Rejected([scriptblock]$Call) {
    try { & $Call } catch { return }
    throw "Expected rejection of $Call"
}
function Set-UpdateStage {}
function Write-UpdateEvent {}
function Get-UpdateFileHolders($Path) {
    if ($Path -ne $providerFile) { throw 'Unexpected file' }
    return [pscustomobject]@{ name='LogonUI.exe'; systemLogonUI=$script:trustedHolder }
}
function Read-LifecycleState {
    if ($script:journal) { return ConvertFrom-Json -InputObject $script:journal }
    return $null
}
function Save-LifecycleState($state) { $script:journal = ConvertTo-Json -InputObject $state -Depth 5 -Compress }
function Remove-LifecycleState { $script:journal = $null }
function Get-Inventory {
    $plan = Get-LifecyclePlan $snapshot $Operation $destination $legacyDir $FullVersion $ReleaseVersion
    return [pscustomobject]@{
        Before = $snapshot; Plan = $plan; StartedApply = $false; CreatedService = $false
        HadIdentity = $true; Defer = $script:deferred
    }
}
function Assert-LocalItem($path) {
    if ($path -ne $lockFile -and $path -ne $fixture -and !$path.StartsWith("$fixture\")) { throw 'Unexpected file' }
    if ([IO.File]::GetAttributes($path) -band [IO.FileAttributes]::ReparsePoint) { throw 'Linked fixture.' }
}
function Stop-UpdateService { $script:phase = 'Stopped'; $script:stops++ }
function Start-UpdateService { $script:phase = 'Running' }
function Get-ServicePhase { return $script:phase }
function Remove-LocalService { $script:phase = 'Absent' }
function New-Service($Name,$BinaryPathName,$StartupType,$DisplayName) {
    if ($Name -ne $serviceName -or $BinaryPathName -ne $executable) { throw 'Unexpected service' }
    $script:phase = 'Stopped'
}
function Set-ServiceConfiguration($Image,$Start) { $script:image = $Image; $script:startup = $Start }
function Set-ServiceApproval($Values) { $script:approval = $Values }
function Set-ProviderRegistration($Path,$Name) { $script:component = $Path }
function Assert-InstalledPackage($State) { if ($script:rejectPackage) { throw 'Simulated integrity failure' } }
function Test-UpdatedService { return !$script:rejectProbe }
function Remove-ItemProperty($LiteralPath,$Name) {
    if ($Name -ne 'Access2' -or $LiteralPath -ne 'simulated') { throw 'Unexpected delete' }
    $script:grant = $false
}
function Remove-LegacyPackage($State) {
    if ($State.Plan -ne 'Migrate' -or $script:phase -ne 'Running') { throw 'Unexpected cleanup' }
    $script:cleanups++
}
function Reset-Fixture([string]$Kind) {
    $root = if ($Kind -eq 'Legacy') { $legacyDir } else { $destination }
    $script:phase = if ($Kind -eq 'New') { 'Absent' } else { 'Running' }
    $script:grant = $Kind -ne 'New'
    $script:component = if ($script:grant) { "$root\UltraDesktopCredentialProvider.dll" } else { '' }
    $script:snapshot = [pscustomobject]@{
        Exists = $script:grant; Provider = if ($script:grant) { 'UltraDesktop' } else { $null }
        ClassPath = $script:component; HasGrant = $script:grant; UnsupportedBinding = $false
        Account = 'LocalSystem'; Image = '"' + $root + '\UltraDesktopService.exe"'; Phase = $script:phase
        Type = 16; Start = 2
        Values = [pscustomobject]@{
            DeploymentKind = if ($Kind -eq 'Legacy') { $null } else { $Kind }
            FrontendPath = "$root\UltraDesktop.exe"; FrontendSHA256 = '1' * 64
            FullVersion = '5.0.0.1067'; ReleaseVersion = '1.0.0'; MigrateLegacyUserData = 0
        }
    }
    $script:approval = $script:snapshot.Values
    $script:journal = $null
    $script:stops = $script:cleanups = 0
    $script:rejectPackage = $script:rejectProbe = $script:deferred = $script:rebootRequired = $false
}
$Transaction = [guid]::NewGuid().ToString('N')
$destination = Join-Path ([IO.Path]::GetTempPath()) "ud-lifecycle-$Transaction"
$fixture = Join-Path $destination 'fixture'
$legacyDir = 'C:\Legacy'
$serviceName = 'Simulated'
$providerFile = Join-Path $destination 'UltraDesktopCredentialProvider.dll'
$executable = '"' + $destination + '\UltraDesktopService.exe"'
$lockFile = Join-Path $destination '.update.lock'
$bindingKey = 'simulated'
$FrontendHash = '2' * 64
$ProviderContract = '3' * 64
$ProviderHash = '4' * 64
$FullVersion = '5.0.0.1068'
$ReleaseVersion = '1.0.0'
$Operation = 'Install'
$script:probeFailure = 'Simulated listener failure'
$null = New-Item -ItemType Directory -Path $destination
try {
    $record = "$($ProviderContract):$ProviderHash"
    $script:trustedHolder = $true
    $hold = [IO.File]::Open($providerFile,'CreateNew','ReadWrite','None')
    try {
        Assert-Result (Test-ProviderDeferral Migrate Install $ProviderHash $ProviderHash $record) 'Same hash migration skipped lock'
        Assert-Result (!(Test-ProviderDeferral Maintain Install $ProviderHash $ProviderHash $record)) 'Unchanged package blocked'
        Assert-Result (Test-ProviderDeferral Maintain Uninstall $ProviderHash $ProviderHash $record) 'Removal skipped lock'
        Assert-Rejected { Test-ProviderDeferral Migrate Install $ProviderHash $ProviderHash "$($FrontendHash):$ProviderHash" }
        Assert-Rejected { Test-ProviderDeferral Migrate Install $ProviderHash $ProviderHash "$($ProviderContract):$($FrontendHash):$ProviderHash" }
        $script:trustedHolder = $false
        Assert-Rejected { Test-ProviderDeferral Migrate Install $ProviderHash $ProviderHash $record }
    } finally { $hold.Dispose() }
    Assert-Result (!(Test-ProviderDeferral Migrate Install $ProviderHash $ProviderHash $record)) 'Released DLL still marked in use'
    Write-Output 'PASS same-hash legacy DLL use, compatibility and trusted-holder checks'
    foreach ($kind in 'Installed','Development','Legacy') {
        Reset-Fixture $kind
        if ($kind -eq 'Development') {
            Assert-Rejected { Invoke-Lifecycle Prepare }
            Assert-Result ($stops -eq 0) 'Development service stopped'
        }
        foreach ($action in 'Deploy','Undeploy') {
            if ($kind -eq 'Development') {
                $mode = Get-DevelopmentAction $action $true $kind 'dev' 'dev' 'LocalSystem' 16
                Assert-Result ($mode -eq $(if ($action -eq 'Deploy') {'Update'} else {'Uninstall'})) 'Wrong mode'
            } else {
                Assert-Rejected { Get-DevelopmentAction $action $true $kind 'dev' 'dev' 'LocalSystem' 16 }
            }
        }
    }
    Assert-Rejected { Get-DevelopmentAction Deploy $true Development 'other' 'dev' 'LocalSystem' 16 }
    Assert-Result ((Get-DevelopmentAction Deploy $false '' '' 'dev' '' 0) -eq 'Install') 'First deployment'
    Assert-Rejected { Get-DevelopmentAction Undeploy $false '' '' 'dev' '' 0 }
    Reset-Fixture Installed
    $snapshot.Values.FullVersion = '5.0.0.1069'
    Assert-Rejected { Invoke-Lifecycle Prepare }
    $snapshot.Values.FullVersion = $FullVersion
    $snapshot.Values.ReleaseVersion = '2.0.0'
    Assert-Rejected { Invoke-Lifecycle Prepare }
    $snapshot.Values.ReleaseVersion = $ReleaseVersion
    $snapshot.ClassPath = 'C:\Foreign\Other.dll'
    Assert-Rejected { Invoke-Lifecycle Prepare }
    Assert-Result ($stops -eq 0) 'Conflicting package stopped a service'
    Write-Output 'PASS ownership, version, development deploy/undeploy checks'
    Reset-Fixture New
    Invoke-Lifecycle Prepare
    Invoke-Lifecycle Apply
    Assert-Result ($approval.MigrateLegacyUserData -eq 0 -and $phase -eq 'Running') 'Fresh activation failed'
    Invoke-Lifecycle StopNew
    Invoke-Lifecycle Rollback
    Assert-Result ($phase -eq 'Absent' -and !$journal -and ![IO.File]::Exists($lockFile)) 'Fresh rollback failed'
    Reset-Fixture Installed
    $rejectPackage = $true
    Invoke-Lifecycle Prepare
    Assert-Rejected { Invoke-Lifecycle Apply }
    Invoke-Lifecycle StopNew
    Invoke-Lifecycle Rollback
    Assert-Result ($phase -eq 'Running' -and $grant -and !$journal) 'Integrity failure rollback'
    Reset-Fixture Legacy
    $rejectProbe = $true
    Invoke-Lifecycle Prepare
    Assert-Rejected { Invoke-Lifecycle Apply }
    Invoke-Lifecycle StopNew
    Invoke-Lifecycle Rollback
    Assert-Result ($approval.FrontendSHA256 -eq $snapshot.Values.FrontendSHA256 -and $grant -and
        $phase -eq 'Running' -and $image -eq $snapshot.Image -and $component -eq $snapshot.ClassPath -and
        !$cleanups -and !$journal) 'Incomplete migration rollback'
    Write-Output 'PASS first install, package failure and legacy service health rollback'
    Reset-Fixture Legacy
    $deferred = $true
    Assert-Result (Test-ProviderCompatibility $ProviderHash "$($ProviderContract):$ProviderHash") 'Compatible provider denied'
    Assert-Result (!(Test-ProviderCompatibility $ProviderHash "$($FrontendHash):$ProviderHash")) 'Foreign provider accepted'
    Invoke-Lifecycle Prepare
    Invoke-Lifecycle Apply
    Assert-Result ($approval.MigrateLegacyUserData -eq 1 -and $approval.DeploymentKind -eq 'Installed' -and
        $grant -and !$cleanups -and [IO.File]::Exists($lockFile)) 'Migration activated before commit'
    Invoke-Lifecycle Commit
    Assert-Result ($grant -and $rebootRequired -and $cleanups -eq 1 -and ![IO.File]::Exists($lockFile)) 'Migration commit'
    Reset-Fixture Installed
    Invoke-Lifecycle Prepare
    Invoke-Lifecycle Apply
    Invoke-Lifecycle Commit
    Assert-Result ($phase -eq 'Running' -and $grant -and !$cleanups) 'Repair removed grant'
    Write-Output 'PASS migration, delayed cleanup after commit and repair'
    $Operation = 'Uninstall'
    Reset-Fixture Installed
    Invoke-Lifecycle Prepare
    Invoke-Lifecycle Apply
    Assert-Result ($grant -and !$component -and $phase -eq 'Stopped') 'Early grant deletion'
    Invoke-Lifecycle StopNew
    Invoke-Lifecycle Rollback
    Assert-Result ($phase -eq 'Running' -and $grant -and $component -eq $providerFile) 'Uninstall rollback'
    Invoke-Lifecycle Prepare
    Invoke-Lifecycle Apply
    Invoke-Lifecycle Commit
    Assert-Result ($phase -eq 'Absent' -and !$grant -and !$journal) 'Uninstall commit'
    Write-Output 'PASS uninstall rollback and final grant revocation'
} finally {
    [IO.File]::Delete($providerFile)
    [IO.File]::Delete($lockFile)
    [IO.Directory]::Delete($destination, $false)
}

# Only temp files below the generated root are real. Model ACL owners and the
# user's absent Run key without reading an account, user profile or registry.
$fixture = [IO.Path]::GetFullPath((Join-Path ([IO.Path]::GetTempPath()) "ud-files-$Transaction"))
$testSid = 'S-1-5-21-1-2-3-500'
$otherSid = 'S-1-5-21-1-2-3-501'
$profileDir = "$fixture\Data\users\$testSid"
$neighbor = "$fixture\Data\users\$otherSid"
$legacyDir = "$fixture\legacy"
$wrongOwner = $false
function Test-Path([string]$LiteralPath) {
    if ($LiteralPath -eq "Registry::HKEY_USERS\$testSid\Software\Microsoft\Windows\CurrentVersion\Run") {
        return $false
    }
    if (!$LiteralPath.StartsWith("$fixture\")) { throw "Unexpected path $LiteralPath" }
    return [IO.Directory]::Exists($LiteralPath) -or [IO.File]::Exists($LiteralPath)
}
function Get-Acl([string]$LiteralPath) {
    if ($LiteralPath -ne $fixture -and !$LiteralPath.StartsWith("$fixture\")) { throw "Unexpected ACL $LiteralPath" }
    $owner = 'SY'
    if ($LiteralPath -eq $profileDir -or $LiteralPath -eq "$profileDir\logs") {
        $owner = if ($wrongOwner) { $otherSid } else { $testSid }
    }
    $acl = [Security.AccessControl.DirectorySecurity]::new()
    $acl.SetSecurityDescriptorSddlForm("O:$($owner)G:SYD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)")
    return $acl
}
$junction = "$profileDir\logs"
$null = New-Item -ItemType Directory -Path $fixture
try {
    foreach ($path in @('C:\','\\host\share\app','C:\app\..\other','C:\app\con.txt','C:\app\aux',
                        'C:\app\test.','C:\app\file:stream','C:\app\file;param',"$env:SystemRoot\test")) {
        Assert-Rejected { Confirm-LocalPath $path }
    }
    Confirm-LocalPath "$env:SystemDrive\Custom Apps\UltraDesktop"
    $unsafe = Get-Acl $fixture
    $unsafe.SetSecurityDescriptorSddlForm('O:SYG:SYD:P(A;;FA;;;BU)')
    Assert-Rejected { Assert-InstallAcl $unsafe 'unsafe' }
    Assert-Rejected { Assert-InstallAcl $unsafe 'unsafe' -Ancestor }
    $unsafe.SetSecurityDescriptorSddlForm('O:SYG:SYD:P(A;;0x1200ad;;;BU)')
    Assert-InstallAcl $unsafe 'users' -Ancestor
    Assert-Rejected { Assert-InstallAcl $unsafe 'users' }
    Assert-Rejected { Assert-InstallAcl $unsafe 'store' -Private }
    Write-Output 'PASS custom path, device names, unsafe ancestors and private ACL policy'

    foreach ($dir in $profileDir,$neighbor,"$fixture\Data\service","$legacyDir\tls","$legacyDir\platforms") {
        $null = [IO.Directory]::CreateDirectory($dir)
    }
    $known = @('config.json','identity.bin','access-code.bin','user-migration.done',
               'config.before-import-20261218-181501-0123abcdef.json', (('a' * 64) + '.pin'))
    $unknown = @('config.before-import-work.json','personal.txt','extra.pin')
    foreach ($name in $known + $unknown) { [IO.File]::WriteAllText("$profileDir\$name",'sample') }
    [IO.File]::WriteAllText("$neighbor\config.json",'neighbor')
    [IO.File]::WriteAllText("$neighbor\service-update.log",'neighbor')
    [IO.File]::WriteAllText("$fixture\Data\service\identity.bin",'device')
    $alias = "$profileDir\" + ('b' * 64) + '.pin'
    $null = New-Item -ItemType HardLink -Path $alias -Target "$neighbor\config.json"
    $null = New-Item -ItemType Junction -Path $junction -Target $neighbor
    Assert-Rejected { Clear-UserProfile $fixture "$testSid\..\$otherSid" }
    Assert-Rejected { Clear-UserProfile $fixture 'S-1-5-18' }
    Complete-Uninstall $fixture $testSid $false
    foreach ($name in $known) { Assert-Result ([IO.File]::Exists("$profileDir\$name")) 'Unchecked profile purge' }
    $wrongOwner = $true
    Complete-Uninstall $fixture $testSid $true
    Assert-Result ([IO.File]::Exists("$profileDir\config.json")) 'Wrong profile owner'
    $wrongOwner = $false
    Complete-Uninstall $fixture $testSid $true
    foreach ($name in $known) { Assert-Result (![IO.File]::Exists("$profileDir\$name")) "Failed to purge $name" }
    foreach ($name in $unknown) { Assert-Result ([IO.File]::Exists("$profileDir\$name")) "Purged unrelated $name" }
    foreach ($path in $alias,"$neighbor\config.json","$neighbor\service-update.log","$fixture\Data\service\identity.bin") {
        Assert-Result ([IO.File]::Exists($path)) "Touched unrelated or linked item $path"
    }
    [IO.Directory]::Delete($junction,$false)
    $null = [IO.Directory]::CreateDirectory($junction)
    [IO.File]::WriteAllText("$junction\service-update.log",'known')
    [IO.File]::WriteAllText("$junction\private.log",'unknown')
    Complete-Uninstall $fixture $testSid $true
    Assert-Result ((![IO.File]::Exists("$junction\service-update.log")) -and
        [IO.File]::Exists("$junction\private.log")) 'Log whitelist ignored'
    Write-Output 'PASS opt-in deletion, prior backups, user isolation, service identity, links and unknown files'

    # Minimal synthetic x64 headers, never run or loaded as executable code.
    $stub = [byte[]]::new(128)
    $stub[0] = 0x4d; $stub[1] = 0x5a; $stub[60] = 0x40
    $stub[64] = 0x50; $stub[65] = 0x45; $stub[68] = 0x64; $stub[69] = 0x86
    $names = Get-PackageFiles Release
    foreach ($name in $names) { [IO.File]::WriteAllBytes("$legacyDir\$name",$stub) }
    $oldProvider = Get-FileDigest "$legacyDir\$($names[2])"
    $service = [pscustomobject]@{ FileDescription = 'UltraDesktop unattended service'; ProductName = ''; FileMajorPart = 5 }
    Assert-Rejected { Get-LegacyInventory $service $oldProvider "$($ProviderContract):$ProviderHash" }
    $record = "$($ProviderContract):$oldProvider"
    $inventory = Get-LegacyInventory $service $oldProvider $record
    $state = [pscustomobject]@{ LegacyFiles = $inventory }
    Save-LifecycleState $state
    $retained = Read-LifecycleState
    Assert-Result (@(Get-RetiredFiles $retained).Count -eq $names.Count) 'Inventory did not survive journaling'
    [IO.File]::WriteAllText("$legacyDir\extra.dat",'preserve')
    [IO.File]::WriteAllBytes("$legacyDir\Qt6Cored.dll",$stub)
    [IO.File]::WriteAllText("$legacyDir\Qt6Core.dll",'changed')
    $verified = @(Get-RetiredFiles $retained)
    Assert-Result ($verified.Count -eq $names.Count - 1 -and "$legacyDir\Qt6Core.dll" -notin $verified -and
        "$legacyDir\Qt6Cored.dll" -notin $verified -and "$legacyDir\extra.dat" -notin $verified) 'Unverified retired files'
    Assert-Rejected { Get-LegacyInventory $service $oldProvider $record }
    Write-Output 'PASS legacy provider binding and unchanged-file cleanup inventory'
} finally {
    if ([IO.Directory]::Exists($junction) -and ([IO.File]::GetAttributes($junction) -band [IO.FileAttributes]::ReparsePoint)) {
        [IO.Directory]::Delete($junction, $false)
    }
    $actual = (Resolve-Path -LiteralPath $fixture).ProviderPath
    if ($actual -eq $fixture -and $actual -eq [IO.Path]::GetFullPath((Join-Path ([IO.Path]::GetTempPath()) "ud-files-$Transaction")) -and
        !([IO.File]::GetAttributes($actual) -band [IO.FileAttributes]::ReparsePoint)) {
        Remove-Item -LiteralPath $actual -Recurse -Force
    }
}
