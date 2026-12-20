#!/bin/bash
# Compare the macros the Autotools config.h and the CMake config.h define.
# Usage: compare-config.sh <autotools config.h> <cmake config.h>
# Exit status 0 when the headers agree, 1 (with a diff) when they do not.
#
# Both headers are expanded with `gcc -E -dM`. Only macros whose names occur
# in src/ or in the gnulib files that CMake compiles are compared, so that
# macros nobody reads (and the compiler's own) cannot cause noise.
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
ignore='^(VERSION|bool|true|false|GNULIB_.*|_GL_.*)$'

# Names used by lftp sources and by the gnulib files CMake compiles. The
# file list is read from cmake/LftpGnulib.cmake, so it exists once.
list=$(sed -n '/^set(lftp_gnulib_c_files/,/)/p' "$root/cmake/LftpGnulib.cmake" |
       sed '1s/^set(lftp_gnulib_c_files//; s/)//' | tr -s ' \n' ' ')
gnulib_files=()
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

if diff -u --label autotools --label cmake "$work/autotools" "$work/cmake"; then
  echo "compare-config: $(wc -l < "$work/cmake") macros agree"
else
  echo "compare-config: the headers differ ('-' only in Autotools, '+' only in CMake)" >&2
  exit 1
fi
