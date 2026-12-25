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

## 3. Build & Verification Commands (`ubuntu:26.04`)

### Docker Builder Setup (Windows / macOS / Linux Host)

```powershell
docker build -t lftp-api-builder:ubuntu-26.04 -f tools/dev/Dockerfile tools/dev
```

### Verification Gates

```bash
bash tools/dev/verify.sh            # all gates: c99 static modules noapi asan tidy cmake
bash tools/dev/verify.sh static     # fast inner loop; any subset works
```

The script runs the gates in parallel, each in its own copy of the working tree in the container (exact configure flags live there), prints one `PASS`/`FAIL` line per gate plus the relevant errors, and writes full logs to `.superpowers/verify/<gate>.log`. From PowerShell, where `bash` may resolve to WSL, use:

```powershell
docker run --rm --network=none -e LFTP_VERIFY_INNER=1 -v "C:/git/userdocs/lftp:/work" -w /work lftp-api-builder:ubuntu-26.04 bash tools/dev/verify.sh static
```

The `cmake` gate builds the CMake presets in `CMakePresets.json` (`static`, `modules`, `noapi`, `asan`) and compares them with Autotools; `tidy` uses the `tidy` preset (`tools/dev/tidy-gate.sh`). A new source file must be added to both `Makefile.am` and `src/sources.cmake` (the gate fails if they differ).

**Alpine (musl):** `bash tools/dev/verify-alpine.sh` builds and tests the CMake presets `static` and `modules` in the image `lftp-api-builder:alpine-3.25` and prints `PASS alpine` or `FAIL alpine` (log: `.superpowers/verify/alpine.log`; `LFTP_VERIFY_JOBS` limits the jobs). It is not part of `verify.sh`. How to build the image: the header of `tools/dev/Dockerfile.alpine`.

**Output discipline:** never stream raw `configure`/`make` output into an agent's context. For one-off container commands, redirect to a file under `.superpowers/` and grep it.

## 4. Cross-Agent Handoff Protocol (Gemini & Claude)

This repository supports zero-drift handoff between **Gemini** (Antigravity & Gemini CLI via `AGENTS.md` + `.gemini/settings.json`) and **Claude Code** (`CLAUDE.md` importing `@AGENTS.md` + `@docs/superpowers/STATUS.md`, plus `.mcp.json`).

- **On Session Start:** Read `docs/superpowers/STATUS.md` first to identify the active milestone plan, last verified commit, build/sanitizer health, and exact next task.
- **On Every Task Commit:**
  1. Verify all required builds/tests pass and `git status` contains zero unintended tracked diffs or untracked build artifacts.
  2. Mark completed `- [x]` checkboxes in the active plan file under `docs/superpowers/plans/`.
  3. Update `docs/superpowers/STATUS.md` with the completed task, a one-line gate result (it loads into every session, so keep the file short; details belong in the task report), and next task up.
  4. Run `. $PROFILE; gh-swap userdocs`, verify `userdocs` authorship, and commit cleanly with `LF` line endings.
