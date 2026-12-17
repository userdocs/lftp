---
name: lftp-dev-workflow
description: Executes the lftp native API build, 5-way verification matrix (static, modular, without-api, ASan+UBSan, clang-tidy), userdocs Git authorship gate, and cross-agent STATUS.md handoff procedure. Use whenever building, testing, committing, or handing off work in this repository.
---

# `lftp` Native API Development & Handoff Workflow

Follow this runbook on every task in `userdocs/lftp` (`feat/native-api`) so Gemini and Claude sessions stay 100% synchronized.

## 1. Session Start Check

1. Read `docs/superpowers/STATUS.md` to confirm:
   - Active branch (`feat/native-api`)
   - Active milestone plan path under `docs/superpowers/plans/`
   - Last completed task, commit SHA, and exact next task
2. Read the current task section in the active milestone plan and review `AGENTS.md` invariants (`-fno-exceptions -fno-rtti`, single-threaded `SMTask`, zero `CmdExec::FeedCmd` / `parsecmd`, `ApiPolicy` capability checks before `ResMgr` validators, `"***"` secret redaction, `LF` line endings).

## 2. Reproducible Build & 5-Way Verification (`lftp-api-builder:ubuntu-24.04`)

Ensure the local builder image exists:
```powershell
docker build -t lftp-api-builder:ubuntu-24.04 -f tools/dev/Dockerfile tools/dev
```

Execute commands inside the container from `C:/git/userdocs/lftp` (or directly on Ubuntu 24.04 / WSL2):
```powershell
docker run --rm -v "C:/git/userdocs/lftp:/work" -w /work lftp-api-builder:ubuntu-24.04 bash -lc "<cmd>"
```

### Verification Sequence

1. **Bootstrap (when `configure` is absent or Autotools files changed):**
   ```bash
   ./bootstrap --copy --no-git --gnulib-srcdir=/usr/share/gnulib --skip-po
   ```
   *Always include `--copy` on Windows bind mounts to avoid symlink failures.*

2. **Build 1 — Static with API (`--with-api`):**
   ```bash
   ./configure --with-api && make -j$(nproc) && make check
   ```

3. **Build 2 — Dynamic Modules with API (`--with-modules --with-api`):**
   ```bash
   make distclean || true
   ./configure --with-modules --with-api && make -j$(nproc) && make check
   ```

4. **Build 3 — API Disabled (`--without-api`):**
   ```bash
   make distclean || true
   ./configure --without-api && make -j$(nproc) && make check
   ```

5. **Build 4 — ASan + UBSan Gate:**
   ```bash
   make distclean || true
   CC=clang CXX=clang++ \
     CFLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" \
     CXXFLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" \
     LDFLAGS="-fsanitize=address,undefined" \
     ./configure --with-api && make -j$(nproc) && \
     ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1 \
     UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
     make check
   ```

6. **Build 5 — `clang-tidy` Static Analysis Gate:**
   ```bash
   make distclean || true
   CC=clang CXX=clang++ ./configure --with-api && bear -- make -j$(nproc)
   if ls src/api/*.cc >/dev/null 2>&1; then
     clang-tidy -p compile_commands.json \
       --checks="bugprone-*,clang-analyzer-*,cert-*,security-*,-bugprone-easily-swappable-parameters" \
       --warnings-as-errors="*" src/api/*.cc tests/api-*.cc
   fi
   ```

## 3. Working-Tree Hygiene & LF Check

1. Inspect `git status` and `git diff` to ensure `./bootstrap` or `make` did not dirty tracked upstream files or leave unignored build artifacts.
2. Verify all modified/added text files contain zero `CRLF` (`\r\n`) bytes.

## 4. Handoff Bookkeeping (`STATUS.md` + Plan Checkboxes)

Before committing any completed task:
1. Mark all completed `- [x]` checkboxes for the task in the active plan file (`docs/superpowers/plans/...`).
2. Update `docs/superpowers/STATUS.md`:
   - Move the task to completed (`[x]`)
   - Record the verification commands and pass counts executed
   - Set **Next Task Up** to the exact next task in the plan

## 5. Mandatory `userdocs` Authorship Gate & Commit

On Windows PowerShell, **always** swap to `userdocs` and assert identity immediately before `git commit` (and before any `git push` or `gh` command when requested):
```powershell
. $PROFILE; gh-swap userdocs
if ((git config user.name) -ne "userdocs") { throw "Abort: git user.name is not userdocs" }
if ((git config user.email) -ne "16525024+userdocs@users.noreply.github.com") { throw "Abort: git user.email mismatch" }
git status
git commit -m "<conventional-commit-message>"
```
