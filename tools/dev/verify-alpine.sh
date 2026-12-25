#!/bin/bash
# Run the Alpine (musl) gate in its builder image and print a short summary.
# Usage: bash tools/dev/verify-alpine.sh
# The image comes from tools/dev/Dockerfile.alpine (see its header). The gate
# (tools/dev/alpine-gate.sh) runs on a copy of the working tree inside the
# container, without network, as a normal user, as in tools/dev/verify.sh.
# Parallel jobs: LFTP_VERIFY_JOBS (default: all CPUs).
# Full log: .superpowers/verify/alpine.log
set -u
IMAGE=lftp-api-builder:alpine-3.25

if [ -z "${LFTP_VERIFY_INNER:-}" ]; then
  root=$(cd "$(dirname "$0")/../.." && { pwd -W 2>/dev/null || pwd; })
  extra=()
  if [ -f "$root/.git" ]; then   # a linked worktree: its .git names a host path outside the mount
    gitdir=$(git -C "$root" rev-parse --absolute-git-dir)
    extra=(-v "$(dirname "$(dirname "$gitdir")"):/maingit:ro" -e "LFTP_VERIFY_GIT_DIR=/maingit/worktrees/$(basename "$gitdir")")
  fi
  MSYS_NO_PATHCONV=1 exec docker run --rm --network=none -e LFTP_VERIFY_INNER=1 \
    -e "LFTP_VERIFY_JOBS=${LFTP_VERIFY_JOBS:-}" "${extra[@]}" \
    -v "$root:/work" -w /work "$IMAGE" bash tools/dev/verify-alpine.sh
fi

LOGS=/work/.superpowers/verify
LOG=$LOGS/alpine.log
BUILD=/tmp/build
mkdir -p "$LOGS" "$BUILD/src" "$BUILD/home" "$BUILD/tmp"
jobs=${LFTP_VERIFY_JOBS:-$(nproc)}
start=$SECONDS

(
  set -eo pipefail
  cd /work
  git -c safe.directory=/work ${LFTP_VERIFY_GIT_DIR:+--git-dir="$LFTP_VERIFY_GIT_DIR" --work-tree=/work} ls-files -z -co --exclude-standard |
    while IFS= read -r -d "" f; do   # BusyBox tar has no --null
      if [ -e "$f" ]; then
        mkdir -p "$BUILD/src/$(dirname "$f")"
        cp -P -p "$f" "$BUILD/src/$f"
      fi
    done
  chown -R 1000:1000 "$BUILD"
  cd "$BUILD/src"
  HOME="$BUILD/home" TMPDIR="$BUILD/tmp" \
    setpriv --reuid=1000 --regid=1000 --clear-groups bash tools/dev/alpine-gate.sh "$jobs"
) >"$LOG" 2>&1
rc=$?

if [ "$rc" -eq 0 ]; then
  echo "PASS alpine ($((SECONDS - start))s)"
  exit 0
fi
echo "FAIL alpine ($((SECONDS - start))s) log: .superpowers/verify/alpine.log"
grep -nE -A3 '^CMake Error' "$LOG" | cut -c1-240 | head -20
grep -nE '(: |^)(fatal )?error: |undefined reference|Assertion .*failed|^(FAIL|ERROR):|\*\*\*' "$LOG" |
  cut -c1-240 | head -25
echo "--- last lines"; tail -5 "$LOG" | cut -c1-240
exit 1
