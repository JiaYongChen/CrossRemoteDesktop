<#
.SYNOPSIS
    Exercise build.ps1 against a disposable Qt AUTOMOC project with real Visual Studio builds.
.EXAMPLE
    .\test\scripts\test_build_cleanup.ps1 -QtRoot C:\Qt\6.9.3\msvc2022_64
#>
[CmdletBinding()]
param([string]$QtRoot = 'C:\Qt\6.9.3\msvc2022_64')

$ErrorActionPreference = 'Stop'
$repository = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../..')).Path
$QtRoot = (Resolve-Path -LiteralPath $QtRoot).Path
$engine = if ($PSVersionTable.PSEdition -eq 'Core') { 'pwsh.exe' } else { 'powershell.exe' }
$engine = Join-Path $PSHOME $engine
$tempRoot = [IO.Path]::GetFullPath([IO.Path]::GetTempPath()).TrimEnd('\')
$fixture = Join-Path $tempRoot ('ud-build-' + [guid]::NewGuid().ToString('N'))
$project = Join-Path $fixture 'source'
$source = Join-Path $project 'src'
$buildScript = Join-Path $project 'build.ps1'
$buildRoot = Join-Path $fixture 'custom build'
$debug = Join-Path $buildRoot 'debug'
$release = Join-Path $buildRoot 'release'
$protectedFiles = @{}
$utf8 = [Text.UTF8Encoding]::new($false)

function Protect-FixtureFile([string]$Path) {
    $file = Get-Item -LiteralPath $Path
    $protectedFiles[$file.FullName] = @($file.LastWriteTimeUtc.Ticks, (Get-FileHash -LiteralPath $Path).Hash)
}

function New-FixtureSentinel([string]$Path) {
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($Path))
    [IO.File]::WriteAllText($Path, [guid]::NewGuid().ToString(), $utf8)
    Protect-FixtureFile $Path
}

function Assert-FixtureFiles {
    foreach ($path in $protectedFiles.Keys) {
        $expected = $protectedFiles[$path]
        if (-not (Test-Path -LiteralPath $path -PathType Leaf) -or
            (Get-Item -LiteralPath $path).LastWriteTimeUtc.Ticks -ne $expected[0] -or
            (Get-FileHash -LiteralPath $path).Hash -ne $expected[1]) {
            throw "Protected file removed or changed ($path)"
        }
    }
}

function Invoke-FixtureBuild {
    param(
        [string]$Name,
        [string]$Root = $buildRoot,
        [string]$Configuration = 'Debug',
        [string[]]$Options = @(),
        [switch]$Reject,
        [switch]$RequireConfigure
    )
    # Isolate build.ps1's process status and include native stderr on both PowerShell versions.
    $commandArguments = @('-NoProfile', '-NonInteractive', '-File', $buildScript,
        '-configuration', $Configuration, '-build-directory', $Root, '-qt-root', $QtRoot) + $Options
    $PSNativeCommandUseErrorActionPreference = $false
    $ErrorActionPreference = 'Continue'
    $output = (& $engine @commandArguments 2>&1 | Out-String -Width 4096)
    $code = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
    Assert-FixtureFiles
    if ($output -match 'MSB8064') { throw "$Name emitted MSB8064. $output" }
    if ($RequireConfigure) {
        if ($code -eq 0 -or $output -notmatch 'Stale build dependencies' -or
            $output -notmatch 'skip-configure' -or $output -match 'cmake(?:\.exe)?\s+--build\b') {
            throw "$Name did not stop before the build. $output"
        }
    } elseif ($Reject) {
        if ($code -eq 0) { throw "$Name unexpectedly succeeded. $output" }
    } elseif ($code -ne 0) {
        throw "$Name failed (exit $code). $output"
    }
    Write-Host "PASS $Name (exit $code)"
}

function Find-FixtureArtifact([string]$Directory, [string]$FileName) {
    $files = @(Get-ChildItem -LiteralPath $Directory -File -Recurse -Filter $FileName)
    if ($files.Count -ne 1) {
        throw "Expected one $FileName in $Directory, got $($files.Count)"
    }
    return $files[0]
}

