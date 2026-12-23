#!/usr/bin/env bash
# Run with bash test/scripts/test_build_cleanup.sh on Linux or macOS (Bash 3.2+).
set -euo pipefail

fail() {
    printf 'FAIL %s\n' "$*" >&2
    exit 1
}

repository=$(cd -P -- "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)
temporary=$(cd -P -- "${TMPDIR:-/tmp}" && pwd -P)
fixture=$(mktemp -d "$temporary/ud-build-cleanup.XXXXXXXXXX")
readonly repository temporary fixture

cleanup() {
    local result=$?
    trap - EXIT
    cd -- "$temporary" || exit 1
    if [[ "${fixture%/*}" != "$temporary" || "${fixture##*/}" != ud-build-cleanup.?????????? ||
          -L "$fixture" || "$repository/" == "$fixture/"* ||
          "$(cd -P -- "$fixture" && pwd -P)" != "$fixture" ]]; then
        fail "Refusing unsafe fixture cleanup at $fixture"
    fi
    rm -rf -- "$fixture"
    exit "$result"
}
trap cleanup EXIT

cd -- "$fixture"
export TMPDIR="$fixture"
project="$fixture/source with spaces"
case "$(uname -s)" in
    Linux) platform=linux; generator='Ninja Multi-Config' ;;
    Darwin) platform=macos; generator='Xcode' ;;
    *) fail 'Expected Linux or macOS' ;;
esac
tree="$project/build/$platform"
debug="$tree/Debug"
release="$tree/Release"
debug_bin="$project/bin/debug/$platform"
release_bin="$project/bin/release/$platform"
custom="$fixture/custom build"
log="$fixture/invocation.log"
mkdir -p "$project/cmake"
cp "$repository/build.sh" "$project/"
cp "$repository/cmake/PrepareBuildTree.cmake" "$project/cmake/"
cat >"$project/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.21)
set(CMAKE_CONFIGURATION_TYPES "Debug;Release" CACHE STRING "" FORCE)
project(BuildCleanupProbe LANGUAGES NONE)
if(NOT IS_ABSOLUTE "${UD_BUILD_ROOT}" OR CMAKE_BUILD_TYPE)
    message(FATAL_ERROR "Expected the absolute build root supplied by build.sh")
endif()
cmake_path(GET CMAKE_BINARY_DIR FILENAME platform)
file(TO_CMAKE_PATH "${UD_BUILD_ROOT}" root)
if(root STREQUAL "${CMAKE_SOURCE_DIR}/build")
    set(root "${CMAKE_SOURCE_DIR}")
endif()
set(output "${root}/bin/$<LOWER_CASE:$<CONFIG>>/${platform}")
set(product "${CMAKE_BINARY_DIR}/$<CONFIG>/probe.out")
file(APPEND "${CMAKE_BINARY_DIR}/configure.log" "configured\n")
file(WRITE "${CMAKE_BINARY_DIR}/source.txt" "${CMAKE_SOURCE_DIR}")
add_custom_command(OUTPUT "${product}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${CMAKE_BINARY_DIR}/$<CONFIG>"
    COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_SOURCE_DIR}/src/keep header.h" "${product}"
    DEPENDS "${CMAKE_SOURCE_DIR}/src/keep header.h"
    VERBATIM)
add_custom_target(probe DEPENDS "${product}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${output}"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${product}" "${output}/probe.out"
    VERBATIM)
enable_testing()
add_test(NAME ProbeConfig COMMAND "${CMAKE_COMMAND}" -E compare_files "${product}" "${output}/probe.out")
CMAKE

build_probe() {
    if ! bash "$project/build.sh" --target probe "$@" >"$log" 2>&1; then
        cat "$log" >&2
        fail "Build failed ($*)"
    fi
}

reject_build() {
    if bash "$project/build.sh" --target probe "$@" >"$log" 2>&1; then
        cat "$log" >&2
        fail "Expected rejection ($*)"
    fi
}

assert_marker() {
    cmp -s "$fixture/marker" "$1" || fail "Missing or changed marker $1"
}

