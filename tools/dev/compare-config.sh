#!/bin/bash
# Compare the macros the Autotools config.h and the CMake config.h define.
# Usage: compare-config.sh <autotools config.h> <cmake config.h>
# Exit status 0 when the headers agree, 1 (with a diff) when they do not, and
# 2 when the scan itself is incomplete (a usage error, a missing gnulib file,
# or fewer names or macros than the floors below). A scan failure is not a
# difference between the headers.
#
# Both headers are expanded with `gcc -E -dM`. Only macros whose names occur
# in src/, in the gnulib files that CMake compiles or in the gnulib headers it
# copies are compared, so that macros nobody reads (and the compiler's own)
# cannot cause noise. The copied headers matter: gettext.h reads ENABLE_NLS,
# which nothing else does.
# LFTP_GNULIB_DIR (default /usr/share/gnulib) locates those gnulib files.
set -euo pipefail

if [ $# -ne 2 ]; then
  echo "usage: $0 <autotools config.h> <cmake config.h>" >&2
  exit 2
fi
root=$(cd "$(dirname "$0")/../.." && pwd)
gnulib=${LFTP_GNULIB_DIR:-/usr/share/gnulib}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

# Names that are allowed to differ. Each needs a reason that is true.
# VERSION        git-version-gen (Autotools) and `git describe` (CMake) are two
#                separate derivations of the same string; they may be formatted
#                differently in a development tree.
# bool true false
#                Autotools' stdbool replacement defines them (config.h) when
#                the compiler is older than C23; CMake relies on <stdbool.h>.
#                With gcc 15 (C23 by default) neither side defines them.
# GNULIB_*       Autotools turns on the switches of every gnulib module it
#                builds; CMake defines only the three that the 18 compiled
#                files read (GNULIB_TEXT_DOMAIN, GNULIB_XALLOC, GNULIB_XALLOC_DIE).
# _GL_*          gnulib's helper macros are text that gnulib's m4 files write
#                into Autotools' config.h; CMake defines the few the compiled
#                files need in cmake/gnulib-compat.h instead.
# SETLOCALE_NULL_ALL_MTSAFE SETLOCALE_NULL_ONE_MTSAFE
#                gnulib's setlocale_null.h (a header CMake copies) names them
#                only in comments; they configure setlocale_null.c, which
#                CMake does not compile and lftp does not call.
ignore='^(VERSION|bool|true|false|GNULIB_.*|_GL_.*|SETLOCALE_NULL_ALL_MTSAFE|SETLOCALE_NULL_ONE_MTSAFE)$'

# Names used by lftp sources, by the gnulib files CMake compiles and by the
# gnulib headers it copies. Both lists are read from cmake/LftpGnulib.cmake, so
# they exist once.
gnulib_list() { # <variable>: the words of a set(<variable> ...) there
  sed -n "/^set($1/,/)/p" "$root/cmake/LftpGnulib.cmake" |
    sed "1s/^set($1//; s/)//" | tr -s ' \n' ' '
}
list=$(gnulib_list lftp_gnulib_c_files)
headers=$(gnulib_list lftp_gnulib_headers)
# Floors. A renamed or reformatted lftp_gnulib_c_files, or a header that
# expands to almost nothing, would otherwise shrink the scan and still pass
# ("0 macros agree" from an empty list). The 17 names are the .c files of
# that list (parse-datetime.y is the 18th file, added below); the 90 macros
# per header leave room for the few that depend on the platform.
names=($list)
if [ "${#names[@]}" -lt 17 ]; then
  echo "compare-config: found ${#names[@]} names in lftp_gnulib_c_files in $root/cmake/LftpGnulib.cmake; expected at least 17 (the .c files). The scan is incomplete." >&2
  exit 2
fi
hnames=($headers)
if [ "${#hnames[@]}" -lt 20 ]; then
  echo "compare-config: found ${#hnames[@]} names in lftp_gnulib_headers in $root/cmake/LftpGnulib.cmake; expected at least 20. The scan is incomplete." >&2
  exit 2
fi
gnulib_files=()
for h in $headers; do gnulib_files+=("$gnulib/lib/$h"); done
for f in $list; do
  gnulib_files+=("$gnulib/lib/$f.c")
  if [ -f "$gnulib/lib/$f.h" ]; then gnulib_files+=("$gnulib/lib/$f.h"); fi
done
gnulib_files+=("$gnulib/lib/parse-datetime.y" "$gnulib/lib/xstrtol.c")
for f in "${gnulib_files[@]}"; do
  if [ ! -f "$f" ]; then echo "compare-config: missing gnulib file $f (LFTP_GNULIB_DIR=$gnulib)" >&2; exit 2; fi
done
{
  find "$root/src" -type f \( -name '*.cc' -o -name '*.h' -o -name '*.c' -o -name '*.y' \) -print0 |
    xargs -0 cat
  cat "${gnulib_files[@]}"
} | grep -aoE '[A-Za-z_][A-Za-z0-9_]*' | sort -u > "$work/names"

# config.h includes "gettext.h", which gnulib provides.
mkdir "$work/inc"
cp "$gnulib/lib/gettext.h" "$work/inc/"

expand() { # header output
  gcc -E -dM -x c -I"$work/inc" "$1" |
    sed -E 's/^#define ([A-Za-z_][A-Za-z0-9_]*)(\([^)]*\))?[[:space:]]*(.*)$/\1\t\2\t\3/' |
    awk -F'\t' -v ignore="$ignore" -v names="$work/names" '
      BEGIN { while ((getline n < names) > 0) want[n] = 1 }
      ($1 in want) && $1 !~ ignore { print $1 $2 " " $3 }' |
    sort > "$2"
}
expand "$1" "$work/autotools"
expand "$2" "$work/cmake"

n=$(wc -l < "$work/autotools")
if [ "$n" -lt 90 ]; then
  echo "compare-config: the Autotools header ($1) expands to only $n lftp macros; at least 90 are expected. The scan is incomplete." >&2
  exit 2
fi
n=$(wc -l < "$work/cmake")
if [ "$n" -lt 90 ]; then
  echo "compare-config: the CMake header ($2) expands to only $n lftp macros; at least 90 are expected. The scan is incomplete." >&2
  exit 2
fi

if diff -u --label autotools --label cmake "$work/autotools" "$work/cmake"; then
  echo "compare-config: $(wc -l < "$work/cmake") macros agree"
else
  echo "compare-config: the headers differ ('-' only in Autotools, '+' only in CMake)" >&2
  exit 1
fi
