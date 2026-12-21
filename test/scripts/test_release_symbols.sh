#!/usr/bin/env bash
# Run after building the Release configuration. The argument is the platform tree.
set -euo pipefail
export LC_ALL=C

fail() { printf 'FAIL %s\n' "$*" >&2; exit 1; }
case "$(uname -s)" in
    Linux) platform=linux ;;
    Darwin) platform=macos ;;
    *) fail "Use test_release_symbols.ps1 on Windows" ;;
esac
repo=$(cd -P -- "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
tree=$(cd -P -- "${1:-$repo/build/$platform}" && pwd)
[[ ${tree##*/} == "$platform" && -f "$tree/CMakeCache.txt" ]] || fail "Expected a $platform build tree"
root=${tree%/*}
if [[ "$root" == "$repo/build" ]]; then root=$repo; fi
bin="$root/bin/release/$platform"
symbols="$tree/symbols/release/CrossRemoteDesktop"

if [[ "$platform" == linux ]]; then
    program="$bin/UltraDesktop"
    debug="$symbols/UltraDesktop.debug"
    build_id() { readelf -n "$1" | awk '/Build ID:/ {print $3}'; }
    id=$(build_id "$program")
    [[ -n "$id" && "$id" == "$(build_id "$debug")" ]] || fail "ELF build ID mismatch"
    link=$(readelf --string-dump=.gnu_debuglink "$program")
    [[ "$link" == *"UltraDesktop.debug"* ]] || fail "Missing debug link"
    sections=$(readelf -SW "$debug")
    [[ "$sections" == *".debug_info "* ]] || fail "Missing debug information"
    sections=$(readelf -SW "$program")
    [[ "$sections" != *".debug_info "* ]] || fail "Debug information left in application"
else
    program="$bin/UltraDesktop.app/Contents/MacOS/UltraDesktop"
    debug="$symbols/UltraDesktop.app.dSYM/Contents/Resources/DWARF/UltraDesktop"
    uuids() { xcrun dwarfdump --uuid "$1" | awk '/^UUID:/ {print $2, $3}' | sort; }
    id=$(uuids "$program")
    [[ -n "$id" && "$id" == "$(uuids "$debug")" ]] || fail "dSYM UUID mismatch"
    xcrun dwarfdump --verify "$debug"
fi
printf 'Verified %s with %s\n' "$program" "$debug"
