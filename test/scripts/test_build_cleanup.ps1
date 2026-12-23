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
$tree = Join-Path $buildRoot 'windows'
$debug = Join-Path $tree 'probe.dir/Debug'
$release = Join-Path $tree 'probe.dir/Release'
$debugBin = Join-Path $buildRoot 'bin/debug/windows'
$releaseBin = Join-Path $buildRoot 'bin/release/windows'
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
    if ($output -match 'MSB8064|MSB8029') { throw "$Name emitted $($Matches[0]). $output" }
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
    $records = Get-ChildItem -LiteralPath (Join-Path $tree 'CMakeFiles/d') -Filter '*.AdditionalInputs' -File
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
    # MSBuild disables reliable incremental tracking when outputs are inside TEMP.
    $env:TEMP = [IO.Directory]::CreateDirectory((Join-Path $fixture 'process-temp')).FullName
    $env:TMP = $env:TEMP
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
set(CMAKE_CONFIGURATION_TYPES "Debug;Release" CACHE STRING "" FORCE)
project(BuildCleanupProbe LANGUAGES CXX)
if(NOT CMAKE_GENERATOR MATCHES "^Visual Studio " OR CMAKE_BUILD_TYPE)
    message(FATAL_ERROR "Expected a Visual Studio generator")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
find_package(Qt6 6.9 REQUIRED COMPONENTS Core)
file(GLOB_RECURSE sources CONFIGURE_DEPENDS "src/*.cpp" "src/*.h")
add_executable(probe ${sources})
target_link_libraries(probe PRIVATE Qt6::Core)
if(NOT IS_ABSOLUTE "${UD_BUILD_ROOT}")
    message(FATAL_ERROR "Expected the absolute build root supplied by build.ps1")
endif()
file(TO_CMAKE_PATH "${UD_BUILD_ROOT}" output_root)
if(output_root STREQUAL "${CMAKE_SOURCE_DIR}/build")
    set(output_root "${CMAKE_SOURCE_DIR}")
