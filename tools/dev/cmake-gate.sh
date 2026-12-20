#!/bin/bash
# The `cmake` verification gate: builds with CMake and compares the result
# with the Autotools build. Run by tools/dev/verify.sh inside the builder
# image, in a bootstrapped copy of the tree. Usage: cmake-gate.sh <jobs>
set -euo pipefail
jobs=$1
rm -f lib/config.h
cmake -S . -B build/static -G Ninja
cmake --build build/static -j "$jobs"
./configure --with-api >/dev/null
bash tools/dev/compare-config.sh lib/config.h build/static/config.h
# Stale in-tree headers (configure just made lib/config.h) must not be used.
printf '#error stale in-tree header used\n' > lib/config.h
cmake --build build/static --clean-first -j "$jobs"
# A wrong gnulib path must be reported clearly.
if cmake -S . -B build/nognulib -G Ninja -DLFTP_GNULIB_DIR=/nonexistent 2>err.txt; then exit 1; fi
grep -q LFTP_GNULIB_DIR err.txt
