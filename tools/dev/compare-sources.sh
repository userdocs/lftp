#!/bin/bash
# Checks that the CMake build lists the same sources and tests as Autotools.
#   src/Makefile.am   *_SOURCES  vs  src/sources.cmake (same variable names)
#   tests/Makefile.am check_PROGRAMS, check_SCRIPTS, module1_la_SOURCES
#                     vs  tests/CMakeLists.txt
# Compared as sorted sets, in both directions. A list that is empty or missing
# on either side is an error. Exits 1 and names the variable and the file.
set -euo pipefail
cd "$(dirname "$0")/../.."
status=0
fail() { echo "error: $*" >&2; status=1; }

# One line per word: the value of VAR in an automake file, with continuation
# lines joined (both `=` and `+=` assignments).
make_words() {
  sed -e ':a' -e '/\\$/{N;s/\\\n/ /;ba' -e '}' "$2" \
    | sed -n "s/^[[:space:]]*$1[[:space:]]*+\{0,1\}=//p" \
    | tr -s ' \t' '\n\n' | sed '/^$/d' | sort
}
# The same for set(VAR ...) in a CMake file.
cmake_words() {
  { sed 's/#.*//' "$2" | tr '\n' ' ' \
      | grep -oE "set\([[:space:]]*$1[[:space:]][^)]*\)" || true; } \
    | sed -e "s/^set([[:space:]]*$1//" -e 's/)$//' \
    | tr -s ' \t' '\n\n' | sed '/^$/d' | sort
}
make_vars() { # file pattern
  sed -e ':a' -e '/\\$/{N;s/\\\n/ /;ba' -e '}' "$1" \
    | grep -oE "^[[:space:]]*$2" | tr -d ' \t' | sort -u || true
}
cmake_vars() { # file pattern
  { sed 's/#.*//' "$1" | tr '\n' ' ' \
      | grep -oE "set\([[:space:]]*$2" || true; } \
    | sed 's/^set([[:space:]]*//' | sort -u
}

# A source list must be written once, with one set(): list(APPEND ...) and a
# second set() would add files the comparison cannot attribute.
check_cmake_list() { # cmake var, cmake file
  local v=$1 f=$2 n
  n=$(sed 's/#.*//' "$f" | tr '\n' ' ' | { grep -oE "set\([[:space:]]*$v[[:space:]]" || true; } | wc -l)
  if [ "$n" -gt 1 ]; then fail "$v is set $n times in $f; it must be set once"; fi
  if sed 's/#.*//' "$f" | tr '\n' ' ' \
      | grep -qE "(list|string)\([[:space:]]*[A-Za-z_]+[[:space:]]+$v[[:space:]\)]"; then
    fail "$v in $f is changed after set() (list(APPEND ...) or similar); write the whole list in one set()"
  fi
}

# compare <make var> <make file> <cmake var> <cmake file>
compare() {
  local mv=$1 mf=$2 cv=$3 cf=$4 a b only_m only_c
  a=$(make_words "$mv" "$mf")
  b=$(cmake_words "$cv" "$cf")
  check_cmake_list "$cv" "$cf"
  if [ -z "$a" ]; then fail "$mv is empty or missing in $mf"; return; fi
  if [ -z "$b" ]; then fail "$cv is empty or missing in $cf"; return; fi
  only_m=$(comm -23 <(printf '%s\n' "$a") <(printf '%s\n' "$b") | tr '\n' ' ')
  only_c=$(comm -13 <(printf '%s\n' "$a") <(printf '%s\n' "$b") | tr '\n' ' ')
  if [ -n "$only_m$only_c" ]; then
    fail "$cv in $cf differs from $mv in $mf:" \
         "only in $mf: ${only_m:-none}; only in $cf: ${only_c:-none}"
  fi
}

# ---- sources ---------------------------------------------------------------
vars=$( { make_vars src/Makefile.am '[A-Za-z0-9_]+_SOURCES'
          cmake_vars src/sources.cmake '[A-Za-z0-9_]+_SOURCES'; } | sort -u)
if [ -z "$(make_vars src/Makefile.am '[A-Za-z0-9_]+_SOURCES')" ]; then
  fail "no *_SOURCES variable found in src/Makefile.am"
fi
for v in $vars; do
  compare "$v" src/Makefile.am "$v" src/sources.cmake
done

# ---- tests -----------------------------------------------------------------
compare check_SCRIPTS tests/Makefile.am lftp_test_scripts tests/CMakeLists.txt
compare module1_la_SOURCES tests/Makefile.am module1_la_SOURCES tests/CMakeLists.txt
check_cmake_list lftp_test_programs tests/CMakeLists.txt
check_cmake_list lftp_test_api_programs tests/CMakeLists.txt
programs=$(make_words check_PROGRAMS tests/Makefile.am)
cmake_programs=$( { cmake_words lftp_test_programs tests/CMakeLists.txt
                    cmake_words lftp_test_api_programs tests/CMakeLists.txt; } | sort)
if [ -z "$programs" ]; then fail "check_PROGRAMS is empty or missing in tests/Makefile.am"
elif [ -z "$cmake_programs" ]; then fail "lftp_test_programs is empty or missing in tests/CMakeLists.txt"
elif [ "$programs" != "$cmake_programs" ]; then
  fail "test programs in tests/CMakeLists.txt differ from check_PROGRAMS in tests/Makefile.am:" \
       "only in Makefile.am: $(comm -23 <(printf '%s\n' "$programs") <(printf '%s\n' "$cmake_programs") | tr '\n' ' ')" \
       "only in CMakeLists.txt: $(comm -13 <(printf '%s\n' "$programs") <(printf '%s\n' "$cmake_programs") | tr '\n' ' ')"
fi
# tests/CMakeLists.txt builds each program from <name>.cc.
for p in $programs; do
  v=$(printf '%s' "$p" | tr -c 'A-Za-z0-9\n' '_')_SOURCES
  if [ "$(make_words "$v" tests/Makefile.am)" != "$p.cc" ]; then
    fail "$v in tests/Makefile.am is not exactly $p.cc, which tests/CMakeLists.txt assumes"
  fi
done

if [ "$status" -eq 0 ]; then echo "compare-sources: OK"; fi
exit "$status"
