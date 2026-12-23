#Requires -Version 5.1
# Run in a fresh PowerShell process. No elevation or installed service is required.
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if ($env:OS -ne 'Windows_NT') { throw 'This test requires Windows file sharing semantics.' }

# Load only these top-level declarations, never the script's parameter block or entry point.
$managementScript = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '..\..\src\unattended\windows\Manage-Unattended.ps1')).ProviderPath
$tokens = $null
$parseErrors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile($managementScript, [ref]$tokens, [ref]$parseErrors)
if ($parseErrors.Count) { throw ($parseErrors -join [Environment]::NewLine) }
foreach ($name in 'Initialize-UpdateDiagnostics', 'Get-UpdateFileHolders', 'Get-UpdateErrorCode', 'Write-UpdateEvent',
         'Test-ProviderCompatibility', 'Get-ProviderDisposition', 'Assert-ProviderQueueClear', 'Set-UpdateStage', 'Get-ProbeFailure',
         'Get-ServiceTechnicalVersion', 'Assert-ServiceUpgrade',
         'Get-DevelopmentParents', 'Get-DevelopmentItem', 'Assert-DevelopmentDataPath', 'Initialize-DevelopmentDirectoryApi',
         'Assert-DevelopmentAcl', 'Assert-DevelopmentDataOwner', 'Assert-DevelopmentStore', 'Assert-DevelopmentLegacyStore',
         'Initialize-DevelopmentStore', 'Undo-DevelopmentStore', 'Remove-InstalledFiles',
         'Get-UpdateApproval', 'Save-UpdateApproval', 'Restore-UpdateApproval',
         'Get-PackageFiles', 'Assert-LocalItem', 'Test-ReleaseFiles', 'Get-FileDigest',
         'Get-VerifiedFrontend', 'Get-VerifiedDigests', 'Copy-NewPackage', 'New-UpdateLock', 'Invoke-ServiceUpdate') {
    $definitions = @($ast.EndBlock.Statements | Where-Object {
        $_ -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $_.Name -eq $name
    })
    if ($definitions.Count -ne 1) { throw "Expected one definition of $name" }
    $definition = $definitions[0]
    $commands = $definition.Body.FindAll({
        param($node)
        $node -is [System.Management.Automation.Language.CommandAst]
    }, $true)
    foreach ($command in $commands) {
        $called = $command.GetCommandName()
        if (!$called -or $called -match '(^|\\)(\w+-Service|Start-Process|Invoke-Expression|sc|reg)(\.exe)?$') {
            throw "Unexpected external operation in $name"
        }
    }
    . ([scriptblock]::Create($definition.Extent.Text))
}

$readDevelopmentItem = (Get-Command Get-DevelopmentItem -CommandType Function).ScriptBlock
$readApproval = (Get-Command Get-UpdateApproval -CommandType Function).ScriptBlock
$writeApproval = (Get-Command Save-UpdateApproval -CommandType Function).ScriptBlock
$restoreApproval = (Get-Command Restore-UpdateApproval -CommandType Function).ScriptBlock
$script:Diagnostics = $null
Initialize-UpdateDiagnostics
$files = @('UltraDesktopService.exe', 'UltraDesktopAgent.exe', 'UltraDesktopCredentialProvider.dll',
           'Qt6Core.dll', 'tls\qopensslbackend.dll', 'tls\qschannelbackend.dll', 'platforms\qwindows.dll')
$ExpectedVersion = ''
$ExpectedDigest = ''
$ProviderContract = '6f21dffe871bd3ccae26db0010afdb77335867b869b846fdaa6200ff5f92346c'
$frontend = 'b' * 64
$ExpectedFrontendDigest = $frontend
# Known SHA-256 of the concatenated uppercase file hashes for the seven revision-2
# fixtures in manifest order. Independent of the production digest calculation.
$approvedDigest = '0cf03829357f9142125c7a4226dbd2ecd9e8664d491457a3b20bcd536760dd79'
$fixtureName = 'UltraDesktop update ' + [guid]::NewGuid().ToString('N')
$tempParent = (Resolve-Path -LiteralPath ([IO.Path]::GetTempPath())).ProviderPath
$fixtureRoot = Join-Path $tempParent $fixtureName
$null = New-Item -ItemType Directory -Path $fixtureRoot

function New-TestBinary([string]$Path, [byte]$Revision, [byte]$Index) {
    # Just the DOS header, PE signature and AMD64 machine type. Never executable.
    $bytes = [byte[]]::new(256)
    $bytes[0] = 0x4d
    $bytes[1] = 0x5a
    $bytes[60] = 0x80
    $bytes[128] = 0x50
    $bytes[129] = 0x45
    $bytes[132] = 0x64
    $bytes[133] = 0x86
    $bytes[254] = $Index
    $bytes[255] = $Revision
    [IO.File]::WriteAllBytes($Path, $bytes)
}

function Get-TestSnapshot([string]$Directory) {
    # Independent of production hash comparison and sensitive to mixed releases.
    $contents = foreach ($relative in $files) {
        $path = Join-Path $Directory $relative
        if ([IO.File]::Exists($path)) { [Convert]::ToBase64String([IO.File]::ReadAllBytes($path)) }
        else { 'MISSING' }
    }
    return ($contents -join '|')
}

function Get-ServicePhase { return $script:phase }

# Service update scenarios use a synthetic registration. Exercise the actual
# approval functions separately against an in-memory key.
function Get-UpdateApproval { return $script:approval }
function Save-UpdateApproval([string]$ProviderHash, [string]$OldHash) {
    if ($ProviderCase -eq 'approval failure') {
        # Only the first value reached storage. Leave the original snapshot intact for rollback.
        $script:approval = [pscustomobject]@{ FrontendSHA256 = $frontend; ProviderBuild = $script:approval.ProviderBuild
                                            DevelopmentDataPath = $DevelopmentDataPath }
        throw 'Simulated partial approval failure'
    }
    $record = "${ProviderContract}:$ProviderHash"
    if ($OldHash) { $record += ":$OldHash" }
    $script:approval = [pscustomobject]@{ FrontendSHA256 = $frontend; ProviderBuild = $record
                                        DevelopmentDataPath = $DevelopmentDataPath }
}
function Restore-UpdateApproval($OldApproval) { $script:approval = $OldApproval }
function Test-ProviderQueue($ProviderPath) { return $script:queued }
function Register-ProviderReplacement($PendingPath, $ProviderPath) {
    $script:queueAttempts++
    if ($ProviderPath -ne (Join-Path $destination $files[2]) -or $PendingPath -ne "$ProviderPath.pending" -or
        (Get-FileDigest $PendingPath) -ne $script:targetHash -or (Get-FileDigest $ProviderPath) -ne $script:oldHash -or
        !$script:probeSawNew -or $script:failProbe -or $script:phase -ne 'Running' -or $script:queued -or
        $script:approval.FrontendSHA256 -ne $frontend -or $script:approval.ProviderBuild -ne $script:pendingBuild) {
        throw 'Wrong files, authorization or transaction order at queue registration.'
    }
    if ($ProviderCase -eq 'queue failure') { throw 'Simulated scheduling failure' }
    $script:queued = $true
}

