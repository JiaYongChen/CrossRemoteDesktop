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
debug="$project/build/debug"
release="$project/build/release"
log="$fixture/invocation.log"
mkdir -p "$project/cmake" "$project/src" "$project/Debug" "$project/Release"
cp "$repository/build.sh" "$project/"
cp "$repository/cmake/PrepareBuildTree.cmake" "$project/cmake/"
cat >"$project/CMakeLists.txt" <<'CMAKE'
cmake_minimum_required(VERSION 3.21)
project(BuildCleanupProbe LANGUAGES NONE)
file(APPEND "${CMAKE_BINARY_DIR}/configure.log" "configured\n")
file(WRITE "${CMAKE_BINARY_DIR}/source.txt" "${CMAKE_SOURCE_DIR}")
add_custom_target(probe
    COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_SOURCE_DIR}/src/keep header.h"
                                     "${CMAKE_BINARY_DIR}/probe.out"
    VERBATIM)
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
for file in 'src/keep header.h' 'src/old header.h' Debug/config.json Release/config.json; do
    cp "$fixture/marker" "$project/$file"
done
build_probe
assert_marker "$debug/probe.out"
cp "$debug/configure.log" "$fixture/first-configure.log"
cp "$fixture/marker" "$debug/keep.txt"
build_probe --configuration Release
assert_marker "$release/probe.out"
cp "$fixture/marker" "$release/keep.txt"
cp "$release/CMakeCache.txt" "$fixture/release-cache.txt"
cp "$release/configure.log" "$fixture/release-configure.log"

# Reproduce an AUTOGEN Make depfile. Use CMake's native spelling of the source path.
autogen="$debug/probe_autogen"
mkdir -p "$autogen"
escaped_source=$(sed 's/ /\\ /g' "$debug/source.txt")
{
    printf '%s\n' 'probe_autogen/timestamp: \'
    printf '  %s/src/old\\ header.h \\\n' "$escaped_source"
    printf '  %s/src/keep\\ header.h\n' "$escaped_source"
} >"$autogen/deps"
cp "$autogen/deps" "$fixture/initial-deps"
cp "$fixture/marker" "$autogen/timestamp"
rm -- "$debug/probe.out"
build_probe --skip-configure
assert_marker "$debug/probe.out"
cmp -s "$debug/configure.log" "$fixture/first-configure.log" || fail 'Skip configured the project'
assert_marker "$autogen/timestamp"
cmp -s "$autogen/deps" "$fixture/initial-deps" || fail 'Valid dependencies changed'

rm -- "$project/src/old header.h"
reject_build --skip-configure
grep -q 'skip-configure' "$log" || fail 'Missing stale-cache guidance'
cmp -s "$autogen/deps" "$fixture/initial-deps" || fail 'Skip modified stale dependencies'
assert_marker "$autogen/timestamp"
build_probe
[[ ! -e "$autogen/deps" && ! -e "$autogen/timestamp" ]] || fail 'Stale dependency metadata survived'
assert_marker "$debug/keep.txt"
assert_marker "$debug/probe.out"
printf 'PASS incremental build, skip and stale AUTOGEN dependencies\n'

reject_build --rebuild --skip-configure
reject_build --rebuild --configure-only
reject_build --rebuild --build-directory "$project"
reject_build --rebuild --cmake-argument "-B$fixture/redirect"
mkdir -p "$fixture/unknown/debug"
cp "$fixture/marker" "$fixture/unknown/debug/user.txt"
reject_build --build-directory "$fixture/unknown" --rebuild
assert_marker "$fixture/unknown/debug/user.txt"
assert_marker "$debug/keep.txt"
printf 'PASS incompatible options, protected output and unmarked directory\n'

# A copied directory is not a symlink. Never count an MSYS copy as link coverage.
mkdir -p "$fixture/linked"
link="$fixture/linked/debug"
if ln -s "$release" "$link" && [[ -L "$link" ]]; then
    reject_build --build-directory "$fixture/linked" --rebuild
    [[ -L "$link" ]] || fail 'Configuration link removed'
    ln -s "$release" "$debug/nested-link"
    [[ -L "$debug/nested-link" ]] || fail 'Expected a nested symbolic link'
    reject_build --rebuild
    [[ -L "$debug/nested-link" ]] || fail 'Nested link removed'
    rm -- "$debug/nested-link" "$link"
    assert_marker "$debug/keep.txt"
    printf 'PASS symbolic link protection\n'
elif [[ -n "${MSYSTEM:-}" ]]; then
    printf 'SKIP symbolic link checks (MSYS did not create a native link)\n'
else
    fail 'Cannot create a symbolic link for the protection checks'
fi

build_probe --rebuild
[[ ! -e "$debug/keep.txt" ]] || fail 'Rebuild did not replace the selected build tree'
cmp -s "$debug/configure.log" "$fixture/first-configure.log" || fail 'New tree was not configured once'
assert_marker "$debug/probe.out"
cmp -s "$release/CMakeCache.txt" "$fixture/release-cache.txt" || fail 'Release cache changed'
cmp -s "$release/configure.log" "$fixture/release-configure.log" || fail 'Release reconfigured'
for file in "$release/keep.txt" "$release/probe.out" "$project/src/keep header.h" \
            "$project/Debug/config.json" "$project/Release/config.json"; do
    assert_marker "$file"
done
printf 'PASS isolated rebuild and preservation of source, user data and Release\n'
