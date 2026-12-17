# `lftp` Native Programmatic & Daemon API — Agent Instructions

## 1. Project Goal & Architecture

We are building a **first-class, high-integrity native API inside `lftp`** on branch `feat/native-api`:
1. **`liblftp-api` (`include/lftp/api.h`, `src/api/*`):** In-process typed C/C++ Core API (dual internal C++ classes + opaque-handle C99 ABI) built directly over `liblftp-jobs.la` and `liblftp-tasks.la` (`SMTask`, `Job`, `FileAccess`, `FileSet`, `ResMgr`, `QueueFeeder`, `Torrent`).
2. **`cmd-api` / `--api` Daemon Transport:** Off-by-default, hardened HTTP/1.1 REST + JSON + Server-Sent Events (SSE) transport running cooperatively on `lftp`'s single-threaded `SMTask` event loop (`AF_UNIX` `0600` default; TLS + constant-time Bearer token + strict `Host`/`Origin` checks for TCP), powered by audited ANSI C `llhttp` and `yyjson`.

- **Canonical Design Spec:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`
- **Live Cross-Agent Handoff Ledger:** `docs/superpowers/STATUS.md`
- **Workflow Skill:** `.agents/skills/lftp-dev-workflow/SKILL.md` (forwarded for Claude in `.claude/skills/lftp-dev-workflow/SKILL.md`)

## 2. Non-Negotiable Rules

1. **Git Authorship (`userdocs` ONLY):**
   - Before **every** `git commit`, `git push`, or `gh` CLI command on Windows PowerShell, run:
     ```powershell
     . $PROFILE; gh-swap userdocs
     ```
   - Verify `(git config user.name) -eq "userdocs"` and `(git config user.email) -eq "16525024+userdocs@users.noreply.github.com"`. Never commit or push under any other identity.
2. **Security & Capability Integrity (#1 Priority):**
   - **Zero raw command-string parsing:** Never pass API inputs to `CmdExec::FeedCmd()`, `parsecmd`, `system()`, or `popen()`.
   - **Startup-sealed `ApiPolicy`:** Enforce 3 capability tiers (Tier 1: safe operations; Tier 2: confined `allowed_local_dirs` filesystem roots + gated TLS/log trust settings; Tier 3: host process/code execution hard-blocked unless unlocked at startup before `Seal()`). Resolve canonical `ResType` names (`ResType::FindVar`) and check `ApiPolicy` *before* running `ResMgr` validators.
   - **Secret Redaction:** Always mask secret settings (`http:authorization`, `http:cookie`, `ftp:acct`, `ftp:anon-pass`, `api:auth-token`) and embedded URL passwords (`*:proxy`, session URLs) as `"***"` in responses, logs, and errors.
3. **C++ Compiler & Threading Model:**
   - **No Exceptions / No RTTI:** `lftp` compiles with `-fno-exceptions -fno-rtti`. Never use `try`/`catch`, `throw`, `dynamic_cast`, or `typeid`. All `src/api/` and `tests/api-*.cc` code must pass `-Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow`.
   - **Single-Threaded `SMTask` Invariant:** Global lists (`SMTask::all_tasks`, `Job::all_jobs`, `ResType::types_by_name`) have no mutexes. Never spawn `std::thread` or `pthread` threads touching `SMTask`, `Job`, `ResMgr`, `FileAccess`, or `xmalloc`.
   - **License:** Include GPLv3+ headers on all new `.h` and `.cc` files matching `lftp` conventions.
4. **LF Line Endings Only:**
   - All files must use `LF` (`\n`) line endings (enforced by `.gitattributes`). Never introduce `CRLF`.
   - On Windows Docker bind mounts, always pass `--copy` to `./bootstrap` so `gnulib` copies files instead of creating cross-filesystem symlinks.

## 3. Build & Verification Commands (`ubuntu:24.04`)

### Docker Builder Setup (Windows / macOS / Linux Host)

```powershell
docker build -t lftp-api-builder:ubuntu-24.04 -f tools/dev/Dockerfile tools/dev
```

Run any Linux command below inside Docker from the repo root via:
```powershell
docker run --rm -v "C:/git/userdocs/lftp:/work" -w /work lftp-api-builder:ubuntu-24.04 bash -lc "<cmd>"
```
*(On native Ubuntu 24.04 / WSL2, run `<cmd>` directly after installing the packages in `tools/dev/Dockerfile`.)*

### Bootstrap & 5-Way Verification Matrix

1. **Bootstrap (run once or after `configure.ac` / `Makefile.am` changes):**
   ```bash
   ./bootstrap --copy --no-git --gnulib-srcdir=/usr/share/gnulib --skip-po
   ```
2. **Default Static Build (`--with-api`):**
   ```bash
   ./configure --with-api && make -j$(nproc) && make check
   ```
   *(Before Task 2 gates live-network legacy tests, run offline tests via `make -C tests check TESTS='ftp-mlsd module1 lftp-queue-kill'`.)*
3. **Dynamic Modules Build (`--with-modules --with-api`):**
   ```bash
   make distclean || true
   ./configure --with-modules --with-api && make -j$(nproc) && make check
   ```
4. **Minimal API-Disabled Build (`--without-api`):**
   ```bash
   make distclean || true
   ./configure --without-api && make -j$(nproc) && make check
   ```
5. **AddressSanitizer + UndefinedBehaviorSanitizer (`asan-ubsan`):**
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
6. **Static Analysis (`clang-tidy` on `src/api/` and `tests/api-*.cc`):**
   ```bash
   make distclean || true
   CC=clang CXX=clang++ ./configure --with-api && bear -- make -j$(nproc)
   if ls src/api/*.cc >/dev/null 2>&1; then
     clang-tidy -p compile_commands.json \
       --checks="bugprone-*,clang-analyzer-*,cert-*,security-*,-bugprone-easily-swappable-parameters" \
       --warnings-as-errors="*" src/api/*.cc tests/api-*.cc
   fi
   ```

## 4. Cross-Agent Handoff Protocol (Gemini & Claude)

This repository supports zero-drift handoff between **Gemini** (Antigravity & Gemini CLI via `AGENTS.md` + `.gemini/settings.json`) and **Claude Code** (`CLAUDE.md` importing `@AGENTS.md` + `@docs/superpowers/STATUS.md`, plus `.mcp.json`).

- **On Session Start:** Read `docs/superpowers/STATUS.md` first to identify the active milestone plan, last verified commit, build/sanitizer health, and exact next task.
- **On Every Task Commit:**
  1. Verify all required builds/tests pass and `git status` contains zero unintended tracked diffs or untracked build artifacts.
  2. Mark completed `- [x]` checkboxes in the active plan file under `docs/superpowers/plans/`.
  3. Update `docs/superpowers/STATUS.md` with the completed task, latest test/sanitizer verification summary, and next task up.
  4. Run `. $PROFILE; gh-swap userdocs`, verify `userdocs` authorship, and commit cleanly with `LF` line endings.