function Stop-UpdateService {
    $script:stops++
    $script:phase = 'Stopped'
    if ($script:lockLast -and $null -eq $script:heldFile) {
        # Permit reading and backup, but block writes and replacement of the final TLS file.
        $script:heldFile = [IO.File]::Open((Join-Path $destination $files[-2]),
            [IO.FileMode]::Open, [IO.FileAccess]::Read, [IO.FileShare]::Read)
        $script:lockAcquired = $true
    }
}

function Start-UpdateService {
    if ($script:updateStage -eq 'start' -and $script:approval.DevelopmentDataPath -cne $DevelopmentDataPath) {
        throw 'Profile was not registered before service startup.'
    }
    $script:starts++
    if ($script:failRestore -and $script:starts -eq 2) { throw 'Simulated restart failure during rollback.' }
    $script:phase = 'Running'
    $script:startedSnapshots += (Get-TestSnapshot $destination)
}

function Test-UpdatedService {
    $script:probes++
    $script:probeSawNew = $script:phase -eq 'Running' -and (Get-TestSnapshot $destination) -ceq $script:probeSnapshot
    if ($StaleProcess -and $probes -eq 1) { return $false }
    if ($script:failProbe) { $script:probeFailure = Get-ProbeFailure 7 }
    return ($script:probeSawNew -and !$script:failProbe)
}

function Read-TestDiagnostics {
    foreach ($line in ($script:Diagnostics.ToString() -split '\r?\n')) {
        if ($line) { ConvertFrom-Json -InputObject $line }
    }
}

function Test-HolderQueryFailure {
    # Simulate a machine where the OS query is unavailable. No query error
    # should replace the original sharing violation or affect the retry path.
    function Get-UpdateFileHolders { throw 'Simulated holder lookup failure' }
    Initialize-UpdateDiagnostics
    $script:Diagnostics = [IO.StringWriter]::new()
    try {
        try { throw [ComponentModel.Win32Exception]::new(32, 'Original file error') }
        catch { Write-UpdateEvent error -Stage inuse -Component $files[2] -Failure $_ }
        $events = @(Read-TestDiagnostics)
        if ($events.Count -ne 1 -or $events[0].message -cne 'Original file error' -or
            $events[0].code -ne 32 -or $events[0].holders -isnot [array] -or $events[0].holders.Count) {
            throw 'Lookup failure changed the original diagnostic.'
        }
    } finally {
        $script:Diagnostics.Dispose()
        $script:Diagnostics = $null
    }
    Write-Output 'PASS unavailable holder lookup'
}

function Test-Diagnostics {
    Initialize-UpdateDiagnostics
    $script:Diagnostics = [IO.StringWriter]::new()
    try {
        $message = "Mock ""error""`r`n" + [char]0x6d4b
        $output = @(
            Set-UpdateStage cleanup 'component.dll'
            try { throw [ComponentModel.Win32Exception]::new(32, $message) }
            catch { Write-UpdateEvent warning -Failure $_ }
            Write-UpdateEvent success -Stage complete -Component ''
        )
        if ($output.Count) { throw 'Diagnostics polluted the success stream.' }
        $events = @(Read-TestDiagnostics)
        if ($events.Count -ne 3 -or $events[0].kind -ne 'stage' -or $events[0].stage -ne 'cleanup' -or
            $events[1].kind -ne 'warning' -or $events[1].file -ne 'component.dll' -or
            $events[1].message -cne $message -or $events[1].code -ne 32 -or $events[1].line -le 0 -or
            $events[2].kind -ne 'success' -or $events[2].stage -ne 'complete') {
            throw 'Incorrect diagnostic events or escaped exception text.'
        }
        $script:Diagnostics.Dispose()
        if ((Get-VerifiedFrontend $fixtureRoot '') -ne $frontendDigest) { throw 'Writer failure affected verification.' }
    } finally {
        $script:Diagnostics.Dispose()
        $script:Diagnostics = $null
    }
    $reasons = @('listener check failed', 'arguments', 'probe version', 'communicate',
                 'protocol', 'running service version', 'configured port')
    for ($code = 1; $code -le $reasons.Count; $code++) {
        if ((Get-ProbeFailure $code) -notmatch $reasons[$code - 1]) { throw "Missing probe reason: $code" }
    }
    Write-Output 'PASS diagnostic stream and probe reasons'
}

