#!/bin/bash
# The Alpine (musl) gate: builds and tests the CMake presets `static` and
# `modules`, installs the static build and builds an external project against
# it. Run by tools/dev/verify-alpine.sh inside the Alpine builder image, in a
# copy of the tree that was not bootstrapped. Usage: alpine-gate.sh <jobs>
set -euo pipefail
jobs=$1
die() { echo "error: $*" >&2; exit 1; }

# The tests that skip themselves (exit status 77), as in cmake-gate.sh: the
# live network tests, and module1 when no module is built.
skips_common="ftp-cls-l ftp-list http-get lftp-https-get"

# check_musl <program>: it must be a musl program (not one that runs through a
# glibc compatibility layer).
check_musl() {
  local out
  [ -x "$1" ] || die "$1 is missing or not executable"
  out=$(readelf -l "$1" 2>&1) || die "readelf failed on $1: $out"
  case "$out" in
    *'program interpreter: /lib/ld-musl-'*) ;;
    *) die "$1 does not use the musl program interpreter" ;;
  esac
  out=$(ldd "$1" 2>&1) || die "ldd failed on $1: $out"
  case "$out" in *ld-musl-*) ;; *) die "ldd of $1 does not show musl: $out" ;; esac
  case "$out" in
    *libc.so.6*|*ld-linux*) die "$1 loads glibc: $out" ;;
  esac
}

# run_tests <preset> <total> <skipped test names, sorted>: as in cmake-gate.sh.
run_tests() {
  local name=$1 want_total=$2 want_skips=$3 total skips
  ctest --preset "$name" -N > "ctest-N-$name.txt" 2>&1 \
    || { cat "ctest-N-$name.txt"; die "$name: 'ctest -N' failed, so the tests cannot be counted"; }
  total=$(sed -n 's/^Total Tests: //p' "ctest-N-$name.txt")
  [ "$total" = "$want_total" ] || die "$name: $total tests, expected $want_total"
  ctest --preset "$name" -j "$jobs" > "ctest-$name.txt" 2>&1 \
    || { cat "ctest-$name.txt"; die "$name: ctest failed"; }
  cat "ctest-$name.txt"
  # What a test leaves out because musl lacks a charset (never on glibc).
  [ -f "build/$name/Testing/Temporary/LastTest.log" ] || die "$name: ctest left no log"
  grep '^left out' "build/$name/Testing/Temporary/LastTest.log" || true
  grep -q "tests passed, 0 tests failed out of $want_total\$" "ctest-$name.txt" \
    || die "$name: ctest did not report 0 failed tests out of $want_total"
  skips=$(sed -n 's/^[[:space:]]*[0-9][0-9]* - \(.*\) (Skipped)$/\1/p' "ctest-$name.txt" | sort | tr '\n' ' ')
  skips=${skips% }
  [ "$skips" = "$want_skips" ] || die "$name: skipped tests are '$skips', expected '$want_skips'"
}

for p in static modules; do
  cmake --preset "$p"
  cmake --build --preset "$p" -j "$jobs"
  check_musl "build/$p/src/lftp"
  if [ "$p" = static ]; then
    run_tests "$p" 27 "$skips_common module1"
  else
    run_tests "$p" 27 "$skips_common"
  fi
done

# The installed package, used by an external project.
cmake --install build/static --prefix "$PWD/pfx"
cmake -S tests/cmake-consumer -B build/consumer -G Ninja -DCMAKE_PREFIX_PATH="$PWD/pfx" \
  -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF
grep -q "^lftp_DIR:PATH=$PWD/pfx/" build/consumer/CMakeCache.txt \
  || die "the consumer did not find lftp in $PWD/pfx"
cmake --build build/consumer -j "$jobs"
check_musl build/consumer/consumer
build/consumer/consumer || die "the consumer exited with status $?"
