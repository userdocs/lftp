#!/bin/bash
# The `cmake` verification gate: builds with CMake and compares the result
# with the Autotools build. Run by tools/dev/verify.sh inside the builder
# image, in a bootstrapped copy of the tree. Usage: cmake-gate.sh <jobs>
set -euo pipefail
jobs=$1
die() { echo "error: $*" >&2; exit 1; }

# The tests that skip themselves (exit status 77) in a build with live network
# tests missing. module1 skips only when no module is built.
skips_common="ftp-cls-l ftp-list http-get lftp-https-get"

# build_variant <name> <cmake option>...: configure and build build/<name>.
build_variant() {
  local name=$1; shift
  cmake -S . -B "build/$name" -G Ninja "$@"
  cmake --build "build/$name" -j "$jobs"
  [ -f "build/$name/src/lftp" ] && [ -x "build/$name/src/lftp" ] \
    || die "build/$name/src/lftp is missing or not executable"
}

# run_tests <name> <total> <skipped test names, sorted>: run ctest in build/<name>
# and check the number of tests, that none failed, and the exact list of skips.
run_tests() {
  local name=$1 want_total=$2 want_skips=$3 total skips
  [ -x "build/$name/src/lftp" ] || die "build/$name/src/lftp is missing or not executable"
  total=$(ctest --test-dir "build/$name" -N | sed -n 's/^Total Tests: //p')
  [ "$total" = "$want_total" ] || die "$name: $total tests, expected $want_total"
  ctest --test-dir "build/$name" --output-on-failure -j "$jobs" > "ctest-$name.txt" 2>&1 \
    || { cat "ctest-$name.txt"; die "$name: ctest failed"; }
  cat "ctest-$name.txt"
  grep -q "tests passed, 0 tests failed out of $want_total\$" "ctest-$name.txt" \
    || die "$name: ctest did not report 0 failed tests out of $want_total"
  skips=$(sed -n 's/^[[:space:]]*[0-9][0-9]* - \(.*\) (Skipped)$/\1/p' "ctest-$name.txt" | sort | tr '\n' ' ')
  skips=${skips% }
  [ "$skips" = "$want_skips" ] || die "$name: skipped tests are '$skips', expected '$want_skips'"
}

# check_ndebug <build dir> <object>...: a -DNDEBUG in the user's own flags must
# not turn assertions off. On every compile line, -UNDEBUG must follow the last
# -DNDEBUG; no such line is also a failure. Each <object> (relative to the
# build dir) needs a compile line of its own, with the same property.
check_ndebug() {
  local dir=$1 obj flags; shift
  # Link lines carry the user flags too, so only compile (.o) statements count.
  awk '/^build [^ ]+\.o: / { obj = 1; next }
       /^build / { obj = 0 }
       obj && /^ *FLAGS = / && /-DNDEBUG/ { print }' "$dir/build.ninja" > ndebug-flags.txt
  [ -s ndebug-flags.txt ] || die "no compile line in $dir has -DNDEBUG"
  if sed 's/.*-DNDEBUG//' ndebug-flags.txt | grep -qvE -- ' -UNDEBUG( |$)'; then
    die "$dir: -DNDEBUG from user flags is not undone by -UNDEBUG"
  fi
  for obj in "$@"; do
    flags=$(awk -v obj="build $obj:" 'index($0, obj) == 1 { found = 1; next }
      found && /^ *FLAGS = / { print; exit }
      /^build / { found = 0 }' "$dir/build.ninja")
    case "$flags" in
      *-DNDEBUG*-UNDEBUG*) ;;
      *) die "$dir/$obj: no compile line, or -UNDEBUG does not follow -DNDEBUG" ;;
    esac
    case "${flags##*-DNDEBUG}" in
      *-UNDEBUG*) ;;
      *) die "$dir/$obj: -UNDEBUG does not follow the last -DNDEBUG" ;;
    esac
  done
}

rm -f lib/config.h
build_variant static
bash tools/dev/compare-sources.sh
# Assertions must be live: a false one has to abort.
if grep -q -- -DNDEBUG build/static/build.ninja; then die "build/static defines NDEBUG"; fi
run_tests static 12 "$skips_common module1"

# Modules: shared libraries and one module per protocol and command.
build_variant modules -DLFTP_WITH_MODULES=ON
for m in proto-ftp proto-http proto-file proto-fish proto-sftp cmd-mirror cmd-sleep cmd-torrent; do
  [ -f "build/modules/src/$m.so" ] || die "build/modules/src/$m.so was not built"