function Test-ProbeDiagnostics {
    # Exercise the real retry loop in local scope. Only the simulated child
    # process below can be started and no service query or sleep is performed.
    $probe = @($ast.EndBlock.Statements | Where-Object {
        $_ -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $_.Name -eq 'Test-UpdatedService'
    })
    if ($probe.Count -ne 1) { throw 'Expected one health probe definition.' }
    foreach ($command in $probe[0].Body.FindAll({
        param($node)
        $node -is [System.Management.Automation.Language.CommandAst]
    }, $true)) {
        if ($command.GetCommandName() -notin 'Get-ServicePhase','Join-Path','Start-Process','Start-Sleep','Get-ProbeFailure') {
            throw 'Unexpected command in the service health probe.'
        }
    }
    . ([scriptblock]::Create($probe[0].Extent.Text))
    $ExpectedVersion = '5.0.0'
    function Get-ServicePhase {
        $run.Attempts++
        if ($run.Attempts -gt 1 -and $issue -eq 'NOT_RUNNING') { return 'Stopped' }
        return 'Running'
    }
    function Start-Sleep([int]$Milliseconds) {
        if ($Milliseconds -ne 250) { throw 'Unexpected probe delay.' }
    }
    function Start-Process([string]$FilePath, [string[]]$ArgumentList, [string]$WindowStyle,
                           [string]$WorkingDirectory, [switch]$PassThru, [string]$ErrorAction) {
        if ($FilePath -ne (Join-Path $fixtureRoot 'UltraDesktopService.exe') -or $WorkingDirectory -ne $fixtureRoot -or
            ($ArgumentList -join ' ') -cne '--check-update 5.0.0' -or $WindowStyle -ne 'Hidden' -or !$PassThru) {
            throw 'Unexpected health probe command.'
        }
        # A failed first attempt must never leak its exit code into a later result.
        $outcome = if ($run.Attempts -eq 1) { 'EXIT' } else { $issue }
        if ($outcome -eq 'LAUNCH') { throw [ComponentModel.Win32Exception]::new(5, 'Simulated launch failure') }
        $code = if ($outcome -eq 'EXIT') { 7 } elseif ($outcome -eq 'SUCCESS') { 0 }
        $child = [pscustomobject]@{ ExitCode = $code; HasExited = $outcome -ne 'TIMEOUT' }
        Add-Member -InputObject $child -MemberType ScriptMethod -Name WaitForExit -Value {
            param($Milliseconds)
            if ($Milliseconds -ne 3000) { throw 'Unexpected health probe timeout.' }
            return $this.HasExited
        }
        Add-Member -InputObject $child -MemberType ScriptMethod -Name Kill -Value { $this.HasExited = $true }
        Add-Member -InputObject $child -MemberType ScriptMethod -Name Dispose -Value { $run.Disposed++ }
        $run.Launched++
        return $child
    }
    Initialize-UpdateDiagnostics
    if ($script:probeIssue -cne '' -or $null -ne $script:probeExit) { throw 'Probe state not initialized.' }
    foreach ($issue in 'EXIT','NOT_RUNNING','TIMEOUT','NO_EXIT','LAUNCH','SUCCESS') {
        $run = @{ Attempts = 0; Launched = 0; Disposed = 0 }
        $success = $false
        $caught = $false
        try { $success = Test-UpdatedService }
        catch [ComponentModel.Win32Exception] {
            if ($_.Exception.NativeErrorCode -ne 5) { throw }
            $caught = $true
        }
        $expectedIssue = if ($issue -eq 'SUCCESS') { '' } else { $issue }
        $attempts = if ($issue -eq 'EXIT') { 5 } else { 2 }
        $exitCode = if ($issue -eq 'EXIT') { 7 }
        if ($success -ne ($issue -eq 'SUCCESS') -or $caught -ne ($issue -eq 'LAUNCH') -or
            $run.Attempts -ne $attempts -or $run.Launched -ne $run.Disposed -or
            $script:probeIssue -cne $expectedIssue -or $exitCode -ne $script:probeExit) {
            throw "Invalid service health result for $issue"
        }
    }
    Write-Output 'PASS service health categories, retry isolation and launch exception preservation'
}

function Test-ServiceVersions {
    function New-VersionRecord([string]$File, [string]$Product = '1.0.0') {
        $fixed = [version]$File
        return [pscustomobject]@{
            FileVersion = $File
            ProductVersion = $Product
            FileMajorPart = $fixed.Major
            FileMinorPart = $fixed.Minor
            FileBuildPart = $fixed.Build
            FilePrivatePart = [Math]::Max(0, $fixed.Revision)
        }
    }
    function Assert-VersionFailure([scriptblock]$Check, [string]$Reason) {
        try { $null = & $Check } catch {
            if ($_.Exception.Message -cne $Reason) { throw }
            return
        }
        throw "Expected rejection: $Reason"
    }

    $old = New-VersionRecord '5.0.0' '5.0.0'
    $new = New-VersionRecord '5.0.0.42'
    $candidate = Get-ServiceTechnicalVersion $new '5.0.0'
    if ($candidate -cne '5.0.0' -or (Get-ServiceTechnicalVersion $old) -cne $candidate -or
        (Get-ServiceTechnicalVersion (New-VersionRecord '5.0.0.0')) -cne $candidate) {
        throw 'The probe must receive the three-part technical version.'
    }
    Assert-ServiceUpgrade $old $candidate
    Assert-ServiceUpgrade (New-VersionRecord '5.0.0.65535') $candidate
    Assert-ServiceUpgrade (New-VersionRecord '5.9.999.77') '5.10.0'
    $noVersion = New-VersionRecord '0.0.0' ''
    $noVersion.FileVersion = ''
    Assert-ServiceUpgrade $noVersion $candidate
    $downgrade = 'Attempted service downgrade.'
    Assert-VersionFailure { Assert-ServiceUpgrade (New-VersionRecord '5.0.1.1') $candidate } $downgrade
    Assert-VersionFailure { Assert-ServiceUpgrade (New-VersionRecord '5.10.0' '5.10.0') '5.9.999' } $downgrade
    $invalid = 'Invalid service package version.'
    Assert-VersionFailure { Get-ServiceTechnicalVersion $new '1.0.0' } $invalid
    Assert-VersionFailure { Get-ServiceTechnicalVersion $new '5.0.0.42' } $invalid
    Assert-VersionFailure { Get-ServiceTechnicalVersion $noVersion } $invalid
    foreach ($text in '', '5.0.0', '5.0.0.43', '5.0.0.42.1', '5.0.0.42-beta', '1.0.0.42') {
        $new.FileVersion = $text
        Assert-VersionFailure { Get-ServiceTechnicalVersion $new } $invalid
        Assert-VersionFailure { Assert-ServiceUpgrade $new $candidate } $invalid
    }
    Write-Output 'PASS technical versions, legacy upgrades and downgrade protection'
}

function Test-LegacyProviderCompatibility {
    # A known binary without an approval record is eligible only under its original contract.
    $known = @('AEA388D162DE89980E3DDE36A9531689CFD8F702947EBF46F1C4B21A650B92F0',
               'B8989422E9C426BAF940B732695C3D804C8280B0EA0B1B7624428D75B3101C10')
    $unknown = 'f' * 64
    $otherContract = 'd' * 64
    foreach ($hash in $known) {
        if (!(Test-ProviderCompatibility $hash '')) { throw "Rejected known legacy provider $hash" }
        foreach ($record in 'damaged',"${ProviderContract}:$unknown","${otherContract}:$hash") {
            if (Test-ProviderCompatibility $hash $record) { throw 'Legacy hash bypassed an existing provider record.' }
        }
    }
    if ((Test-ProviderCompatibility $unknown '') -or (Test-ProviderCompatibility ($known[0].Substring(1)) '')) {
        throw 'Unknown or damaged provider accepted without an approval record.'
    }
    $pending = "${ProviderContract}:${unknown}:$($known[0])"
    if ((Test-ProviderCompatibility $known[0] $pending) -or !(Test-ProviderCompatibility $unknown $pending)) {
        throw 'A deferred record must authorize only the new provider after reboot.'
    }
    $ProviderContract = $otherContract
    if (Test-ProviderCompatibility $known[0] '') { throw 'Legacy provider allowed with a different contract.' }
    Write-Output 'PASS legacy provider compatibility'
}

