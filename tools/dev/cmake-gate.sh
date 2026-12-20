#!/bin/bash
# The `cmake` verification gate: builds with CMake and compares the result
# with the Autotools build. Run by tools/dev/verify.sh inside the builder
# image, in a bootstrapped copy of the tree. Usage: cmake-gate.sh <jobs>
set -euo pipefail
jobs=$1
rm -f lib/config.h
cmake -S . -B build/static -G Ninja
cmake --build build/static -j "$jobs"
bash tools/dev/compare-sources.sh
(cd build/static && ctest --output-on-failure -j "$jobs")
# Assertions must be live: a false one has to abort.
if grep -q -- -DNDEBUG build/static/build.ninja; then exit 1; fi
test "$(ctest --test-dir build/static -N | sed -n 's/^Total Tests: //p')" -ge 11
./configure --with-api >/dev/null
bash tools/dev/compare-config.sh lib/config.h build/static/config.h
# Stale in-tree headers (configure just made lib/config.h) must not be used.
printf '#error stale in-tree header used\n' > lib/config.h
cmake --build build/static --clean-first -j "$jobs"
# A wrong gnulib path must be reported clearly.
if cmake -S . -B build/nognulib -G Ninja -DLFTP_GNULIB_DIR=/nonexistent 2>err.txt; then exit 1; fi
grep -q LFTP_GNULIB_DIR err.txt
# NDEBUG in the user's own flags must not turn assertions off: on every compile
# line, -UNDEBUG must follow the last -DNDEBUG. No such line is also a failure.
cmake -S . -B build/ndebug -G Ninja -DCMAKE_C_FLAGS=-DNDEBUG -DCMAKE_CXX_FLAGS=-DNDEBUG
# Link lines carry the user flags too, so only compile (.o) statements count.
awk '/^build [^ ]+\.o: / { obj = 1; next }
     /^build / { obj = 0 }
     obj && /^ *FLAGS = / && /-DNDEBUG/ { print }' build/ndebug/build.ninja > ndebug-flags.txt
if [ ! -s ndebug-flags.txt ]; then
  echo "error: no compile line in build/ndebug has -DNDEBUG"; exit 1
fi
if sed 's/.*-DNDEBUG//' ndebug-flags.txt | grep -qvE -- ' -UNDEBUG( |$)'; then
  echo "error: -DNDEBUG from user flags is not undone by -UNDEBUG"; exit 1
fi
# The same must hold for the lftp program and the test programs: they need
# compile lines of their own in build.ninja (not only the libraries), each one
# with -UNDEBUG after the last -DNDEBUG.
for obj in src/CMakeFiles/lftp.dir/lftp.cc.o src/CMakeFiles/lftp.dir/lftp_rl.c.o \
           tests/CMakeFiles/ftp-mlsd.dir/ftp-mlsd.cc.o \
           tests/CMakeFiles/api-policy.dir/api-policy.cc.o \
           tests/CMakeFiles/api-c-abi.dir/api-c-abi.cc.o; do
  flags=$(awk -v obj="build $obj:" 'index($0, obj) == 1 { found = 1; next }
    found && /^ *FLAGS = / { print; exit }
    /^build / { found = 0 }' build/ndebug/build.ninja)
  case "$flags" in
    *-DNDEBUG*-UNDEBUG*) ;;
    *) echo "error: $obj: no compile line, or -UNDEBUG does not follow -DNDEBUG"; exit 1 ;;
  esac
  case "${flags##*-DNDEBUG}" in
    *-UNDEBUG*) ;;
    *) echo "error: $obj: -UNDEBUG does not follow the last -DNDEBUG"; exit 1 ;;
  esac
done
