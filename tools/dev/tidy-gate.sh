#!/bin/bash
# The `tidy` verification gate: clang-tidy over the API sources and tests, with
# the flags CMake compiles them with. Used by tools/dev/verify.sh and by CI.
# Run from the top of a source tree; needs no bootstrap. Usage: tidy-gate.sh <jobs>
set -euo pipefail
jobs=${1:?usage: tidy-gate.sh <jobs>}
die() { echo "error: $*" >&2; exit 1; }

cmake --preset tidy
cmake --build --preset tidy -j "$jobs"

shopt -s nullglob
files=(src/api/*.cc tests/api-*.cc)
[ "${#files[@]}" -gt 0 ] || die "no src/api/*.cc or tests/api-*.cc files: nothing to check with clang-tidy"
db=build/tidy/compile_commands.json
[ -s "$db" ] || die "$db is missing or empty"
# Without an entry clang-tidy guesses the flags, so every file needs one.
top=$(pwd -P)
for f in "${files[@]}"; do
  grep -qF "\"file\": \"$top/$f\"" "$db" \
    || die "$db has no entry for $f: clang-tidy would guess its compile flags"
done

printf '%s\0' "${files[@]}" | xargs -0 -n1 -P "$jobs" clang-tidy -p build/tidy \
  --checks='bugprone-*,clang-analyzer-*,cert-*,security-*,-bugprone-easily-swappable-parameters' \
  --warnings-as-errors='*' \
  || die "clang-tidy reported errors (or failed to run) for at least one of ${#files[@]} files"