function Test-PendingProvider([string]$ProviderPath) {
    $pending = "$ProviderPath.pending"
    $bytes = [IO.File]::ReadAllBytes($pending)
    $before = $stops
    # A repeated management invocation must not overwrite the queued source, even
    # if the original lock has been released or the pending state was damaged.
    foreach ($state in 'pending','tampered','missing','orphan') {
        if ($state -eq 'tampered') { [IO.File]::WriteAllText($pending, 'changed') }
        if ($state -eq 'missing') { [IO.File]::Delete($pending) }
        if ($state -eq 'orphan') {
            $script:queued = $false
            [IO.File]::WriteAllBytes($pending, $bytes)
        }
        Initialize-UpdateDiagnostics
        $blocked = $false
        try { Invoke-ServiceUpdate } catch { $blocked = $script:updateStage -eq 'pending' }
        if (!$blocked -or $queueAttempts -ne 1 -or $stops -ne $before -or
            (Get-TestSnapshot $destination) -cne $probeSnapshot -or $approval.ProviderBuild -ne $pendingBuild) {
            throw "Pending provider did not block a conflicting update: $state"
        }
    }
    # Simulate Windows completing the queued rename inside this temporary directory only.
    [IO.File]::Replace($pending, $ProviderPath, "$ProviderPath.previous")
    $script:probeSnapshot = $newSnapshot
    Initialize-UpdateDiagnostics
    Invoke-ServiceUpdate
    if ($rebootRequired -or $queueAttempts -ne 1 -or $stops -ne $before -or [IO.File]::Exists($pending) -or
        (Get-TestSnapshot $destination) -cne $newSnapshot -or $approval.ProviderBuild -ne "${ProviderContract}:$targetHash") {
        throw 'Reboot did not restore the normal approved state.'
    }
}

