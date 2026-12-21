# 使用隔离的 Visual Studio/CMake 桩验证工具链选择和共享缓存保护，不修改真实安装。
$ErrorActionPreference = 'Stop'
$projectRoot = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$buildScript = Join-Path $projectRoot 'build.ps1'
$tempRoot = [IO.Path]::GetFullPath([IO.Path]::GetTempPath()).TrimEnd('\')
$fixtureRoot = Join-Path $tempRoot ('ud-toolchain-' + [guid]::NewGuid().ToString('N'))
$null = New-Item -ItemType Directory -Path $fixtureRoot
$global:FixtureCmake = Join-Path $fixtureRoot 'cmake.ps1'
$global:FixtureVswhere = Join-Path $fixtureRoot 'vswhere.ps1'
$global:FixtureRealCmake = (Microsoft.PowerShell.Core\Get-Command cmake -CommandType Application | Select-Object -First 1).Source
Set-Content -LiteralPath $global:FixtureCmake -Encoding UTF8 -Value @'
if ($args[0] -eq '-E') {
    ConvertTo-Json -InputObject @{ version = @{ string = $global:FixtureCmakeVersion }; generators = @($global:FixtureGenerators | ForEach-Object { @{ name = $_ } }) } -Depth 5
} elseif ($args -contains '-P') {
    # 仅构建树准备步骤使用真实 CMake，限制到当前隔离用例。
    if ($args[-1] -notlike '*PrepareBuildTree.cmake' -or
        $args -notcontains "-DUD_BUILD_ROOT=$global:FixtureCaseDirectory" -or
        $args -notcontains '-DUD_PLATFORM=windows' -or
        $args -notcontains '-DUD_CONFIG=Release') {
        throw "Unexpected CMake script arguments $args"
    }
    $global:FixturePrepareCount++
    & $global:FixtureRealCmake @args
    exit $LASTEXITCODE
} else {
    $global:FixtureConfigureArguments = @($args)
    $directoryIndex = [array]::IndexOf($args, '-B')
    $directory = $args[$directoryIndex + 1]
    $global:FixtureCachePresentAtConfigure = Test-Path -LiteralPath (Join-Path $directory 'CMakeCache.txt')
    $global:FixtureCmakeFilesPresentAtConfigure = Test-Path -LiteralPath (Join-Path $directory 'CMakeFiles')
}
exit 0
'@
Set-Content -LiteralPath $global:FixtureVswhere -Encoding UTF8 -Value @'
ConvertTo-Json -InputObject @($global:FixtureInstallations) -Depth 5
exit 0
'@

function Get-Command {
    param([string]$Name, [string]$ErrorAction)
    if ($Name -eq 'cmake') { return [pscustomobject]@{ Source = $global:FixtureCmake } }
    if ($Name -eq 'vswhere.exe') { return [pscustomobject]@{ Source = $global:FixtureVswhere } }
    Microsoft.PowerShell.Core\Get-Command @PSBoundParameters
}

function New-Installation {
    param([string]$version, [switch]$withoutCompiler)
    $installationPath = Join-Path $fixtureRoot "VS 工具 $version"
    $toolVersion = if ($version.StartsWith('16.')) { '14.29.30133' } else { '14.40.33807' }
    $metadataDirectory = Join-Path $installationPath 'VC/Auxiliary/Build'
    $compilerDirectory = Join-Path $installationPath "VC/Tools/MSVC/$toolVersion/bin/Hostx64/x64"
    $null = New-Item -ItemType Directory -Path $metadataDirectory,$compilerDirectory -Force
    Set-Content -LiteralPath (Join-Path $metadataDirectory 'Microsoft.VCToolsVersion.default.txt') -Value $toolVersion
    if (-not $withoutCompiler) { $null = New-Item -ItemType File -Path (Join-Path $compilerDirectory 'cl.exe') -Force }
    return [pscustomobject]@{ installationPath = $installationPath; installationVersion = $version }
}

$vs18 = New-Installation '18.1.100.1'
$vs17 = New-Installation '17.8.100.1'
$vs16 = New-Installation '16.11.100.1'
$global:FixtureGenerators = @('Visual Studio 18 2026','Visual Studio 17 2022','Visual Studio 16 2019','Visual Studio 12 2013','Ninja')
$global:FixtureCmakeVersion = '4.3.1'
$global:FixtureInstallations = @($vs18,$vs17,$vs16)
$caseCount = 0

function Invoke-Case {
    param(
        [string]$name,
        [hashtable]$options = @{},
        [string]$cacheGenerator,
        [string]$cachePlatform = 'x64',
        [string]$cacheInstance,
        [string]$expectedGenerator,
        [string]$expectedPlatform = 'x64',
        [string]$expectedError,
        [string]$cacheConfigs = 'Debug;Release'
    )
    $global:FixtureConfigureArguments = $null
    $caseDirectory = Join-Path $fixtureRoot $name
    $global:FixtureCaseDirectory = [IO.Path]::GetFullPath($caseDirectory)
    $global:FixturePrepareCount = 0
    $cacheDirectory = Join-Path $caseDirectory 'windows'
    $debugDirectory = Join-Path $caseDirectory 'bin/debug/windows/Data'
    $null = New-Item -ItemType Directory -Path $debugDirectory -Force
    $keepPath = Join-Path $debugDirectory 'config.json'
    Set-Content -LiteralPath $keepPath -Value 'keep-other-configuration'
    if ($cacheGenerator) {
        $null = New-Item -ItemType Directory -Path (Join-Path $cacheDirectory 'CMakeFiles') -Force
        Set-Content -LiteralPath (Join-Path $cacheDirectory 'CMakeFiles/stale.txt') -Value 'old generator state'
        # CMake 写入不含 BOM 的 UTF-8。中文实例路径在 Windows PowerShell 5.1 下也必须可读。
        [IO.File]::WriteAllLines((Join-Path $cacheDirectory 'CMakeCache.txt'), [string[]]@(
            "CMAKE_HOME_DIRECTORY:INTERNAL=$($projectRoot.Replace('\','/'))",
            "CMAKE_CACHEFILE_DIR:INTERNAL=$($cacheDirectory.Replace('\','/'))",
            'CMAKE_PROJECT_NAME:STATIC=CrossRemoteDesktop',
            "CMAKE_CONFIGURATION_TYPES:STRING=$cacheConfigs",
            "UD_BUILD_ROOT:UNINITIALIZED=$caseDirectory",
            "CMAKE_GENERATOR:INTERNAL=$cacheGenerator",
            "CMAKE_GENERATOR_PLATFORM:INTERNAL=$cachePlatform",
            "CMAKE_GENERATOR_INSTANCE:INTERNAL=$cacheInstance"
        ), [Text.UTF8Encoding]::new($false))
    }
    $parameters = @{ configuration = 'Release'; configureOnly = $true; buildDirectory = $caseDirectory }
    foreach ($key in $options.Keys) { $parameters[$key] = $options[$key] }
    $caught = $null
    try { & $buildScript @parameters *> (Join-Path $fixtureRoot "$name.log") }
    catch { $caught = $_.Exception.Message }
    if ($expectedError) {
        if (-not $caught -or $caught -notmatch $expectedError) { throw "$name expected '$expectedError', got '$caught'" }
        if ($null -ne $global:FixtureConfigureArguments) { throw "$name unexpectedly configured CMake" }
    } else {
        if ($caught) { throw "$name failed: $caught" }
        if ($global:FixturePrepareCount -ne 1) { throw "$name did not prepare the build tree exactly once" }
        $callArguments = $global:FixtureConfigureArguments
        $directoryIndex = [array]::IndexOf($callArguments, '-B')
        if ($directoryIndex -lt 0 -or $callArguments[$directoryIndex + 1] -ne $cacheDirectory) { throw "$name incorrect build tree" }
        if ($callArguments -notcontains "-DUD_BUILD_ROOT=$caseDirectory" -or
            $callArguments -match '^-D(CMAKE_BUILD_TYPE|UD_PLATFORM)(:|=)') { throw "$name incorrect configuration arguments" }
        $generatorIndex = [array]::IndexOf($callArguments, '-G')
        if ($generatorIndex -lt 0 -or $callArguments[$generatorIndex + 1] -ne $expectedGenerator) { throw "$name incorrect generator" }
        $platformIndex = [array]::IndexOf($callArguments, '-A')
        if ($platformIndex -lt 0 -or $callArguments[$platformIndex + 1] -ne $expectedPlatform) { throw "$name incorrect platform" }
        if (-not @($callArguments | Where-Object { $_ -like '-DCMAKE_GENERATOR_INSTANCE=*' }).Count) { throw "$name missing instance pin" }
        if ($cacheGenerator -and (-not $global:FixtureCachePresentAtConfigure -or
            -not $global:FixtureCmakeFilesPresentAtConfigure)) {
            throw "$name unexpectedly removed the shared cache before configure"
        }
    }
    if ($cacheGenerator -and
        (-not (Test-Path -LiteralPath (Join-Path $cacheDirectory 'CMakeCache.txt')) -or
         -not (Test-Path -LiteralPath (Join-Path $cacheDirectory 'CMakeFiles/stale.txt')))) {
        throw "$name deleted shared cache files"
    }
    if ((Get-Content -LiteralPath $keepPath -Raw).Trim() -ne 'keep-other-configuration') {
        throw "$name modified unrelated files or other configurations"
    }
    $script:caseCount++
    Write-Host "PASS $name"
}

$oldGenerator = $env:CMAKE_GENERATOR
$oldPlatform = $env:CMAKE_GENERATOR_PLATFORM
$oldInstance = $env:CMAKE_GENERATOR_INSTANCE
try {
    $env:CMAKE_GENERATOR = 'Visual Studio 12 2013'
    $env:CMAKE_GENERATOR_PLATFORM = 'Win32'
    $env:CMAKE_GENERATOR_INSTANCE = $null
    Invoke-Case 'default-newest-x64-ignores-legacy-env' -expectedGenerator 'Visual Studio 18 2026'
    Invoke-Case 'explicit-vs2022' -options @{ generator = 'Visual Studio 17 2022' } -expectedGenerator 'Visual Studio 17 2022'
    Invoke-Case 'explicit-arm64' -options @{ cMakeArgument = @('-A','ARM64') } -expectedGenerator 'Visual Studio 18 2026' -expectedPlatform 'ARM64'
    Invoke-Case 'raw-generator' -options @{ cMakeArgument = @('-G','Visual Studio 17 2022') } -expectedGenerator 'Visual Studio 17 2022'
    Invoke-Case 'reject-vs2013' -options @{ generator = 'Visual Studio 12 2013' } -expectedError 'C\+\+20'
    Invoke-Case 'reject-vs2013-cache' -cacheGenerator 'Visual Studio 12 2013' -cachePlatform 'Win32' -expectedError 'C\+\+20|-B'
    Invoke-Case 'reject-x86-cache' -cacheGenerator 'Visual Studio 17 2022' -cachePlatform 'Win32' -expectedError '-B'
    Invoke-Case 'reuse-vs2022-cache' -cacheGenerator 'Visual Studio 17 2022' -cacheInstance $vs17.installationPath -expectedGenerator 'Visual Studio 17 2022'
    Invoke-Case 'reuse-forward-slash-instance' -cacheGenerator 'Visual Studio 17 2022' -cacheInstance $vs17.installationPath.Replace('\','/') -expectedGenerator 'Visual Studio 17 2022'
    Invoke-Case 'reject-generator-change' -cacheGenerator 'Visual Studio 17 2022' -options @{ generator = 'Visual Studio 18 2026' } -expectedError '-B'
    Invoke-Case 'preserve-cache-with-skip-configure' -cacheGenerator 'Visual Studio 17 2022' -cachePlatform 'Win32' -options @{ configureOnly = $false; skipConfigure = $true } -expectedError '-B'
    Invoke-Case 'reject-uninstalled-instance' -cacheGenerator 'Visual Studio 17 2022' -cacheInstance (Join-Path $fixtureRoot 'removed-vs-instance') -expectedError 'C\+\+20|-B'
    Invoke-Case 'reject-explicit-architecture-change' -cacheGenerator 'Visual Studio 17 2022' -cacheInstance $vs17.installationPath -options @{ cMakeArgument = @('-A','ARM64') } -expectedError '-B'
    Invoke-Case 'reject-toolset-change' -cacheGenerator 'Visual Studio 17 2022' -cacheInstance $vs17.installationPath -options @{ cMakeArgument = @('-T','ClangCL') } -expectedError 'CMAKE_GENERATOR_TOOLSET.*-B'
    Invoke-Case 'reject-compiler-change' -cacheGenerator 'Visual Studio 17 2022' -cacheInstance $vs17.installationPath -options @{ cMakeArgument = @('-DCMAKE_CXX_COMPILER:FILEPATH=clang-cl.exe') } -expectedError 'CMAKE_CXX_COMPILER.*-B'
    Invoke-Case 'reject-explicit-instance-change' -cacheGenerator 'Visual Studio 17 2022' -cacheInstance (Join-Path $fixtureRoot 'removed-vs-instance') -options @{ cMakeArgument = @("-DCMAKE_GENERATOR_INSTANCE=$($vs17.installationPath)") } -expectedError '-B'
    Invoke-Case 'reject-non-vs-generator' -options @{ generator = 'Ninja' } -expectedError 'Visual Studio'
    Invoke-Case 'reject-raw-non-vs-generator' -options @{ cMakeArgument = @('-G','Ninja') } -expectedError 'Visual Studio'
    Invoke-Case 'reject-single-config-cache' -cacheGenerator 'Ninja' -expectedError 'Visual Studio|-B'
    Invoke-Case 'reject-invalid-config-set' -cacheGenerator 'Visual Studio 17 2022' -cacheInstance $vs17.installationPath -cacheConfigs 'Release' -expectedError 'CMake|Debug|-B'
    Invoke-Case 'reject-configuration-override' -options @{ cMakeArgument = @('-DCMAKE_CONFIGURATION_TYPES=Debug') } -expectedError 'cmake-argument|CONFIGURATION_TYPES'
    $global:FixtureGenerators = @('Visual Studio 17 2022')
    Invoke-Case 'fallback-if-cmake-cannot-use-newest-vs' -expectedGenerator 'Visual Studio 17 2022'
    $global:FixtureCmakeVersion = '3.29.3'
    $global:FixtureInstallations = @($vs18)
    Invoke-Case 'explain-vs2026-needs-cmake42' -expectedError 'CMake 3\.29\.3.*CMake 4\.2'
    Invoke-Case 'explain-explicit-vs2026-with-old-cmake' -options @{ generator = 'Visual Studio 18 2026' } -expectedError 'CMake 3\.29\.3.*CMake 4\.2'
    Invoke-Case 'preserve-cache-when-cmake-is-too-old' -cacheGenerator 'Visual Studio 18 2026' -cacheInstance $vs18.installationPath -expectedError 'CMake 3\.29\.3.*CMake 4\.2'
    $global:FixtureCmakeVersion = '4.3.1'
    $global:FixtureInstallations = @((New-Installation '16.10.100.1'))
    Invoke-Case 'reject-only-pre-cpp20-vs' -expectedError 'C\+\+20'
    $global:FixtureInstallations = @()
    Invoke-Case 'reject-missing-installations' -expectedError 'C\+\+20'
    Invoke-Case 'preserve-cache-without-toolchain' -cacheGenerator 'Visual Studio 17 2022' -cacheInstance $vs17.installationPath -expectedError 'C\+\+20|-B'
    $global:FixtureInstallations = @((New-Installation '17.9.100.1' -withoutCompiler))
    Invoke-Case 'reject-missing-compiler-component' -expectedError 'C\+\+20'
    $global:FixtureGenerators = @('Visual Studio 16 2019')
    $global:FixtureInstallations = @($vs16)
    Invoke-Case 'accept-vs2019-16-11' -expectedGenerator 'Visual Studio 16 2019'
    Write-Host "All $caseCount build script scenarios passed."
} finally {
    $env:CMAKE_GENERATOR = $oldGenerator
    $env:CMAKE_GENERATOR_PLATFORM = $oldPlatform
    $env:CMAKE_GENERATOR_INSTANCE = $oldInstance
    $resolved = Get-Item -LiteralPath $fixtureRoot -Force
    if ($resolved.FullName -ne $fixtureRoot -or $resolved.Parent.FullName -ne $tempRoot -or
        $resolved.Name -notmatch '^ud-toolchain-[a-f0-9]{32}$' -or
        ($resolved.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Unsafe fixture cleanup path $fixtureRoot"
    }
    Remove-Item -LiteralPath $resolved.FullName -Force -Recurse
}
