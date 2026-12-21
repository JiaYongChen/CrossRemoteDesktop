#Requires -Version 5.1
# Offline database construction only. No product is registered on the build host.
[CmdletBinding()]
param([Parameter(Mandatory)][string]$Stage, [Parameter(Mandatory)][string]$Actions,
      [Parameter(Mandatory)][string]$Destination)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
$work = [IO.Path]::GetDirectoryName($Destination)
$version = [Diagnostics.FileVersionInfo]::GetVersionInfo("$Stage\UltraDesktop.exe")
$releaseVersion = $version.ProductVersion
$fullVersion = $version.FileVersion
$ids = [IO.File]::ReadAllText("$PSScriptRoot\Products.h")
function Get-FamilyGuid([string]$Name) {
    if ($ids -notmatch ('\b' + $Name + '\[\] = L"(\{[A-F0-9-]{36}\})"')) { throw "Missing $Name" }
    $Matches[1]
}
$upgrade = Get-FamilyGuid 'Upgrade'
$launcher = Get-FamilyGuid 'Launcher'

function Get-StableGuid([string]$Key) {
    $sha = [Security.Cryptography.SHA256]::Create()
    try {
        $hash = $sha.ComputeHash([Text.Encoding]::UTF8.GetBytes("$upgrade/$Key"))
        [guid]::new([byte[]]$hash[0..15]).ToString('B').ToUpperInvariant()
    } finally { $sha.Dispose() }
}

# Each release/build is a major MSI upgrade in the same product family.
# Component identity is independent of file ordering and version.
$product = Get-StableGuid "product/$releaseVersion/$fullVersion"
$folders = @('TARGETDIR^^SourceDir','ProgramFiles64Folder^TARGETDIR^.',
    'INSTALLDIR^ProgramFiles64Folder^ULTRAD~1|UltraDesktop','ProgramMenuFolder^TARGETDIR^.')
$dirs = @{'' = 'INSTALLDIR'}
$components = @()
$features = @()
$files = @()
$ddf = @('.OPTION EXPLICIT','.Set Cabinet=on','.Set Compress=on','.Set CompressionType=MSZIP',
    '.Set CabinetNameTemplate=payload.cab','.Set DiskDirectoryTemplate=.','.Set MaxDiskSize=0',
    '.Set MaxCabinetSize=0','.Set MaxDiskFileCount=0')
$index = 0
foreach ($file in Get-ChildItem -LiteralPath $Stage -Recurse -File | Sort-Object FullName) {
    $relative = $file.FullName.Substring($Stage.Length + 1)
    $folder = [IO.Path]::GetDirectoryName($relative)
    if (!$dirs.ContainsKey($folder)) {
        if ($folder -notmatch '^[a-z]+$') { throw "Unexpected package directory $folder" }
        $dirs[$folder] = "dir_$folder"
        $folders += "dir_$folder^INSTALLDIR^DIR$($dirs.Count)~1|$folder"
    }
    $index++
    $id = 'F{0:D4}' -f $index
    $guid = if ($relative -eq 'uninstall.exe') { $launcher } else { Get-StableGuid "file/$($relative.ToLowerInvariant())" }
    if ($relative -eq 'UltraDesktop.exe') { $main = $id }
    $components += "C$id^$guid^$($dirs[$folder])^256^^$id"
    $features += "Main^C$id"
    $v = $file.VersionInfo
    $number = ''
    if ($v.FileVersion) { $number = "$($v.FileMajorPart).$($v.FileMinorPart).$($v.FileBuildPart).$($v.FilePrivatePart)" }
    $short = $id + $file.Extension.ToUpperInvariant()
    $files += "$id^C$id^$short|$($file.Name)^$($file.Length)^$number^^16896^$index"
    # Cabinet file names are MSI File keys. No workspace paths enter the DDF.
    [IO.File]::Copy($file.FullName, "$work\$id")
    $ddf += $id
}
[IO.File]::WriteAllLines("$work\payload.ddf",$ddf,[Text.Encoding]::ASCII)
Push-Location -LiteralPath $work
try {
    $report = & "$env:SystemRoot\System32\makecab.exe" /F payload.ddf 2>&1
    if ($LASTEXITCODE -or ![IO.File]::Exists("$work\payload.cab")) { throw "Cabinet creation failed: $report" }
} finally { Pop-Location }