function Test-UpdateCase([string]$CaseName, [string]$InitialPhase = 'Running',
                         [switch]$Identical, [switch]$RejectProbe, [switch]$LockFile,
                         [switch]$Partial, [switch]$CheckDigest, [switch]$WrongDigest, [switch]$Legacy,
                         [switch]$StaleProcess, [switch]$LockProvider, [switch]$RejectRestore, [string]$ProviderCase) {
    $caseRoot = Join-Path $fixtureRoot $CaseName
    $script:Source = Join-Path $caseRoot 'Release files'
    $script:destination = Join-Path $caseRoot 'Installed files'
    foreach ($folder in $Source, $destination) {
        $null = [IO.Directory]::CreateDirectory((Join-Path $folder 'tls'))
        if (!$Legacy -or $folder -eq $Source) {
            $null = [IO.Directory]::CreateDirectory((Join-Path $folder 'platforms'))
        }
    }
    $script:ExpectedDigest = ''
    if ($CheckDigest -or $ProviderCase) { $script:ExpectedDigest = $approvedDigest }
    if ($WrongDigest) { $script:ExpectedDigest = 'f' + $approvedDigest.Substring(1) }
    $unchanged = @()
    for ($index = 0; $index -lt $files.Count; $index++) {
        $installedRevision = if ($Identical -or ($Partial -and $index -ne 0 -and $index -ne 4)) { 2 } else { 1 }
        if ($ProviderCase -eq 'provider only' -and $index -ne 2) { $installedRevision = 2 }
        New-TestBinary (Join-Path $Source $files[$index]) 2 $index
        if ($Legacy -and ($files[$index] -like 'platforms\*' -or $files[$index] -like 'Qt6*')) { continue }
        $installed = Join-Path $destination $files[$index]
        New-TestBinary $installed $installedRevision $index
        if ($Partial -and $installedRevision -eq 2) { $unchanged += $installed }
    }
    $sentinel = Join-Path $destination 'device authorization.bin'
    $marker = [guid]::NewGuid().ToString()
    [IO.File]::WriteAllText($sentinel, $marker)
    $original = Get-TestSnapshot $destination
    $script:newSnapshot = Get-TestSnapshot $Source
    $script:probeSnapshot = $newSnapshot
    $provider = Join-Path $destination $files[2]
    $script:providerFile = $provider
    $script:oldHash = Get-FileDigest $provider
    $script:targetHash = Get-FileDigest (Join-Path $Source $files[2])
    $script:pendingBuild = "${ProviderContract}:${targetHash}:$oldHash"
    $previousBuild = "${ProviderContract}:$oldHash"
    $script:queueAttempts = 0
    $script:queued = $false
    if ($ProviderCase) {
        # A real file lock, but no interaction with a real sign-in process.
        function Get-UpdateFileHolders([string]$Path) {
            if ($Path -ne $script:providerFile) { return }
            @{ pid = 1234; name = 'LogonUI.exe'; systemLogonUI = $ProviderCase -ne 'impostor' }
            if ($ProviderCase -eq 'mixed holders') { @{ pid = 5678; name = 'other.exe'; systemLogonUI = $false } }
        }
        if ($ProviderCase -eq 'wrong contract') { $previousBuild = ('d' * 64) + ":$oldHash" }
        if ($ProviderCase -eq 'wrong hash') { $previousBuild = "${ProviderContract}:" + ('d' * 64) }
        if ($ProviderCase -eq 'no record') { $previousBuild = '' }
        $mixed = $newSnapshot.Split('|')
        $mixed[2] = $original.Split('|')[2]
        $script:probeSnapshot = $mixed -join '|'
    }
    $DevelopmentDataPath = "$caseRoot\data\release\windows"
    $previousApproval = [pscustomobject]@{ FrontendSHA256 = ('c' * 64); ProviderBuild = $previousBuild
                                         DevelopmentDataPath = $null }
    $script:approval = $previousApproval
    $script:phase = $InitialPhase
    $script:starts = 0
    $script:stops = 0
    $script:probes = 0
    $script:startedSnapshots = @()
    $script:probeSawNew = $false
    $script:failProbe = $RejectProbe.IsPresent
    $script:failRestore = $RejectRestore.IsPresent
    $script:lockLast = $LockFile.IsPresent
    $script:heldFile = $null
    $script:lockAcquired = $false
    Initialize-UpdateDiagnostics
    $script:Diagnostics = [IO.StringWriter]::new()
    $null = Test-ReleaseFiles

    $failure = $null
    $readLocks = @()
    try {
        # A partial update must not even attempt to replace matching components.
        foreach ($path in $unchanged) {
            $readLocks += [IO.File]::Open($path, 'Open', 'Read', 'Read')
        }
        if ($LockProvider -or $ProviderCase) {
            $readLocks += [IO.File]::Open($provider, 'Open', 'Read', 'Read')
        }
        try {
            $output = @(Invoke-ServiceUpdate)
        } catch {
            $failure = $_
            # The real entry point also sees exceptions rethrown after rollback.
            Write-UpdateEvent error -Failure $_
        }
    } finally {
        foreach ($handle in $readLocks) { $handle.Dispose() }
        if ($null -ne $script:heldFile) { $script:heldFile.Dispose() }
        $events = @(Read-TestDiagnostics)
        $script:Diagnostics.Dispose()
        $script:Diagnostics = $null
    }
    $errors = @($events | Where-Object { $_.kind -eq 'error' })
    $rollbacks = @($events | Where-Object { $_.kind -eq 'rollback' })
    $incompatible = $ProviderCase -in 'wrong hash','wrong contract','no record'
    $expectRollback = $RejectProbe -or $LockFile -or $ProviderCase -in 'queue failure','approval failure'
    if ($failure) {
        if ($errors.Count -ne 1 -or !$errors[0].message -or $errors[0].line -le 0) {
            throw "Expected one detailed failure in $CaseName"
        }
        if ($WrongDigest -and $errors[0].stage -ne 'package') { throw 'Incorrect digest stage' }
        if ($LockProvider -and ($errors[0].stage -ne 'inuse' -or $errors[0].file -ne $files[2] -or
                               $errors[0].code -ne 32)) {
            throw 'Incorrect in-use component'
        }
        if ($LockFile -and ($errors[0].stage -ne 'replace' -or $errors[0].file -ne $files[-2])) {
            throw 'Incorrect replacement component'
        }
        if ($LockProvider -or $LockFile) {
            $holders = $errors[0].holders
            $self = @($holders | Where-Object { $_.pid -eq $PID })
            if ($holders -isnot [array] -or $self.Count -ne 1 -or
                $self[0].name -ne [Diagnostics.Process]::GetCurrentProcess().MainModule.ModuleName) {
                throw "Missing lock owner in $CaseName (PID $PID): $($errors[0] | ConvertTo-Json -Depth 4)"
            }
            Write-Output "PASS $CaseName identified $($self[0].name) (PID $PID)"
        }
        if ($RejectProbe -and ($errors[0].stage -ne 'health' -or $errors[0].probe -ne 7 -or
                               $errors[0].message -notlike '*configured port*')) {
            throw 'Lost the original health check failure'
        }
        if ($expectRollback) {
            $expected = if ($RejectRestore) { 'failed' } else { 'succeeded' }
            if ($rollbacks.Count -ne 1 -or $rollbacks[0].rollback -ne $expected -or
                [array]::IndexOf($events, $rollbacks[0]) -le [array]::IndexOf($events, $errors[0])) {
                throw "Incorrect rollback status or event order in $CaseName"
            }
        }
    } elseif ($output.Count -or $errors.Count -or $rollbacks.Count) {
        throw "Unexpected output or failure reported in $CaseName"
    }
    if ([IO.File]::ReadAllText($sentinel) -cne $marker) { throw "Authorization changed in $CaseName" }
    if (($failure -and $null -ne $approval.DevelopmentDataPath) -or
        (!$failure -and $approval.DevelopmentDataPath -cne $DevelopmentDataPath)) {
        throw "Wrong development data registration after $CaseName"
    }
    if ((Get-TestSnapshot $Source) -cne $newSnapshot) { throw "Source was modified in $CaseName" }
    if ($failure -and ($queued -or $rebootRequired -or [IO.File]::Exists("$provider.pending") -or
        $approval.FrontendSHA256 -ne $previousApproval.FrontendSHA256 -or $approval.ProviderBuild -ne $previousBuild -or
        $queueAttempts -ne [int]($ProviderCase -eq 'queue failure'))) {
        throw "Failed transaction left a staged provider, a queue entry or changed approval in $CaseName"
    }
    if ($LockProvider -or $incompatible -or $ProviderCase -in 'impostor','mixed holders') {
        if (!$failure -or $stops -or $starts -or $probes -or (Get-TestSnapshot $destination) -cne $original) {
            throw 'A locked provider must block the update before service stop.'
        }
        if ($incompatible -and ($errors[0].stage -ne 'compatibility' -or $errors[0].code -ne 32 -or
            $errors[0].file -ne $files[2] -or $errors[0].holders.Count -ne 1 -or
            $errors[0].holders[0].pid -ne 1234 -or $errors[0].holders[0].name -ne 'LogonUI.exe')) {
            throw "Missing compatibility failure or lock owner in $CaseName"
        }
        if ($ProviderCase -eq 'mixed holders' -and ($errors[0].stage -ne 'inuse' -or
            $errors[0].holders.Count -ne 2 -or 5678 -notin $errors[0].holders.pid)) {
            throw 'Mixed lock owners were not reported.'
        }
    } elseif ($RejectRestore) {
        if (!$failure -or !$script:rollbackFailed -or $failure.Exception.Message -notlike 'Rollback incomplete*' -or
            $rollbacks[0].message -notlike '*restart failure*' -or ![IO.Directory]::Exists($rollbacks[0].backup)) {
            throw 'Missing rollback failure or backup directory.'
        }
    } elseif ($WrongDigest) {
        if (!$failure -or $failure.Exception.Message -notlike '*differ from the approved build*') {
            throw "Expected release digest rejection in $CaseName"
        }
        if ($stops -or $starts -or $probes -or $phase -ne $InitialPhase -or
            (Get-TestSnapshot $destination) -cne $original) {
            throw "Digest rejection must not disturb the installed service in $CaseName"
        }
    } elseif ($expectRollback) {
        if (!$failure) { throw "Expected update failure in $CaseName" }
        if ($ProviderCase -eq 'queue failure' -and $failure.Exception.Message -notlike '*Simulated scheduling failure*') {
            throw $failure
        }
        if ($ProviderCase -eq 'approval failure' -and $failure.Exception.Message -notlike '*Simulated partial approval failure*') {
            throw $failure
        }
        if ($LockFile -and (!$lockAcquired -or $probes)) { throw "File lock did not block replacement in $CaseName" }
        if ($RejectProbe -and (!$probes -or !$probeSawNew)) { throw "Probe never saw the new release in $CaseName" }
        if ($phase -ne $InitialPhase -or (Get-TestSnapshot $destination) -cne $original) {
            throw "Incomplete rollback in $CaseName"
        }
        if ($Legacy -and (Test-Path -LiteralPath (Join-Path $destination 'platforms'))) {
            throw "Rollback left new plugin directory in $CaseName"
        }
        if ($InitialPhase -eq 'Running' -and (!$starts -or $startedSnapshots[-1] -cne $original)) {
            throw "Original files must be restored before restarting in $CaseName"
        }
    } elseif ($ProviderCase) {
        if ($failure) { throw $failure }
        $warnings = @($events | Where-Object { $_.kind -eq 'warning' -and $_.stage -eq 'inuse' })
        if ($warnings.Count -ne 1 -or $warnings[0].file -ne $files[2] -or
            $warnings[0].holders[0].pid -ne 1234 -or $warnings[0].holders[0].name -ne 'LogonUI.exe') {
            throw "Missing deferred provider warning in $CaseName"
        }
        if ($ProviderCase -eq 'provider only' -and ($starts -or $stops)) {
            throw 'Deferring the only changed file must not disrupt a healthy running service.'
        }
        if (!$rebootRequired -or !$queued -or $queueAttempts -ne 1 -or !$probeSawNew -or
            $phase -ne 'Running' -or (Get-TestSnapshot $destination) -cne $probeSnapshot -or
            (Get-FileDigest "$provider.pending") -ne $targetHash -or $approval.ProviderBuild -ne $pendingBuild) {
            throw "Invalid pending-reboot installation in $CaseName"
        }
        Test-PendingProvider $provider
    } else {
        if ($failure) { throw $failure }
        if ($phase -ne 'Running' -or (Get-TestSnapshot $destination) -cne $newSnapshot) {
            throw "Update did not install the complete release in $CaseName"
        }
        if ($StaleProcess) {
            if ($probes -ne 2 -or $stops -ne 1 -or $starts -ne 1) { throw 'Expected the stale process to restart once' }
        } elseif ($Identical) {
            if ($stops -or $starts -ne [int]($InitialPhase -eq 'Stopped') -or !$probeSawNew) {
                throw 'Expected the current service to be running and verified without restarting'
            }
        } elseif ($stops -ne [int]($InitialPhase -eq 'Running') -or $starts -ne 1 -or !$probeSawNew -or $startedSnapshots[0] -cne $newSnapshot) {
            throw 'Expected the updated service to start and pass verification'
        }
    }
    Write-Output "PASS $CaseName"
}

