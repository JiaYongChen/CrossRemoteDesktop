[CmdletBinding()]
param(
    [Parameter(Mandatory)][ValidateSet('Deploy','Undeploy')][string]$Action,
    [Parameter(Mandatory)][ValidateSet('Debug','Release')][string]$Configuration,
    [string]$BuildPath
)
$ErrorActionPreference = 'Stop'
$root = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../..'))
$source = Join-Path $root $Configuration
$scriptFile = Join-Path $root 'windows/unattended/Manage-Unattended.ps1'
$command = @('-NoProfile', '-NonInteractive', '-File', ('"' + $scriptFile + '"'),
             '-Action', $Action, '-Source', ('"' + $source + '"'), '-Configuration', $Configuration)
if ($Action -eq 'Deploy') {
    $manifest = [IO.File]::ReadAllText((Join-Path $BuildPath 'windows/unattended/UpdateManifest.h'))
    $values = @{}
    foreach ($name in 'Digest','ProviderContract','Script') {
        if ($manifest -notmatch ('\b' + $name + '\[\] = "([a-f0-9]{64})"')) { throw "Missing $name" }
        $values[$name] = $Matches[1]
    }
    if ((Get-FileHash -LiteralPath $scriptFile).Hash -ne $values.Script) { throw 'Rebuild before deploying.' }
    $file = Get-Item -LiteralPath (Join-Path $source 'UltraDesktop.exe')
    $full = [version]$file.VersionInfo.FileVersion
    $command += @('-ExpectedVersion', $full.ToString(3), '-ExpectedDigest', $values.Digest,
        '-ExpectedFrontendDigest', (Get-FileHash -LiteralPath $file.FullName).Hash,
        '-ProviderContract', $values.ProviderContract)
}
# The explicit switches are the only build operations which can ask for elevation.
$shell = Join-Path ([Environment]::SystemDirectory) 'WindowsPowerShell\v1.0\powershell.exe'
$process = Start-Process -FilePath $shell -Verb RunAs -ArgumentList $command -Wait -PassThru -WindowStyle Hidden
if ($process.ExitCode -eq 3010) { Write-Warning 'Restart required to complete the provider update.' }
elseif ($process.ExitCode) { throw "Development $Action failed ($($process.ExitCode))" }
else { Write-Host "Development $Action completed." }