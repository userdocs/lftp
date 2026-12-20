#!/bin/bash
# Checks that the CMake build lists the same sources and tests as Autotools.
#   src/Makefile.am   *_SOURCES  vs  src/sources.cmake (same variable names)
#   tests/Makefile.am check_PROGRAMS, check_SCRIPTS, module1_la_SOURCES
#                     vs  tests/CMakeLists.txt
# Compared as sorted sets, in both directions. A list that is empty or missing
# on either side is an error. Each compared list is set() once, in its home
# file, and no list() or string() command changes it in any CMake file (the
# root file and every CMakeLists.txt or *.cmake under src/, tests/ and cmake/).
# CMake command names are case-insensitive; variable names are not. Exits 1
# and names the variable and the file.
set -euo pipefail
cd "$(dirname "$0")/../.."
status=0
fail() { echo "error: $*" >&2; status=1; }

# ci WORD: an ERE for WORD that matches either case of each letter.
ci() {
  awk -v s="$1" 'BEGIN {
    for (i = 1; i <= length(s); i++) {
      c = substr(s, i, 1)
      if (c ~ /[A-Za-z]/) printf "[%s%s]", tolower(c), toupper(c); else printf "%s", c
    }
  }'
}
SET_CMD=$(ci set)
LIST_OR_STRING="$(ci list)|$(ci string)"
# Subcommands that change the list named by their first argument.
CHANGE_SUB="$(ci APPEND)|$(ci PREPEND)|$(ci INSERT)|$(ci REMOVE_ITEM)|$(ci REMOVE_AT)|$(ci REMOVE_DUPLICATES)|$(ci FILTER)|$(ci TRANSFORM)|$(ci SORT)|$(ci REVERSE)|$(ci POP_BACK)|$(ci POP_FRONT)"

# One line per word: the value of VAR in an automake file, with continuation
# lines joined (both `=` and `+=` assignments).
make_words() {
  sed -e ':a' -e '/\\$/{N;s/\\\n/ /;ba' -e '}' "$2" \
    | sed -n "s/^[[:space:]]*$1[[:space:]]*+\{0,1\}=//p" \
    | tr -s ' \t' '\n\n' | sed '/^$/d' | sort
}
# The CMake files the gate reads: the root file, and every CMakeLists.txt or
# *.cmake under src/, tests/ and cmake/ (build directories are not read).
cmake_files() {
  echo CMakeLists.txt
  find src tests cmake -name build -prune -o -type f \( -name CMakeLists.txt -o -name '*.cmake' \) -print | sort
}
# One "<file><TAB><match>" line for each match of the ERE $1 in the CMake files.
# Comments are removed and lines joined, so a statement that spans lines matches.
cmake_matches() {
  local f
  while IFS= read -r f; do
    { sed 's/#.*//' "$f" | tr '\n' ' ' | grep -oE "$1" || true; } \
      | awk -v f="$f" '{ print f "\t" $0 }'
  done < <(cmake_files)
}
# The words of every set(VAR ...) in a CMake file, one per line. The caller
# rejects a second set() (check_cmake_list).
cmake_words() { # var, file
  { sed 's/#.*//' "$2" | tr '\n' ' ' \
      | grep -oE "$SET_CMD[[:space:]]*\([[:space:]]*$1[[:space:]][^)]*\)" || true; } \
    | sed -E -e "s/^$SET_CMD[[:space:]]*\([[:space:]]*$1//" -e 's/\)$//' \
    | tr -s ' \t' '\n\n' | sed '/^$/d' | sort
}
make_vars() { # file pattern
  sed -e ':a' -e '/\\$/{N;s/\\\n/ /;ba' -e '}' "$1" \
    | grep -oE "^[[:space:]]*$2" | tr -d ' \t' | sort -u || true
}

# check_cmake_list <cmake var> <home file>: the list is set() exactly once, in
# its home file, and no list() or string() command changes it in any CMake file.
check_cmake_list() {
  local v=$1 home=$2 sets n where changes
  sets=$(cmake_matches "$SET_CMD[[:space:]]*\([[:space:]]*$v[[:space:])]")
  n=$(printf '%s\n' "$sets" | awk 'NF' | wc -l)
  where=$(printf '%s\n' "$sets" | cut -f1 | sort -u | tr '\n' ' ')
  if [ "$n" -gt 1 ]; then
    fail "$v is set $n times in ${where% }; it must be set once, in $home"
  elif [ "$n" -eq 1 ] && [ "${where% }" != "$home" ]; then
    fail "$v is set in ${where% }, not in its home file $home"
  fi
  changes=$(cmake_matches "($LIST_OR_STRING)[[:space:]]*\([[:space:]]*($CHANGE_SUB)[[:space:]]+$v[[:space:])]")
  if [ -n "$changes" ]; then
    fail "$v is changed after its set(): $(printf '%s\n' "$changes" | awk -F'\t' '{ gsub(/[ \t]+/, " ", $2); printf "%s%s in %s", sep, $2, $1; sep = "; " }'); write the whole list in one set() in $home"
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
# Every *_SOURCES name, from the automake file or from any CMake file.
# module1_la_SOURCES is in tests/CMakeLists.txt and is compared below.
src_names=$( { make_vars src/Makefile.am '[A-Za-z0-9_]+_SOURCES'
               cmake_matches '[A-Za-z0-9_]+_SOURCES' | cut -f2; } \
             | sort -u | grep -vx module1_la_SOURCES || true)
if [ -z "$(make_vars src/Makefile.am '[A-Za-z0-9_]+_SOURCES')" ]; then
  fail "no *_SOURCES variable found in src/Makefile.am"
fi
for v in $src_names; do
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