function Assert-DevelopmentRejected([scriptblock]$Attempt, [string]$Message) {
    try { $null = & $Attempt }
    catch {
        if ($_.Exception.Message -notlike $Message) { throw }
        return
    }
    throw "Expected rejection matching $Message"
}

function Test-DevelopmentApproval {
    $serviceKey = 'fixture-only'
    $values = @{}
    $types = @{}
    $key = [pscustomobject]@{ Values = $values; Types = $types }
    $key | Add-Member ScriptMethod GetValue { param($Name) return $this.Values[$Name] }
    $key | Add-Member ScriptMethod GetValueKind { param($Name) return $this.Types[$Name] }
    function Get-Item([string]$LiteralPath) {
        if ($LiteralPath -cne 'fixture-only') { throw 'Unexpected key read' }
        return $key
    }
    function New-ItemProperty($LiteralPath,$Name,$PropertyType,$Value,[switch]$Force) {
        if ($LiteralPath -cne 'fixture-only') { throw 'Unexpected key write' }
        $values[$Name] = $Value
        $types[$Name] = $PropertyType
    }
    function Remove-ItemProperty($LiteralPath,$Name) {
        if ($LiteralPath -cne 'fixture-only') { throw 'Unexpected key removal' }
        $values.Remove($Name)
        $types.Remove($Name)
    }
    function Get-VerifiedFrontend { return $frontend }
    $Source = "$fixtureRoot\custom\bin\release\windows"
    $DevelopmentDataPath = "$fixtureRoot\data\release\windows"
    & $writeApproval ('1' * 64) '' -NewService
    if ($values.DeploymentKind -cne 'Development' -or $values.DevelopmentDataPath -cne $DevelopmentDataPath -or
        $types.DevelopmentDataPath -cne 'String') { throw 'Wrong initial deployment registration' }
    foreach ($hadPath in $true,$false) {
        if (!$hadPath) { $values.Remove('DevelopmentDataPath') }
        $old = & $readApproval
        $DevelopmentDataPath = "$fixtureRoot\data\debug\windows"
        & $writeApproval ('2' * 64) ''
        if ($values.DevelopmentDataPath -cne $DevelopmentDataPath) { throw 'Update did not register new path' }
        & $restoreApproval $old
        if ($values.ContainsKey('DevelopmentDataPath') -ne $hadPath -or
            $values['DevelopmentDataPath'] -cne $old.DevelopmentDataPath -or
            $types.MigrateLegacyUserData -cne 'DWord') { throw 'Incorrect registration rollback' }
    }
    $values.DeploymentKind = 'Installed'
    Assert-DevelopmentRejected { & $writeApproval ('3' * 64) '' } 'Unexpected development service registration*'
    Assert-DevelopmentRejected { & $restoreApproval $old } 'Cannot restore an unrelated service*'
    if ($values.ContainsKey('DevelopmentDataPath')) { throw 'Installed service was modified' }
    Write-Output 'PASS development binding, rollback with and without prior REG_SZ, installed service isolation'
}