function Assert-FixtureDependencies([string[]]$Expected, [string[]]$Removed = @()) {
    $records = Get-ChildItem -LiteralPath (Join-Path $debug 'CMakeFiles/d') -Filter '*.AdditionalInputs' -File
    $dependencies = @(foreach ($record in $records) {
        [IO.File]::ReadAllText($record.FullName).Replace('/', '\') -split '[;\r\n]+'
    })
    foreach ($name in ($Expected + $Removed)) {
        foreach ($extension in @('h', 'cpp')) {
            $path = Join-Path $source "$name.$extension"
            if (($path -in $dependencies) -ne ($name -in $Expected)) {
                throw "Unexpected MSBuild dependency set for $path"
            }
        }
    }
}

function Write-FixtureObject([string]$Name) {
    $header = @"
#pragma once
#include <QtCore/QObject>
class $Name : public QObject {
    Q_OBJECT
public:
    int value() const;
};
"@
    $body = @"
#include "$Name.h"
int ${Name}::value() const { return 42; }
"@
    [IO.File]::WriteAllText((Join-Path $source "$Name.h"), $header, $utf8)
    [IO.File]::WriteAllText((Join-Path $source "$Name.cpp"), $body, $utf8)
}

function Assert-JunctionRejected([string]$Name, [string]$Root, [string]$Link, [string]$Target) {
    # Only junctions within the fixture and pointing to another fixture directory are used.
    [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($Link))
    $null = New-Item -ItemType Junction -Path $Link -Target $Target
    try {
        Invoke-FixtureBuild $Name -Root $Root -Options '-rebuild' -Reject
        if (-not ((Get-Item -LiteralPath $Link -Force).Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            throw "$Name replaced the junction"
        }
    } finally {
        # Directory.Delete(false) unlinks a junction without descending into its target on PS 5.1 too.
        if (Test-Path -LiteralPath $Link) {
            if ((Get-Item -LiteralPath $Link -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) {
                [IO.Directory]::Delete($Link, $false)
            }
        }
    }
}

# No caller-supplied path is used as a writable fixture or as a cleanup target.
$null = New-Item -ItemType Directory -Path $fixture
$oldTemp = $env:TEMP
$oldTmp = $env:TMP
$oldReuse = $env:MSBUILDDISABLENODEREUSE
Push-Location -LiteralPath $fixture
try {
    $env:TEMP = $fixture
    $env:TMP = $fixture
    $env:MSBUILDDISABLENODEREUSE = '1'
    [void][IO.Directory]::CreateDirectory($source)
    [void][IO.Directory]::CreateDirectory((Join-Path $project 'cmake'))
    foreach ($file in @('build.ps1', 'cmake/PrepareBuildTree.cmake')) {
        $copy = Join-Path $project $file
        Copy-Item -LiteralPath (Join-Path $repository $file) -Destination $copy
        Protect-FixtureFile $copy
    }

    $cmakeText = @'
cmake_minimum_required(VERSION 3.21)
project(BuildCleanupProbe LANGUAGES CXX)
if(NOT CMAKE_GENERATOR MATCHES "^Visual Studio ")
    message(FATAL_ERROR "Expected a Visual Studio generator")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
find_package(Qt6 6.9 REQUIRED COMPONENTS Core)
file(GLOB_RECURSE sources CONFIGURE_DEPENDS "src/*.cpp" "src/*.h")
add_executable(probe ${sources})
target_link_libraries(probe PRIVATE Qt6::Core)
set_target_properties(probe PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/$<CONFIG>")

# Some VS generators use PRE_BUILD for AUTOMOC. Exercise CMake's DEPFILE transform
# separately so the fixture always creates a real MSBuild .AdditionalInputs file.
set(stamp "probe_deps_autogen/timestamp_$<CONFIG>")
set(manifest "${CMAKE_CURRENT_BINARY_DIR}/probe_inputs_$<CONFIG>.txt")
string(REPLACE " " "\\ " dep_paths "${sources}")
string(REPLACE ";" " " dep_paths "${dep_paths}")
file(GENERATE OUTPUT "${manifest}" CONTENT "${stamp}: ${dep_paths}\n")
add_custom_command(OUTPUT "${stamp}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory probe_deps_autogen
    COMMAND "${CMAKE_COMMAND}" -E copy "${manifest}" "${stamp}.d"
    COMMAND "${CMAKE_COMMAND}" -E touch "${stamp}"
    DEPENDS "${manifest}"
    DEPFILE "${stamp}.d"
    VERBATIM)
add_custom_target(probe_deps DEPENDS "${stamp}")
add_dependencies(probe probe_deps)
'@
    $cmakeLists = Join-Path $project 'CMakeLists.txt'
    [IO.File]::WriteAllText($cmakeLists, $cmakeText, $utf8)
    Protect-FixtureFile $cmakeLists
    $stable = Join-Path $source 'stable.cpp'
    $edit = Join-Path $source 'edit.cpp'
    [IO.File]::WriteAllText($stable, 'int edit(); int main() { return edit(); }', $utf8)
    [IO.File]::WriteAllText($edit, 'int edit() { return 0; }', $utf8)
    Protect-FixtureFile $stable
    Write-FixtureObject 'Obsolete'
    Write-FixtureObject 'BeforeRename'
    foreach ($path in @('Debug/config.json', 'Release/config.json', 'src/keep.txt')) {
        New-FixtureSentinel (Join-Path $project $path)
    }
    New-FixtureSentinel (Join-Path $buildRoot 'keep.txt')

    Invoke-FixtureBuild 'first build with spaces'
    Assert-FixtureDependencies -Expected 'Obsolete','BeforeRename'
    $initial = Find-FixtureArtifact $debug 'stable.obj'
    $beforeEdit = Find-FixtureArtifact $debug 'edit.obj'
    $null = Find-FixtureArtifact $debug 'moc_Obsolete.cpp'
    $null = Find-FixtureArtifact $debug 'moc_BeforeRename.cpp'
    $cache = Join-Path $debug 'CMakeCache.txt'
    $null = Get-Item -LiteralPath (Join-Path $project 'Debug/probe.exe')
    Protect-FixtureFile $initial.FullName
    Protect-FixtureFile $beforeEdit.FullName
    Invoke-FixtureBuild 'no-op incremental build'
    Invoke-FixtureBuild 'no-op without configure' -Options '-skip-configure'

    $protectedFiles.Remove($beforeEdit.FullName)
    [IO.File]::WriteAllText($edit, 'int edit() { return 1; }', $utf8)
    Protect-FixtureFile $edit
    Invoke-FixtureBuild 'one edited translation unit'
    $afterEdit = Find-FixtureArtifact $debug 'edit.obj'
    if ($afterEdit.LastWriteTimeUtc -le $beforeEdit.LastWriteTimeUtc) {
        throw 'The modified translation unit did not rebuild'
    }
    Remove-Item -LiteralPath (Join-Path $source 'Obsolete.h'), (Join-Path $source 'Obsolete.cpp')
    Invoke-FixtureBuild 'deleted QObject header and source'
    Assert-FixtureDependencies -Expected 'BeforeRename' -Removed 'Obsolete'
    foreach ($extension in @('h', 'cpp')) {
        Rename-Item -LiteralPath (Join-Path $source "BeforeRename.$extension") -NewName "AfterRename.$extension"
    }
    Write-FixtureObject 'AfterRename'
    Protect-FixtureFile (Join-Path $source 'AfterRename.h')
    Protect-FixtureFile (Join-Path $source 'AfterRename.cpp')
    Invoke-FixtureBuild 'renamed QObject without configure' -Options '-skip-configure' -RequireConfigure
    Assert-FixtureDependencies -Expected 'BeforeRename' -Removed 'Obsolete'
    Invoke-FixtureBuild 'renamed QObject header and source'
    Assert-FixtureDependencies -Expected 'AfterRename' -Removed 'BeforeRename','Obsolete'
    $null = Find-FixtureArtifact $debug 'moc_AfterRename.cpp'
    $null = Find-FixtureArtifact $debug 'AfterRename.obj'
    if (Get-ChildItem -LiteralPath $debug -File -Recurse -Filter 'moc_*.cpp*' |
        Where-Object { $_.Name -match '^moc_(Obsolete|BeforeRename)\.cpp' }) {
        throw 'Obsolete moc source or depfile survived cleanup'
    }
    Invoke-FixtureBuild 'successful skip after refresh' -Options '-skip-configure'

    Invoke-FixtureBuild 'second configuration' -Configuration Release
    Protect-FixtureFile (Find-FixtureArtifact $release 'stable.obj').FullName
    Protect-FixtureFile (Join-Path $release 'CMakeCache.txt')
    Protect-FixtureFile (Join-Path $project 'Release/probe.exe')
    New-FixtureSentinel (Join-Path $release 'CMakeFiles/keep.txt')
    $beforeRebuild = Find-FixtureArtifact $debug 'stable.obj'
    $protectedFiles.Remove($initial.FullName)
    $staleFile = Join-Path $debug 'CMakeFiles/stale.txt'
    [IO.File]::WriteAllText($staleFile, 'remove on explicit rebuild', $utf8)
    Invoke-FixtureBuild 'rebuild only debug' -Options '-rebuild'
    $afterRebuild = Find-FixtureArtifact $debug 'stable.obj'
    if ($afterRebuild.LastWriteTimeUtc -le $beforeRebuild.LastWriteTimeUtc -or
        (Test-Path -LiteralPath $staleFile)) {
        throw 'Explicit rebuild did not refresh the current configuration'
    }

    Protect-FixtureFile $cache
    Protect-FixtureFile $afterRebuild.FullName
    Invoke-FixtureBuild 'rebuild excludes skip' -Options '-rebuild','-skip-configure' -Reject
    Invoke-FixtureBuild 'rebuild excludes configure only' -Options '-rebuild','-configure-only' -Reject
    Invoke-FixtureBuild 'protect application output' -Root $project -Options '-rebuild' -Reject
    Invoke-FixtureBuild 'protect nested output' -Root (Join-Path $project 'Release') -Options '-rebuild' -Reject
    Invoke-FixtureBuild 'reject build directory override' -Options '-rebuild','-cmake-argument','-Bother' -Reject
    Invoke-FixtureBuild 'reject list separator in path' -Root (Join-Path $fixture 'bad;path') -Options '-rebuild' -Reject

    $unknown = Join-Path $fixture 'unknown'
    New-FixtureSentinel (Join-Path $unknown 'debug/user.txt')
    Invoke-FixtureBuild 'unknown directory' -Root $unknown -Options '-rebuild' -Reject
    $foreign = Join-Path $fixture 'foreign'
    New-FixtureSentinel (Join-Path $foreign 'debug/CMakeFiles/keep.txt')
    $copyCache = Join-Path $foreign 'debug/CMakeCache.txt'
    Copy-Item -LiteralPath $cache -Destination $copyCache
    Protect-FixtureFile $copyCache
    Invoke-FixtureBuild 'relocated cache' -Root $foreign -Options '-rebuild' -Reject

    # The cache location matches this time, but it belongs to a different source directory.
    $other = Join-Path $fixture 'other'
    $otherDebug = Join-Path $other 'debug'
    New-FixtureSentinel (Join-Path $otherDebug 'CMakeFiles/keep.txt')
    $otherCache = Join-Path $otherDebug 'CMakeCache.txt'
    [string[]]$lines = foreach ($line in [IO.File]::ReadAllLines($cache)) {
        if ($line -like 'CMAKE_CACHEFILE_DIR:*') {
            'CMAKE_CACHEFILE_DIR:INTERNAL=' + $otherDebug.Replace('\','/')
        } elseif ($line -like 'CMAKE_HOME_DIRECTORY:*') {
            'CMAKE_HOME_DIRECTORY:INTERNAL=' + $source.Replace('\','/')
        } else {
            $line
        }
    }
    [IO.File]::WriteAllLines($otherCache, $lines, $utf8)
    Protect-FixtureFile $otherCache
    Invoke-FixtureBuild 'foreign source' -Root $other -Options '-rebuild' -Reject

    $aliasRoot = Join-Path $fixture 'alias'
    Assert-JunctionRejected 'configuration junction' $aliasRoot (Join-Path $aliasRoot 'debug') $debug
    Assert-JunctionRejected 'nested junction' $buildRoot (Join-Path $debug 'CMakeFiles/link') $release
    New-FixtureSentinel (Join-Path $debug 'nested/.GIT/keep.txt')
    Invoke-FixtureBuild 'nested checkout' -Options '-rebuild' -Reject
    Assert-FixtureFiles
    Write-Host 'Windows build cleanup checks passed.'
} finally {
    Pop-Location
    $env:TEMP = $oldTemp
    $env:TMP = $oldTmp
    $env:MSBUILDDISABLENODEREUSE = $oldReuse
    $resolved = (Get-Item -LiteralPath $fixture -Force)
    if ($resolved.FullName -ne [IO.Path]::GetFullPath($fixture) -or
        $resolved.Parent.FullName -ne $tempRoot -or $resolved.Name -notmatch '^ud-build-[a-f0-9]{32}$' -or
        ($resolved.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Unsafe fixture cleanup path $fixture"
    }
    Remove-Item -LiteralPath $resolved.FullName -Force -Recurse
}