done
[ -f build/modules/tests/.libs/module1.so ] || die "build/modules/tests/.libs/module1.so was not built"
if grep -q -- -DNDEBUG build/modules/build.ninja; then die "build/modules defines NDEBUG"; fi
run_tests modules 12 "$skips_common"
ctest --test-dir build/modules -R '^module1$' > ctest-module1.txt 2>&1 || die "module1 failed in build/modules"
grep -q 'Passed' ctest-module1.txt || die "module1 did not pass in build/modules"
# lftp must start and exit cleanly with every module loaded, alone and together.
# (A static-initialisation-order bug shows as an abort at exit.)
export LFTP_MODULE_PATH="$PWD/build/modules/src:$PWD/build/modules/tests/.libs"
all=""
for m in proto-ftp proto-http proto-file proto-fish proto-sftp cmd-mirror cmd-sleep cmd-torrent module1; do
  build/modules/src/lftp -c "module $m; exit" > module-run.txt 2>&1 \
    || { cat module-run.txt; die "lftp exits with an error after loading module $m"; }
  all="$all module $m;"
done
build/modules/src/lftp -c "$all exit" > module-run.txt 2>&1 \
  || { cat module-run.txt; die "lftp exits with an error after loading every module"; }
unset LFTP_MODULE_PATH

# No API: no archive, and 7 tests.
build_variant noapi -DLFTP_WITH_API=OFF
test ! -e build/noapi/src/liblftp-api.a || die "build/noapi has liblftp-api.a"
run_tests noapi 7 "$skips_common module1"

# TLS variants: configure and build only.
build_variant openssl -DLFTP_TLS=openssl -DLFTP_BUILD_TESTS=OFF
ldd_out=$(ldd build/openssl/src/lftp)
case "$ldd_out" in *libc.so*) ;; *) die "ldd printed nothing usable for build/openssl/src/lftp" ;; esac
case "$ldd_out" in *libssl*) ;; *) die "build/openssl/src/lftp is not linked with libssl" ;; esac
build_variant notls -DLFTP_TLS=none -DLFTP_BUILD_TESTS=OFF
ldd_out=$(ldd build/notls/src/lftp)
case "$ldd_out" in *libc.so*) ;; *) die "ldd printed nothing usable for build/notls/src/lftp" ;; esac
case "$ldd_out" in *libssl*|*libgnutls*) die "build/notls/src/lftp is linked with a TLS library" ;; esac

./configure --with-api >/dev/null
bash tools/dev/compare-config.sh lib/config.h build/static/config.h
# Stale in-tree headers (configure just made lib/config.h) must not be used.
printf '#error stale in-tree header used\n' > lib/config.h
cmake --build build/static --clean-first -j "$jobs"
# A wrong gnulib path must be reported clearly.
if cmake -S . -B build/nognulib -G Ninja -DLFTP_GNULIB_DIR=/nonexistent 2>err.txt; then exit 1; fi
grep -q LFTP_GNULIB_DIR err.txt
# NDEBUG in the user's own flags (static, then modules). The lftp program and
# the test programs need compile lines of their own in build.ninja, not only
# the libraries; so do the module objects and module1.
cmake -S . -B build/ndebug -G Ninja -DCMAKE_C_FLAGS=-DNDEBUG -DCMAKE_CXX_FLAGS=-DNDEBUG
check_ndebug build/ndebug src/CMakeFiles/lftp.dir/lftp.cc.o src/CMakeFiles/lftp.dir/lftp_rl.c.o \
  tests/CMakeFiles/ftp-mlsd.dir/ftp-mlsd.cc.o tests/CMakeFiles/api-policy.dir/api-policy.cc.o \
  tests/CMakeFiles/api-c-abi.dir/api-c-abi.cc.o
cmake -S . -B build/ndebug-modules -G Ninja -DLFTP_WITH_MODULES=ON \
  -DCMAKE_C_FLAGS=-DNDEBUG -DCMAKE_CXX_FLAGS=-DNDEBUG
check_ndebug build/ndebug-modules src/CMakeFiles/lftp.dir/lftp.cc.o \
  src/CMakeFiles/lftp_proto_ftp.dir/ftpclass.cc.o src/CMakeFiles/lftp_cmd_mirror.dir/MirrorJob.cc.o \
  src/CMakeFiles/lftp_network.dir/NetAccess.cc.o src/CMakeFiles/liblftp_api.dir/api/ApiPolicy.cc.o \
  tests/CMakeFiles/module1.dir/module1.cc.o tests/CMakeFiles/api-c-abi.dir/api-c-abi.cc.o