endif()
set_target_properties(probe PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${output_root}/bin/$<LOWER_CASE:$<CONFIG>>/windows")
enable_testing()
add_test(NAME FixtureConfigTest COMMAND "${CMAKE_COMMAND}" -E compare_files
    "$<TARGET_FILE:probe>" "${output_root}/bin/$<LOWER_CASE:$<CONFIG>>/windows/probe.exe")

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
    foreach ($path in @('Debug/config.json', 'Release/config.json', 'src/keep.txt',
                        'bin/debug/windows/Data/config.json', 'bin/release/windows/Data/config.json',
                        'data/debug/windows/config.json', 'data/release/windows/identity.bin',
                        'build/_archive/keep.txt', 'distribute/windows/SHA256SUMS.txt')) {
        New-FixtureSentinel (Join-Path $project $path)
    }
    foreach ($directory in @($debugBin, $releaseBin)) {
        New-FixtureSentinel (Join-Path $directory 'config.json')
        New-FixtureSentinel (Join-Path $directory 'Data/config.json')
    }
    foreach ($path in @('linux/CMakeCache.txt', 'bin/debug/macos/Data/config.json',
                        'bin/debug/config.json', 'debug/CMakeCache.txt', 'keep.txt')) {
        New-FixtureSentinel (Join-Path $buildRoot $path)
    }

    Invoke-FixtureBuild 'first build with spaces' -Options '-run-tests','-test-regex','^FixtureConfigTest$'
    Assert-FixtureDependencies -Expected 'Obsolete','BeforeRename'
    $initial = Find-FixtureArtifact $debug 'stable.obj'
    $beforeEdit = Find-FixtureArtifact $debug 'edit.obj'
    $autogen = Join-Path $tree 'probe_autogen/include_Debug'
    $null = Find-FixtureArtifact $autogen 'moc_Obsolete.cpp'
    $null = Find-FixtureArtifact $autogen 'moc_BeforeRename.cpp'
    $cache = Join-Path $tree 'CMakeCache.txt'
    if (!([IO.File]::ReadAllLines($cache) -contains 'CMAKE_CONFIGURATION_TYPES:STRING=Debug;Release')) {
        throw 'Expected a single multi-config cache'
    }
    New-FixtureSentinel (Join-Path $tree 'CMakeFiles/keep.txt')
    $null = Get-Item -LiteralPath (Join-Path $debugBin 'probe.exe')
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
    $null = Find-FixtureArtifact $autogen 'moc_AfterRename.cpp'
    $null = Find-FixtureArtifact $debug 'AfterRename.obj'
    if (Get-ChildItem -LiteralPath $autogen -File -Recurse -Filter 'moc_*.cpp*' |
        Where-Object { $_.Name -match '^moc_(Obsolete|BeforeRename)\.cpp' }) {
        throw 'Obsolete moc source or depfile survived cleanup'
    }
    Invoke-FixtureBuild 'successful skip after refresh' -Options '-skip-configure'

    Invoke-FixtureBuild 'Release reuses Debug cache' -Configuration Release -Options '-skip-configure','-run-tests','-test-regex','^FixtureConfigTest$'
    Protect-FixtureFile (Find-FixtureArtifact $release 'stable.obj').FullName
    Protect-FixtureFile (Join-Path $releaseBin 'probe.exe')
    Invoke-FixtureBuild 'back to Debug without reconfiguration' -Options '-skip-configure'
    $beforeRebuild = Find-FixtureArtifact $debug 'stable.obj'
    $protectedFiles.Remove($initial.FullName)
    Invoke-FixtureBuild 'rebuild only debug' -Options '-rebuild'
    $afterRebuild = Find-FixtureArtifact $debug 'stable.obj'
    if ($afterRebuild.LastWriteTimeUtc -le $beforeRebuild.LastWriteTimeUtc) {
        throw 'Explicit rebuild did not refresh the current configuration'
    }
    $null = Get-Item -LiteralPath (Join-Path $debugBin 'probe.exe')
    if ((Test-Path -LiteralPath (Join-Path $project 'Debug/probe.exe')) -or
        (Test-Path -LiteralPath (Join-Path $project 'Release/probe.exe')) -or
        (Test-Path -LiteralPath (Join-Path $buildRoot 'bin/Debug/probe.exe')) -or
        (Test-Path -LiteralPath (Join-Path $buildRoot 'bin/Release/probe.exe'))) {
        throw 'Generated a program in the legacy output directory'
    }

    Protect-FixtureFile $cache
    Protect-FixtureFile $afterRebuild.FullName
    Invoke-FixtureBuild 'reject unknown configuration' -Configuration Invalid -Reject
    Invoke-FixtureBuild 'reject single-config generator' -Options '-generator','Ninja' -Reject
    Invoke-FixtureBuild 'reject non-VS multi-config generator' -Options '-generator','Ninja Multi-Config' -Reject
    Invoke-FixtureBuild 'rebuild excludes skip' -Options '-rebuild','-skip-configure' -Reject
    Invoke-FixtureBuild 'rebuild excludes configure only' -Options '-rebuild','-configure-only' -Reject
    Invoke-FixtureBuild 'protect application output' -Root $project -Options '-rebuild' -Reject
    Invoke-FixtureBuild 'protect nested output' -Root (Join-Path $project 'Release') -Options '-rebuild' -Reject
    Invoke-FixtureBuild 'protect legacy bin' -Root (Join-Path $project 'build/bin') -Options '-rebuild' -Reject
    Invoke-FixtureBuild 'protect default bin' -Root (Join-Path $project 'bin/debug/windows') -Options '-rebuild' -Reject
    Invoke-FixtureBuild 'protect custom bin' -Root $debugBin -Options '-rebuild' -Reject
    Invoke-FixtureBuild 'protect nested application data' -Root (Join-Path $debugBin 'Data') -Options '-rebuild' -Reject
    Invoke-FixtureBuild 'protect project data' -Root (Join-Path $project 'data/debug') -Options '-rebuild' -Reject
    Invoke-FixtureBuild 'protect archived data' -Root (Join-Path $project 'build/_archive') -Options '-rebuild' -Reject
    Invoke-FixtureBuild 'protect distribution' -Root (Join-Path $project 'distribute/windows') -Options '-rebuild' -Reject
    Invoke-FixtureBuild 'reject build directory override' -Options '-rebuild','-cmake-argument','-Bother' -Reject
    Invoke-FixtureBuild 'reject output root override' -Options '-cmake-argument',"-DUD_BUILD_ROOT=$fixture/redirect" -Reject
    Invoke-FixtureBuild 'reject platform override' -Options '-cmake-argument','-DUD_PLATFORM=linux' -Reject
    Invoke-FixtureBuild 'reject configuration override' -Options '-cmake-argument','-DCMAKE_BUILD_TYPE=Release' -Reject
    Invoke-FixtureBuild 'reject config list override' -Options '-cmake-argument','-DCMAKE_CONFIGURATION_TYPES=Debug' -Reject
    Invoke-FixtureBuild 'reject list separator in path' -Root (Join-Path $fixture 'bad;path') -Options '-rebuild' -Reject

    $unknown = Join-Path $fixture 'unknown'
    New-FixtureSentinel (Join-Path $unknown 'windows/user.txt')
    Invoke-FixtureBuild 'unknown directory' -Root $unknown -Options '-rebuild' -Reject
    $foreign = Join-Path $fixture 'foreign'
    New-FixtureSentinel (Join-Path $foreign 'windows/CMakeFiles/keep.txt')
    $copyCache = Join-Path $foreign 'windows/CMakeCache.txt'
    Copy-Item -LiteralPath $cache -Destination $copyCache
    Protect-FixtureFile $copyCache
    Invoke-FixtureBuild 'relocated cache' -Root $foreign -Options '-rebuild' -Reject

    # The cache location matches this time, but it belongs to a different source directory.
    $other = Join-Path $fixture 'other'
    $otherTree = Join-Path $other 'windows'
    New-FixtureSentinel (Join-Path $otherTree 'CMakeFiles/keep.txt')
    $otherCache = Join-Path $otherTree 'CMakeCache.txt'
    [string[]]$lines = foreach ($line in [IO.File]::ReadAllLines($cache)) {
        if ($line -like 'CMAKE_CACHEFILE_DIR:*') {
            'CMAKE_CACHEFILE_DIR:INTERNAL=' + $otherTree.Replace('\','/')
        } elseif ($line -like 'UD_BUILD_ROOT:*') {
            'UD_BUILD_ROOT:UNINITIALIZED=' + $other.Replace('\','/')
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
    Assert-JunctionRejected 'platform junction' $aliasRoot (Join-Path $aliasRoot 'windows') $tree
    Assert-JunctionRejected 'bin junction' $aliasRoot (Join-Path $aliasRoot 'bin') (Join-Path $buildRoot 'bin')
    Assert-JunctionRejected 'configuration junction' $aliasRoot (Join-Path $aliasRoot 'bin/debug') (Join-Path $buildRoot 'bin/debug')
    Assert-JunctionRejected 'output junction' $aliasRoot (Join-Path $aliasRoot 'bin/debug/windows') $debugBin
    Assert-JunctionRejected 'nested junction' $buildRoot (Join-Path $tree 'CMakeFiles/link') $release
    New-FixtureSentinel (Join-Path $tree 'nested/.GIT/keep.txt')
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