function Test-DevelopmentStorage {
    # Only visit actual files inside our fixture. Model all volume ancestors,
    # ACLs and the directory creation API without requiring an elevated token.
    $descriptors = @{}
    Initialize-DevelopmentDirectoryApi
    $drive = [IO.Path]::GetPathRoot($fixtureRoot)
    $actualVolume = $true
    function Assert-DevelopmentVolume([string]$Path) {
        if (!$actualVolume -or $Path -ne $drive) { throw 'Unexpected volume root' }
    }
    function Get-DevelopmentInstallDirectory { return "$fixtureRoot\old program" }
    $private = 'O:BAG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)'
    $public = "$private(A;OICI;GRGX;;;BU)"
    $inherited = 'O:SYG:SYD:(A;OICIID;FA;;;SY)(A;OICIID;FA;;;BA)(A;OICIID;0x1301bf;;;BU)'
    $foreign = 'O:BUG:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)'
    function Get-Acl([string]$LiteralPath) {
        $sddl = if ($descriptors.ContainsKey($LiteralPath)) { $descriptors[$LiteralPath] } else { $public }
        $descriptor = [Security.AccessControl.DirectorySecurity]::new()
        $descriptor.SetSecurityDescriptorSddlForm($sddl)
        return $descriptor
    }
    function Get-DevelopmentItem([string]$Path, [switch]$File) {
        if ($Path.StartsWith("$fixtureRoot\")) { return & $readDevelopmentItem $Path -File:$File }
        if ("$fixtureRoot\".StartsWith($Path)) { return $true }
        throw "Unexpected file lookup: $Path"
    }
    $common = "$fixtureRoot\Common"
    $store = "$common\UltraDesktop-Development-Service"
    function New-DevelopmentStoreDirectory($Path) {
        if ($Path -cne $store) { throw "Unexpected store creation at $Path" }
        $null = [IO.Directory]::CreateDirectory($Path)
        $descriptors[$Path] = $private
    }
    $project = "$fixtureRoot\source project"
    $scripts = "$project\src\unattended\windows"
    $null = [IO.Directory]::CreateDirectory($scripts)
    foreach ($cfg in 'Debug','Release') {
        $build = $cfg.ToLowerInvariant()
        $data = "$project\data\$build\windows"
        $bin = "$fixtureRoot\custom\bin\$build\windows"
        $null = [IO.Directory]::CreateDirectory($bin)
        Assert-DevelopmentDataPath $scripts $cfg $data $bin
        Assert-DevelopmentRejected { Assert-DevelopmentDataPath $scripts $cfg "$bin\Data" $bin } 'Unexpected development profile*'
        if ([IO.Directory]::Exists($data)) { throw 'Deployment created user data' }
    }
    $null = [IO.Directory]::CreateDirectory($common)
    $descriptors[$drive] = "$public(A;;0x1301bf;;;AU)"
    $actualVolume = $false
    Assert-DevelopmentRejected { Initialize-DevelopmentStore $common } 'Unexpected volume root'
    $actualVolume = $true
    Assert-DevelopmentAcl $drive -Ancestor
    foreach ($mask in '0x40','0x40000','0x80000') {
        $descriptors[$drive] = "$public(A;;$mask;;;AU)"
        Assert-DevelopmentRejected { Initialize-DevelopmentStore $common } 'Unsafe development service ACL*'
    }
    $descriptors[$drive] = "$public(A;;0x1301bf;;;AU)"
    $descriptors[$common] = $descriptors[$drive]
    Assert-DevelopmentRejected { Initialize-DevelopmentStore $common } 'Unsafe development service ACL*'
    $descriptors[$common] = "$public(A;;0x40;;;AU)"
    Assert-DevelopmentRejected { Initialize-DevelopmentStore $common } 'Unsafe development service ACL*'
    $descriptors[$common] = "$public(A;;0x12019f;;;WD)(A;;0x116;;;BU)"
    Assert-DevelopmentRejected { Assert-DevelopmentAcl $common -Ancestor } 'Unsafe development service ACL*'
    $null = New-Item -ItemType Junction -Path $store -Target $project
    try { Assert-DevelopmentRejected { Initialize-DevelopmentStore $common } 'Unexpected link*' }
    finally { [IO.Directory]::Delete($store, $false) }
    $created = Initialize-DevelopmentStore $common
    if ($created -cne $store) { throw 'Wrong storage path' }
    Undo-DevelopmentStore $created
    if ([IO.Directory]::Exists($store)) { throw 'Empty new store survived rollback' }
    $created = Initialize-DevelopmentStore $common
    $descriptors[$store] = $foreign
    Assert-DevelopmentRejected { Initialize-DevelopmentStore $common } 'Untrusted development service data owner*'
    $descriptors[$store] = $inherited
    if ($null -ne (Initialize-DevelopmentStore $common)) { throw 'Existing store journalled for deletion' }
    [IO.File]::WriteAllText("$store\unexpected", 'keep')
    Assert-DevelopmentRejected { Initialize-DevelopmentStore $common } 'Unexpected item*'
    [IO.File]::Delete("$store\unexpected")
    $identity = "$store\identity.bin"
    [IO.File]::WriteAllText($identity, 'current')
    $descriptors[$identity] = $foreign
    Assert-DevelopmentRejected { Initialize-DevelopmentStore $common } 'Untrusted development service data owner*'
    $descriptors[$identity] = $public
    $link = "$fixtureRoot\identity-link"
    $null = New-Item -ItemType HardLink -Path $link -Target $identity
    try { Assert-DevelopmentRejected { Initialize-DevelopmentStore $common } 'Unexpected file link*' }
    finally { [IO.File]::Delete($link) }
    if ($null -ne (Initialize-DevelopmentStore $common)) { throw 'Existing store journalled for deletion' }
    Undo-DevelopmentStore $created

    $destination = "$fixtureRoot\old program"
    $developerBin = "$project\bin\debug\windows"
    $null = [IO.Directory]::CreateDirectory("$developerBin\Data\service")
    [IO.File]::WriteAllText("$developerBin\Data\service\identity.bin", 'developer profile')
    Assert-DevelopmentRejected { Assert-DevelopmentLegacyStore $developerBin } 'Unexpected development service directory*'
    $legacy = "$destination\Data\service"
    $null = [IO.Directory]::CreateDirectory($legacy)
    $descriptors["$destination\Data"] = $descriptors[$legacy] = $descriptors["$legacy\identity.bin"] = $inherited
    [IO.File]::WriteAllText("$legacy\identity.bin", 'previous')
    $files = @('UltraDesktopService.exe')
    New-TestBinary "$destination\$($files[0])" 2 1
    Assert-DevelopmentRejected { Assert-DevelopmentLegacyStore $destination -RetainedOnly } 'Unexpected files*'
    $descriptors[$destination] = $inherited
    Assert-DevelopmentRejected { Assert-DevelopmentLegacyStore $destination } 'Unsafe development service ACL*'
    $descriptors[$destination] = $public
    $descriptors["$legacy\identity.bin"] = $foreign
    Assert-DevelopmentRejected { Assert-DevelopmentLegacyStore $destination } 'Untrusted development service data owner*'
    $descriptors["$legacy\identity.bin"] = $inherited
    Assert-DevelopmentLegacyStore $destination
    Remove-InstalledFiles
    Assert-DevelopmentLegacyStore $destination -RetainedOnly
    if ([IO.File]::ReadAllText("$developerBin\Data\service\identity.bin") -cne 'developer profile' -or
        [IO.File]::ReadAllText("$legacy\identity.bin") -cne 'previous' -or
        [IO.File]::ReadAllText($identity) -cne 'current') { throw 'Deployment cleanup damaged a service identity' }
    Write-Output 'PASS custom build root, machine ownership, inherited grants, links, rollback, retained development identities'
}

function Test-InstallPackage([string]$Build, [switch]$RejectDigest) {
    $files = Get-PackageFiles $Build
    $caseRoot = Join-Path $fixtureRoot "install $Build $RejectDigest"
    $Source = Join-Path $caseRoot 'source'
    $destination = Join-Path $caseRoot 'installed'
    $null = [IO.Directory]::CreateDirectory($destination)
    foreach ($file in $files) {
        $path = Join-Path $Source $file
        $null = [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($path))
        New-TestBinary $path 2 1
    }
    if ($files.Count -ne 13 -or ('platforms\qwindowsd.dll' -in $files) -ne ($Build -eq 'Debug') -or
        ('Qt6Cored.dll' -in $files) -ne ($Build -eq 'Debug')) { throw "Wrong package layout: $Build" }
    $ExpectedDigest = if ($RejectDigest) { '0' * 64 } else { '' }
    $failed = $false
    try { Copy-NewPackage } catch {
        if ($_.Exception.Message -notlike '*differ from the approved build*') { throw }
        $failed = $true
    }
    if ($failed -ne $RejectDigest.IsPresent) { throw "Unexpected approval state for $Build" }
    if ($RejectDigest) {
        if (Get-ChildItem -LiteralPath $destination -Force) { throw 'Unverified package copied' }
    } elseif ((Get-TestSnapshot $Source) -cne (Get-TestSnapshot $destination)) {
        throw "Incomplete $Build install"
    }
    Write-Output "PASS install $Build reject=$RejectDigest"
}

try {
    Test-DevelopmentApproval
    Test-DevelopmentStorage
    Test-ServiceVersions
    Test-LegacyProviderCompatibility
    Test-InstallPackage 'Debug'
    Test-InstallPackage 'Release'
    Test-InstallPackage 'Release' -RejectDigest
    $destination = $fixtureRoot
    $frontendPath = Join-Path $fixtureRoot 'UltraDesktop.exe'
    New-TestBinary $frontendPath 2 0
    $frontendDigest = Get-VerifiedFrontend $fixtureRoot ''
    if ((Get-VerifiedFrontend $fixtureRoot $frontendDigest) -ne $frontendDigest) { throw 'Frontend identity mismatch' }
    Test-Diagnostics
    Test-ProbeDiagnostics
    Test-HolderQueryFailure
    New-TestBinary $frontendPath 3 0
    $rejected = $false
    try { $null = Get-VerifiedFrontend $fixtureRoot $frontendDigest } catch {
        if ($_.Exception.Message -ne 'Unexpected frontend executable.') { throw }
        $rejected = $true
    }
    if (!$rejected) { throw 'Same-name replacement frontend must be rejected' }
    $lock = New-UpdateLock
    try {
        $blocked = $false
        try { $second = New-UpdateLock; $second.Dispose() } catch { $blocked = $true }
        if (!$blocked) { throw 'An update in progress must exclude a second updater.' }
    } finally { $lock.Dispose() }
    if (Test-Path -LiteralPath (Join-Path $destination '.update.lock')) { throw 'Update lock remained on disk' }
    Write-Output 'PASS concurrent update lock'
    Test-UpdateCase 'same files' -Identical
    Test-UpdateCase 'start stopped service' -Identical -InitialPhase Stopped
    Test-UpdateCase 'startup probe failure' -Identical -InitialPhase Stopped -RejectProbe
    Test-UpdateCase 'running process version changed' -Identical -StaleProcess
    Test-UpdateCase 'update stopped service' -InitialPhase Stopped
    Test-UpdateCase 'add missing dependencies' -Legacy -CheckDigest
    Test-UpdateCase 'rollback legacy package' -Legacy -RejectProbe
    Test-UpdateCase 'update with TLS plugins'
    Test-UpdateCase 'approved release digest' -CheckDigest
    Test-UpdateCase 'wrong release digest running' -WrongDigest
    Test-UpdateCase 'wrong release digest stopped' -WrongDigest -InitialPhase Stopped
    Test-UpdateCase 'partial service and TLS update' -Partial -CheckDigest
    Test-UpdateCase 'probe rollback running' -RejectProbe
    Test-UpdateCase 'probe rollback stopped' -InitialPhase Stopped -RejectProbe
    Test-UpdateCase 'probe rollback restart failed' -RejectProbe -RejectRestore
    Test-UpdateCase 'locked provider' -LockProvider
    Test-UpdateCase 'locked TLS plugin' -LockFile
    foreach ($scenario in 'compatible','provider only','wrong contract','wrong hash','no record','impostor',
                         'mixed holders','approval failure','queue failure') {
        Test-UpdateCase "provider $scenario" -ProviderCase $scenario
    }
    Test-UpdateCase 'provider health check failure' -ProviderCase 'compatible' -RejectProbe
} finally {
    $resolved = (Resolve-Path -LiteralPath $fixtureRoot).ProviderPath
    if ($resolved -ne (Join-Path $tempParent $fixtureName) -or
        ((Get-Item -LiteralPath $resolved -Force).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw 'Refusing to clean up an unexpected fixture path'
    }
    foreach ($entry in Get-ChildItem -LiteralPath $resolved -Force -Recurse) {
        if (($entry.Attributes -band [IO.FileAttributes]::ReparsePoint) -or
            !$entry.FullName.StartsWith($resolved + '\', [StringComparison]::OrdinalIgnoreCase)) {
            throw 'Refusing to follow links outside the fixture'
        }
    }
    Remove-Item -LiteralPath $resolved -Recurse -Force
}