printf 'protected data\n' >"$fixture/marker"
protected=(Debug/config.json Release/config.json build/bin/Debug/config.json build/bin/Release/config.json
           build/debug/CMakeCache.txt build/windows/debug/cmake/CMakeCache.txt build/windows/debug/bin/Data/config.json
           "bin/debug/$platform/config.json" "bin/debug/$platform/Data/config.json"
           "bin/release/$platform/config.json" "bin/release/$platform/Data/config.json"
           "data/debug/$platform/config.json" "data/release/$platform/config.json"
           build/_archive/keep.txt distribute/windows/SHA256SUMS.txt)
for file in 'src/keep header.h' 'src/old header.h' "${protected[@]}"; do
    mkdir -p "$project/${file%/*}"
    cp "$fixture/marker" "$project/$file"
done
build_probe -B "$custom"
assert_marker "$custom/$platform/Debug/probe.out"
assert_marker "$custom/bin/debug/$platform/probe.out"
[[ ! -e "$debug_bin/probe.out" ]] || fail 'Custom build wrote to the default output'
build_probe --run-tests
assert_marker "$debug/probe.out"
assert_marker "$debug_bin/probe.out"
grep -Fq "CMAKE_GENERATOR:INTERNAL=$generator" "$tree/CMakeCache.txt" || fail "Expected $generator"
grep -Fq 'CMAKE_CONFIGURATION_TYPES:STRING=Debug;Release' "$tree/CMakeCache.txt" || fail 'Missing configuration types'
cp "$tree/configure.log" "$fixture/first-configure.log"
cp "$fixture/marker" "$tree/CMakeFiles/keep.txt"
build_probe -B build --configuration Release --skip-configure --run-tests
assert_marker "$release/probe.out"
assert_marker "$release_bin/probe.out"
build_probe --skip-configure --run-tests
cmp -s "$tree/configure.log" "$fixture/first-configure.log" || fail 'Switched configurations by reconfiguring'
printf 'PASS shared Debug/Release/Debug cache and CTest selection\n'

# Reproduce an AUTOGEN Make depfile. Use CMake's native spelling of the source path.
autogen="$tree/probe_autogen"
mkdir -p "$autogen"
escaped_source=$(sed 's/ /\\ /g' "$tree/source.txt")
{
    printf '%s\n' 'probe_autogen/timestamp: \'
    printf '  %s/src/old\\ header.h \\\n' "$escaped_source"
    printf '  %s/src/keep\\ header.h\n' "$escaped_source"
} >"$autogen/deps"
cp "$autogen/deps" "$fixture/initial-deps"
cp "$fixture/marker" "$autogen/timestamp"
cp "$autogen/deps" "$autogen/timestamp_Release.d"
cp "$fixture/marker" "$autogen/timestamp_Release"
rm -- "$debug/probe.out"
build_probe --skip-configure
assert_marker "$debug/probe.out"
cmp -s "$tree/configure.log" "$fixture/first-configure.log" || fail 'Skip configured the project'
assert_marker "$autogen/timestamp"
cmp -s "$autogen/deps" "$fixture/initial-deps" || fail 'Valid dependencies changed'

rm -- "$project/src/old header.h"
reject_build --skip-configure
grep -q 'skip-configure' "$log" || fail 'Missing stale-cache guidance'
cmp -s "$autogen/deps" "$fixture/initial-deps" || fail 'Skip modified stale dependencies'
assert_marker "$autogen/timestamp"
build_probe
[[ ! -e "$autogen/deps" && ! -e "$autogen/timestamp" ]] || fail 'Stale dependency metadata survived'
cmp -s "$autogen/timestamp_Release.d" "$fixture/initial-deps" || fail 'Debug deleted Release dependencies'
assert_marker "$autogen/timestamp_Release"
build_probe --skip-configure
reject_build --configuration Release --skip-configure
grep -q 'skip-configure' "$log" || fail 'Missing Release stale-cache guidance'
build_probe --configuration Release
[[ ! -e "$autogen/timestamp_Release.d" && ! -e "$autogen/timestamp_Release" ]] || fail 'Stale Release metadata survived'
assert_marker "$tree/CMakeFiles/keep.txt"
assert_marker "$debug/probe.out"
printf 'PASS incremental build, skip and stale AUTOGEN dependencies\n'