function Add-Table([string]$Name, [string]$Schema, [string]$Primary, [string[]]$Rows) {
    $columns = $Schema.Split(' ')
    $lines = @((($columns | ForEach-Object { $_.Split(':')[0] }) -join [char]9),
               (($columns | ForEach-Object { $_.Split(':')[1] }) -join [char]9),
               (("$Name $Primary").Replace(' ',[char]9)))
    foreach ($row in $Rows) {
        if ($row.Split('^').Length -ne $columns.Length) { throw "Invalid $Name row $row" }
        $lines += $row.Replace('^',[char]9)
    }
    [IO.File]::WriteAllLines("$work\$Name.idt", $lines, [Text.Encoding]::GetEncoding(936))
    try { $db.Import($work, "$Name.idt") }
    catch { throw "Could not import $Name into installer: $_" }
}

function Add-Stream([string]$Table, [string]$Name, [string]$Path) {
    $view = $db.OpenView(('INSERT INTO `{0}` (`Name`, `Data`) VALUES (?, ?)' -f $Table))
    $record = $installer.CreateRecord(2)
    $record.StringData(1) = $Name
    $record.SetStream(2, $Path)
    $view.Execute($record)
    $view.Close()
}

$installer = New-Object -ComObject WindowsInstaller.Installer
$db = $installer.OpenDatabase($Destination,3)
try {
    [IO.File]::WriteAllLines("$work\page.idt", @('','',('936' + [char]9 + '_ForceCodepage')), [Text.Encoding]::ASCII)
    $db.Import($work,'page.idt')
    Add-Table Property 'Property:s72 Value:l0' Property @(
        "ProductCode^$product","UpgradeCode^$upgrade","ProductVersion^$releaseVersion",
        "UDTechnicalVersion^$fullVersion",'ProductName^UltraDesktop','ProductLanguage^2052',
        'Manufacturer^UltraDesktop','ALLUSERS^1','ARPNOMODIFY^1','REBOOT^ReallySuppress',
        'MSIRESTARTMANAGERCONTROL^Disable','INSTALLLEVEL^1',
        'SecureCustomProperties^UDRELATED;UDHIGHER;INSTALLDIR;UDERASE')
    Add-Table Directory 'Directory:s72 Directory_Parent:S72 DefaultDir:l255' Directory $folders
    Add-Table Component 'Component:s72 ComponentId:S38 Directory_:s72 Attributes:i2 Condition:S255 KeyPath:S72' Component $components
    Add-Table Feature 'Feature:s38 Feature_Parent:S38 Title:L64 Description:L255 Display:I2 Level:i2 Directory_:S72 Attributes:i2' Feature @(
        'Main^^UltraDesktop^^1^1^INSTALLDIR^0')
    Add-Table FeatureComponents 'Feature_:s38 Component_:s72' 'Feature_ Component_' $features
    Add-Table File 'File:s72 Component_:s72 FileName:l255 FileSize:i4 Version:S72 Language:S20 Attributes:I2 Sequence:i2' File $files
    Add-Table Media 'DiskId:i2 LastSequence:i2 DiskPrompt:L64 Cabinet:S255 VolumeLabel:S32 Source:S72' DiskId @(
        "1^$index^^#payload.cab^^")
    Add-Table Shortcut 'Shortcut:s72 Directory_:s72 Name:l128 Component_:s72 Target:s72 Arguments:S255 Description:L255 Hotkey:I2 Icon_:S72 IconIndex:I2 ShowCmd:I2 WkDir:S72' Shortcut @(
        "StartMenu^ProgramMenuFolder^ULTRAD~1|UltraDesktop^C$main^[#$main]^^^^^^1^INSTALLDIR")
    Add-Table Upgrade 'UpgradeCode:s38 VersionMin:S20 VersionMax:S20 Language:S255 Attributes:i4 Remove:S255 ActionProperty:s72' 'UpgradeCode VersionMin VersionMax Language Attributes' @(
        "$upgrade^^$releaseVersion^^512^^UDRELATED","$upgrade^$releaseVersion^^^2^^UDHIGHER")
    Add-Table LaunchCondition 'Condition:s255 Description:l255' Condition @(
        'VersionNT64^需要 64 位 Windows。','NOT UDHIGHER^已安装更高发布版本，不能降级。')

    Add-Table CustomAction 'Action:s72 Type:i2 Source:S72 Target:S255' Action @(
        'UDResolve^1^Actions^ResolveDirectory','UDOptions^1^Actions^ShowOptions',
        'UDLocation^51^ARPINSTALLLOCATION^[INSTALLDIR]','UDPlan^1^Actions^Plan',
        'UDRollback^3329^Actions^Rollback','UDPrepare^3073^Actions^Prepare',
        'UDRemove^3073^Actions^Apply','UDStopNew^3329^Actions^StopNew',
        'UDApply^3073^Actions^Apply','UDCommit^3585^Actions^Commit')
    $common = @('FindRelatedProducts^NOT Installed^25','LaunchConditions^^100',
        'UDResolve^NOT UPGRADINGPRODUCTCODE^200','CostInitialize^^800','FileCost^^900','CostFinalize^^1000')
    $schema = 'Action:s72 Condition:S255 Sequence:I2'
    Add-Table InstallUISequence $schema Action ($common + @('UDOptions^UILevel = 5^1100','ExecuteAction^^1300'))
    # On major upgrades the old MSI only unpublishes its components. Its
    # removal must never tear down the service that just passed verification.
    Add-Table InstallExecuteSequence $schema Action ($common + @(
        'InstallValidate^^1400','UDLocation^^1420','UDPlan^NOT UPGRADINGPRODUCTCODE^1450',
        'InstallInitialize^^1500','UDRollback^NOT UPGRADINGPRODUCTCODE^1510',
        'UDPrepare^NOT UPGRADINGPRODUCTCODE^1520','UDRemove^REMOVE="ALL" AND NOT UPGRADINGPRODUCTCODE^1530',
        'ProcessComponents^^1600','UnpublishFeatures^^1800','RemoveShortcuts^^3200',
        'RemoveFiles^^3500','InstallFiles^^4000','CreateShortcuts^^4500',
        'UDStopNew^NOT (REMOVE="ALL") AND NOT UPGRADINGPRODUCTCODE^5000',
        'UDApply^NOT (REMOVE="ALL") AND NOT UPGRADINGPRODUCTCODE^5100','UDCommit^NOT UPGRADINGPRODUCTCODE^5200',
        'RegisterUser^^6000','RegisterProduct^^6100','PublishFeatures^^6300','PublishProduct^^6400',
        'InstallExecute^^6500','RemoveExistingProducts^UDRELATED^6550','InstallFinalize^^6600'))
    Add-Table Binary 'Name:s72 Data:v0' Name @()
    Add-Stream Binary Actions $Actions
    Add-Stream _Streams payload.cab "$work\payload.cab"
    $summary = $db.SummaryInformation(20)
    $summary.Property(1) = 936
    $summary.Property(2) = 'Installation Database'
    $summary.Property(3) = 'UltraDesktop'
    $summary.Property(4) = 'UltraDesktop'
    $summary.Property(5) = 'Installer'
    $summary.Property(7) = 'x64;2052'
    $summary.Property(9) = [guid]::NewGuid().ToString('B').ToUpperInvariant()
    $summary.Property(14) = 500
    $summary.Property(15) = 2
    $summary.Property(18) = 'UltraDesktop'
    $summary.Persist()
    $db.Commit()
} finally {
    if (Get-Variable summary -Scope Local -ErrorAction SilentlyContinue) {
        [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($summary)
    }
    [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($db)
    [void][Runtime.InteropServices.Marshal]::FinalReleaseComObject($installer)
}
