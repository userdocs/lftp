#!/bin/bash
# Run verification gates in the builder image and print only a short summary.
# Usage: bash tools/dev/verify.sh [c99 static modules noapi asan tidy cmake]   (default: all)
# Gates run in parallel, each in its own copy of the working tree inside the
# container, so the checkout stays clean. CPU jobs are divided between gates.
# The gates run as a normal user, as in CI: root ignores file modes, so a test
# that only a normal user fails would pass here.
# Full logs: .superpowers/verify/<gate>.log
set -u
IMAGE=lftp-api-builder:ubuntu-26.04
ALL="c99 static modules noapi asan tidy cmake"
GATES="${*:-$ALL}"
for g in $GATES; do
  case " $ALL " in *" $g "*) ;; *) echo "unknown gate: $g (valid: $ALL)" >&2; exit 2;; esac
done

if [ -z "${LFTP_VERIFY_INNER:-}" ]; then
  root=$(cd "$(dirname "$0")/../.." && { pwd -W 2>/dev/null || pwd; })
  extra=()
  if [ -f "$root/.git" ]; then   # a linked worktree: its .git names a host path outside the mount
    gitdir=$(git -C "$root" rev-parse --absolute-git-dir)
    extra=(-v "$(dirname "$(dirname "$gitdir")"):/maingit:ro" -e "LFTP_VERIFY_GIT_DIR=/maingit/worktrees/$(basename "$gitdir")")
  fi
  # shellcheck disable=SC2086
  MSYS_NO_PATHCONV=1 exec docker run --rm --network=none -e LFTP_VERIFY_INNER=1 "${extra[@]}" \
    -v "$root:/work" -w /work "$IMAGE" bash tools/dev/verify.sh $GATES
fi

LOGS=/work/.superpowers/verify
BUILD=/tmp/build
mkdir -p "$LOGS" "$BUILD"
fail=0
AS_USER="setpriv --reuid=1000 --regid=1000 --clear-groups"

report() { # gate status seconds
  local log="$LOGS/$1.log" counts
  counts=$(grep -E '^# (TOTAL|PASS|SKIP|XFAIL|FAIL|XPASS|ERROR):' "$log" | tr -d '#' | tr -s ' \n' ' ')
  if [ "$2" -eq 0 ]; then
    echo "PASS $1 (${3}s)$counts"
  else
    fail=1
    echo "FAIL $1 (${3}s)$counts log: .superpowers/verify/$1.log"
    grep -nE '(: |^)(fatal )?error: |runtime error: |undefined reference|Assertion .*failed|(Address|Leak)Sanitizer|^(FAIL|ERROR):|\*\*\* ' "$log" |
      cut -c1-240 | head -25
    echo "--- last lines"; tail -5 "$log" | cut -c1-240
  fi
}

run() { # gate command
  local start=$SECONDS dir="$BUILD/$1" rc
  mkdir -p "$dir/home" "$dir/tmp"
  (
    set -eo pipefail
    export HOME="$dir/home" TMPDIR="$dir/tmp"
    if [ "$1" = prepare ]; then
      eval "$2"
    else
      cp -a "$BUILD/src" "$dir/src"
      chown -R 1000:1000 "$dir"
      cd "$dir/src"
      export jobs
      $AS_USER bash -eo pipefail -c "$2"
    fi
  ) >"$LOGS/$1.log" 2>&1
  rc=$?
  echo "$rc $((SECONDS - start))" >"$dir/result"
}

finish() { # gate
  local rc secs
  read -r rc secs <"$BUILD/$1/result" || { rc=1; secs=0; }
  report "$1" "$rc" "$secs"
}

run prepare 'mkdir -p "$BUILD/src"
  cd /work
  git -c safe.directory=/work ${LFTP_VERIFY_GIT_DIR:+--git-dir="$LFTP_VERIFY_GIT_DIR" --work-tree=/work} ls-files -z -co --exclude-standard |
    while IFS= read -r -d "" f; do if [ -e "$f" ]; then printf "%s\0" "$f"; fi; done |
    tar --null -T - -cf - | tar -C "$BUILD/src" -xf -
  cd "$BUILD/src"
  ./bootstrap --copy --no-git --gnulib-srcdir=/usr/share/gnulib --skip-po'
finish prepare
[ "$fail" -eq 0 ] || exit 1

# Slow gates get more CPU shares so that all gates finish close together.
shares() { case $1 in c99) echo 0 ;; asan|cmake) echo 3 ;; *) echo 1 ;; esac; }
builds=0
for g in $GATES; do builds=$((builds + $(shares "$g"))); done
JOBS=$(($(nproc) / (builds > 0 ? builds : 1)))
[ "$JOBS" -ge 1 ] || JOBS=1

BUILD_CHECK="make -j\$jobs
  make check || { cat tests/test-suite.log; exit 1; }"
SAN='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer'

for g in $GATES; do
  jobs=$((JOBS * $(shares "$g")))
  case $g in
    c99) cmd='for cc in gcc clang; do
        $cc -std=c99 -Wall -Wextra -pedantic -Werror -fsyntax-only -Iinclude -x c include/lftp/api.h
      done' ;;
    static)  cmd="./configure --with-api
      $BUILD_CHECK" ;;
    modules) cmd="./configure --with-modules --with-api
      $BUILD_CHECK" ;;
    noapi)   cmd="./configure --without-api
      $BUILD_CHECK" ;;
    asan)    cmd="export ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1
      export UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
      CC=clang CXX=clang++ CFLAGS='$SAN' CXXFLAGS='$SAN' LDFLAGS='-fsanitize=address,undefined' \
        ./configure --with-api
      $BUILD_CHECK" ;;
    cmake)   cmd="bash tools/dev/cmake-gate.sh \$jobs" ;;
    tidy)    cmd="bash tools/dev/tidy-gate.sh \$jobs" ;;
  esac
  run "$g" "$cmd" &
done
wait
for g in $GATES; do finish "$g"; done
exit $fail