reject_build --rebuild --skip-configure
reject_build --rebuild --configure-only
reject_build --configuration Invalid
reject_build --generator Ninja
reject_build --generator 'Unix Makefiles'
reject_build --cmake-argument '-GNinja'
reject_build --cmake-argument '-DCMAKE_CONFIGURATION_TYPES=Release'
reject_build --cmake-argument '-DCMAKE_CXX_COMPILER:FILEPATH=other-compiler'
grep -q 'CMAKE_CXX_COMPILER.*-B' "$log" || fail 'Missing compiler change guidance'
reject_build --rebuild --build-directory "$project"
reject_build --rebuild --build-directory "$project/build/bin"
reject_build --rebuild --build-directory "$debug_bin"
reject_build --rebuild --build-directory "$debug_bin/Data"
reject_build --rebuild --build-directory "$project/data/debug"
reject_build --rebuild --build-directory "$project/build/_archive"
reject_build --rebuild --build-directory "$project/distribute/windows"
reject_build --rebuild --cmake-argument "-B$fixture/redirect"
reject_build --cmake-argument "-DUD_BUILD_ROOT=$fixture/redirect"
reject_build --cmake-argument "-DUD_PLATFORM=windows"
reject_build --cmake-argument "-DCMAKE_BUILD_TYPE=Release"
mkdir -p "$fixture/unknown/$platform"
cp "$fixture/marker" "$fixture/unknown/$platform/user.txt"
reject_build --build-directory "$fixture/unknown" --rebuild
assert_marker "$fixture/unknown/$platform/user.txt"
assert_marker "$tree/CMakeFiles/keep.txt"
printf 'PASS incompatible options, protected output and unmarked directory\n'

# A copied directory is not a symlink. Never count an MSYS copy as link coverage.
mkdir -p "$fixture/linked"
link="$fixture/linked/$platform"
if ln -s "$tree" "$link" && [[ -L "$link" ]]; then
    reject_build --build-directory "$fixture/linked" --rebuild
    [[ -L "$link" ]] || fail 'Platform link removed'
    ln -s "$release" "$tree/nested-link"
    [[ -L "$tree/nested-link" ]] || fail 'Expected a nested symbolic link'
    reject_build --rebuild
    [[ -L "$tree/nested-link" ]] || fail 'Nested link removed'
    rm -- "$tree/nested-link" "$link"
    assert_marker "$tree/CMakeFiles/keep.txt"
    printf 'PASS symbolic link protection\n'
elif [[ -n "${MSYSTEM:-}" ]]; then
    printf 'SKIP symbolic link checks (MSYS did not create a native link)\n'
else
    fail 'Cannot create a symbolic link for the protection checks'
fi

# Newer generated files survive an incremental build. Only the selected
# configuration should be restored by an explicit clean-first build.
printf 'stale Debug output\n' >"$debug/probe.out"
printf 'untouched Release output\n' >"$release/probe.out"
cp "$release/probe.out" "$fixture/release-sentinel"
cp "$tree/CMakeCache.txt" "$fixture/old-cache.txt"
build_probe --rebuild --run-tests
assert_marker "$debug/probe.out"
cmp -s "$release/probe.out" "$fixture/release-sentinel" || fail 'Release output changed'
cmp -s "$tree/CMakeCache.txt" "$fixture/old-cache.txt" || fail 'Shared cache changed'
for file in "$tree/CMakeFiles/keep.txt" "$project/src/keep header.h" \
            "$debug_bin/probe.out" "$release_bin/probe.out" "$custom/bin/debug/$platform/probe.out"; do
    assert_marker "$file"
done
for file in "${protected[@]}"; do
    assert_marker "$project/$file"
done
printf 'PASS isolated rebuild and preservation of source, user data and Release\n'
