#Requires -Version 5.1
# Test helper only. Start the worker and its child processes on a dedicated
# desktop. Never switch the interactive desktop or launch an installer.
[CmdletBinding()]
param(
    [Parameter(Mandatory)][scriptblock]$ScriptBlock,
    [string[]]$ArgumentList = @(),
    [ValidateRange(1,180)][int]$TimeoutSeconds = 30
)
Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
if (!('InstallerPreviewDesktop' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using System.Text;

public static class InstallerPreviewDesktop
{
    [StructLayout(LayoutKind.Sequential, CharSet=CharSet.Unicode)]
    struct StartupInfo {
        public int cb;
        public IntPtr reserved;
        public string desktop;
        public IntPtr title;
        public int x, y, width, height, cols, rows, attributes, flags;
        public short show, cbReserved;
        public IntPtr reserved2, input, output, error;
    }
    struct ProcessInfo { public IntPtr process, thread; public uint pid, tid; }
    [DllImport("user32", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern IntPtr CreateDesktopW(string name, IntPtr device, IntPtr mode, uint flags, uint access, IntPtr security);
    [DllImport("user32")] static extern bool CloseDesktop(IntPtr desktop);
    [DllImport("kernel32", CharSet=CharSet.Unicode, SetLastError=true)]
    static extern bool CreateProcessW(string path, StringBuilder args, IntPtr processSecurity, IntPtr threadSecurity,
        bool inherit, uint flags, IntPtr env, string directory, ref StartupInfo startup, out ProcessInfo info);
    [DllImport("kernel32")] static extern uint WaitForSingleObject(IntPtr handle, uint milliseconds);
    [DllImport("kernel32")] static extern bool TerminateProcess(IntPtr process, uint exitCode);
    [DllImport("kernel32")] static extern bool GetExitCodeProcess(IntPtr process, out uint exitCode);
    [DllImport("kernel32")] static extern bool CloseHandle(IntPtr handle);

    public static uint Run(string name, string exe, string encoded, uint timeout)
    {
        var desktop = CreateDesktopW(name, IntPtr.Zero, IntPtr.Zero, 0, 0x00c3, IntPtr.Zero);
        if (desktop == IntPtr.Zero) throw new Exception("Cannot create preview desktop: " + Marshal.GetLastWin32Error());
        try {
            // CREATE_NO_WINDOW hides the console. STARTF_USESHOWWINDOW would
            // also hide the first preview page inside the isolated desktop.
            var si = new StartupInfo { cb = Marshal.SizeOf(typeof(StartupInfo)), desktop = name };
            var command = new StringBuilder("\"" + exe + "\" -NoLogo -NoProfile -NonInteractive -WindowStyle Hidden -EncodedCommand " + encoded);
            ProcessInfo pi;
            if (!CreateProcessW(exe, command, IntPtr.Zero, IntPtr.Zero, false, 0x08000000, IntPtr.Zero, null, ref si, out pi))
                throw new Exception("Cannot start preview process: " + Marshal.GetLastWin32Error());
            CloseHandle(pi.thread);
            try {
                if (WaitForSingleObject(pi.process, timeout) != 0) {
                    TerminateProcess(pi.process, 1);
                    WaitForSingleObject(pi.process, 2000);
                    throw new TimeoutException("Preview process did not finish in time.");
                }
                uint code;
                if (!GetExitCodeProcess(pi.process, out code)) throw new Exception("Cannot read preview result.");
                return code;
            } finally { CloseHandle(pi.process); }
        } finally { CloseDesktop(desktop); }
    }
}
'@
}

$name = 'ud-preview-' + [guid]::NewGuid().ToString('N')
$log = Join-Path ([IO.Path]::GetTempPath()) "$name.txt"
$exe = if ($PSVersionTable.PSEdition -eq 'Core') { "$PSHOME\pwsh.exe" } else { "$PSHOME\powershell.exe" }
# Encode only trusted test code. Quote each argument as a literal even when
# paths contain spaces, apostrophes, dollar signs or non-ASCII characters.
$literals = @($ArgumentList | ForEach-Object { "'" + $_.Replace("'","''") + "'" }) -join ','
$source = @'
$ErrorActionPreference = 'Stop'
$log = '__LOG__'
$values = @(__VALUES__)
try {
    & {
__SCRIPT__
    } @values *>&1 | Out-File -LiteralPath $log -Encoding UTF8
    exit 0
} catch {
    $_.Exception.ToString() | Out-File -LiteralPath $log -Encoding UTF8 -Append
    exit 1
}
'@
$source = $source.Replace('__LOG__', $log.Replace("'","''")).Replace('__VALUES__', $literals).Replace('__SCRIPT__', $ScriptBlock.ToString())
$encoded = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes($source))
try {
    $code = [InstallerPreviewDesktop]::Run($name, $exe, $encoded, $TimeoutSeconds * 1000)
    if ([IO.File]::Exists($log)) { Get-Content -LiteralPath $log -Encoding UTF8 }
    if ($code -ne 0) { throw "Preview process failed with exit code $code." }
} finally {
    if ([IO.File]::Exists($log)) { Remove-Item -LiteralPath $log -Force }
}
