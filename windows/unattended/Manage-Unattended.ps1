#Requires -Version 5.1
[CmdletBinding()]
param(
    [ValidateSet('Check', 'Install', 'Uninstall')]
    [string]$Action = 'Check',
    [string]$Source = (Join-Path $PSScriptRoot '..\..\Release')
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
$files = @(
    'UltraDesktopService.exe', 'UltraDesktopAgent.exe',
    'UltraDesktopCredentialProvider.dll', 'Qt6Core.dll', 'Qt6Gui.dll', 'Qt6Network.dll',
    'libcrypto-3-x64.dll', 'libssl-3-x64.dll', 'turbojpeg.dll',
    'tls\qopensslbackend.dll', 'tls\qcertonlybackend.dll', 'tls\qschannelbackend.dll'
)
function Assert-LocalItem([string]$Path) {
    $item = Get-Item -LiteralPath $Path -Force
    if ($item.Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw "Unexpected link at $Path"
    }
}
function Test-ReleaseFiles {
    $script:Source = (Resolve-Path -LiteralPath $Source).ProviderPath
    Assert-LocalItem $Source
    Assert-LocalItem (Join-Path $Source 'tls')
    foreach ($file in $files) {
        $path = Join-Path $Source $file
        Assert-LocalItem $path
        $reader = [IO.BinaryReader]::new([IO.File]::OpenRead($path))
        try {
            if ($reader.ReadUInt16() -ne 0x5a4d) { throw "Invalid binary $file" }
            $reader.BaseStream.Position = 60
            $reader.BaseStream.Position = $reader.ReadUInt32()
            if ($reader.ReadUInt32() -ne 0x4550 -or $reader.ReadUInt16() -ne 0x8664) {
                throw "Expected an x64 Release binary for $file"
            }
        } finally { $reader.Dispose() }
    }
    Write-Output "Checked $($files.Count) x64 files in $Source"
}
function Remove-InstalledFiles {
    foreach ($file in $files) {
        $path = Join-Path $destination $file
        if (Test-Path -LiteralPath $path -PathType Leaf) {
            Assert-LocalItem $path
            Remove-Item -LiteralPath $path -Force
        }
    }
    foreach ($directory in @((Join-Path $destination 'tls'), $destination)) {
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

if ($Action -ne 'Uninstall') { Test-ReleaseFiles }
if ($Action -eq 'Check') { return }
$principal = [Security.Principal.WindowsPrincipal]::new([Security.Principal.WindowsIdentity]::GetCurrent())
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'Installation and removal require an elevated x64 console.'
}

if ($Action -eq 'Install') {
    foreach ($path in @($serviceKey, $providerKey, $classKey, $destination)) {
        if (Test-Path -LiteralPath $path) { throw "Already present, refusing to overwrite $path" }
    }
    if ((Test-Path -LiteralPath $bindingKey) -and
        $null -ne (Get-Item -LiteralPath $bindingKey).GetValue('Binding1')) {
        throw 'An old binding exists. Refusing to reactivate it.'
    }
    $createdService = $false
    $createdRegistration = $false
    New-Item -Path $destination -ItemType Directory | Out-Null
    try {
        New-Item -Path (Join-Path $destination 'tls') -ItemType Directory | Out-Null
        foreach ($file in $files) {
            Copy-Item -LiteralPath (Join-Path $Source $file) -Destination (Join-Path $destination $file)
        }
        New-Service -Name $serviceName -BinaryPathName $executable -StartupType Automatic -DisplayName 'UltraDesktop unattended access' | Out-Null
        $createdService = $true
        Start-Service -Name $serviceName
        $createdRegistration = $true
        New-Item -Path $classKey | Out-Null
        New-Item -Path $serverKey -Value $providerFile | Out-Null
        New-ItemProperty -LiteralPath $serverKey -Name ThreadingModel -PropertyType String -Value Apartment | Out-Null
        New-Item -Path $providerKey -Value 'UltraDesktop' | Out-Null
        Write-Output 'Installed. Start UltraDesktop to configure access.'
    } catch {
        if ($createdRegistration) { Remove-ProviderRegistration }
        if ($createdService) { Remove-LocalService }
        Remove-InstalledFiles
        throw
    }
    return
}

if (Test-Path -LiteralPath $destination) {
    Assert-LocalItem $destination
    $tls = Join-Path $destination 'tls'
    if (Test-Path -LiteralPath $tls) { Assert-LocalItem $tls }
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
