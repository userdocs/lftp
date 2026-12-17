# Native `lftp` API — Milestone 1 (Cross-Agent Tooling, CI, `ApiPolicy` & Settings API) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Establish a zero-drift cross-agent repository layout for seamless Gemini/Claude switching (backed by a reproducible Ubuntu 24.04 Linux build environment), stand up deterministic offline `make check` and self-contained GitHub Actions CI, add `--with-api` Autotools scaffolding for `liblftp-api`, and deliver the startup-sealed `ApiPolicy` security engine, full `ResMgr` Settings API (`SettingsService`), system diagnostics, and public C ABI (`include/lftp/api.h`).

**Architecture:** Milestone 1 implements the repo tooling and foundational C/C++ core of the 8-milestone native `lftp` API roadmap (Milestones 2–8 each receive their own plan file upon prior milestone completion). `AGENTS.md` + `docs/superpowers/STATUS.md` serve as the single source of truth across Gemini (Antigravity / Gemini CLI) and Claude Code, while `liblftp-api.la` links directly against `liblftp-jobs.la` and `liblftp-tasks.la` on `lftp`'s single-threaded `SMTask` model—never invoking `CmdExec::FeedCmd` or `parsecmd`—and enforces a 3-tier `ApiPolicy` on canonical `ResMgr` types before any validator or mutation runs.

**Tech Stack:** C++ (compiled with `-fno-exceptions -fno-rtti`), C99 public ABI header, GNU Autotools (`autoconf`, `automake`, `libtool`, `gnulib`), AddressSanitizer + UndefinedBehaviorSanitizer, `clang-tidy`, SonarQube, GitHub Actions (`ubuntu-24.04`), Docker (`ubuntu:24.04` dev builder image) / WSL Ubuntu.

**Spec:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`

## Global Constraints

- **Git Authorship (`userdocs` ONLY):** Before **every** `git commit`, `git push`, or `gh` CLI call on Windows PowerShell, run `. $PROFILE; gh-swap userdocs` and verify `(git config user.name) -eq "userdocs"` and `(git config user.email) -eq "16525024+userdocs@users.noreply.github.com"`. Never commit as any other user.
- **Cross-Agent Handoff Bookkeeping:** Every task commit must update its completed `- [x]` checkboxes in this plan file and update `docs/superpowers/STATUS.md` (recording completed task, last verified test output, and exact next task) so Gemini and Claude can swap cleanly at any task boundary.
- **LF Line Endings on Windows + Linux Mounts:** All shell scripts, Autotools files, tests, and C/C++ files must use `LF` (`\n`) line endings (enforced via `.gitattributes`). When bootstrapping on a Windows Docker bind mount, always pass `--copy` (`./bootstrap --copy --no-git --gnulib-srcdir=/usr/share/gnulib --skip-po`) so `gnulib` copies files instead of attempting cross-filesystem symlinks.
- **No Exceptions / No RTTI:** All C++ code under `src/api/` and `tests/api-*.cc` must compile cleanly under `-fno-exceptions -fno-rtti -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow` without `try`/`catch`, `throw`, `dynamic_cast`, or `typeid`.
- **Single-Threaded `SMTask` Invariant:** Never spawn `std::thread` or `pthread` threads touching `SMTask`, `Job`, `ResMgr`, `FileAccess`, or `xmalloc`.
- **Zero Raw String Command Parsing:** Never call `CmdExec::FeedCmd()`, `parsecmd`, `system()`, or `popen()` from `liblftp-api`.
- **License:** GPLv3+ header on all new `.h` and `.cc` files matching `lftp` conventions.
- **Build Environment (`lftp-api-builder:ubuntu-24.04` Docker image or Ubuntu 24.04 Linux):** Packages: `gnulib build-essential autoconf automake autopoint libtool pkg-config bison gettext gperf libncurses-dev libreadline-dev libssl-dev libgnutls28-dev libexpat1-dev zlib1g-dev libidn2-dev clang clang-tidy bear git`.
- **Redaction Rule:** Secret values and embedded URL passwords are always masked as `"***"`.

## Review Focus

1. **Interactive TTY hang via `ftp:proxy` (`FtpProxyValidate` -> `GetPass`):** Setting `ftp:proxy` to `"ftp://alice@proxy.example.com"` (username present, password omitted) invokes `GetPass()` in `src/resource.cc:54` and blocks forever on `/dev/tty`; `SettingsService::Set` must reject `ftp:proxy` URLs having `user` without `pass` with `LFTP_API_ERR_INVALID_ARGUMENT` before calling `ResType::Set`. *(Pinned in Task 4)*
2. **Abbreviation & compatibility-alias bypass of `ApiPolicy` (`ResType::FindVar`):** Passing abbreviated names (`"sftp:conn"` -> `"sftp:connect-program"`) or compatibility aliases (`"xfer:log-file"` -> `"log:file"` with closure `"xfer"`) would bypass raw-string blocklists; `SettingsService` must resolve canonical `ResType::name` and effective closure via `ResType::FindVar` before checking `ApiPolicy`. *(Pinned in Task 4)*
3. **Host file-existence oracle via `ResMgr::FileReadable` / `FileExecutable` validators:** Calling `ResType::Set` on blocked settings like `xfer:verify-command` or `ssl:key-file` runs `access()` inside `val_valid` and leaks host path existence in error messages; `SettingsService::Set` must enforce `ApiPolicy::CheckSettingWrite` before invoking `ResType::Set`. *(Pinned in Task 4)*
4. **Symlink, non-existent leaf, and directory-prefix collision in `ApiPolicy::ValidateLocalPath`:** Naive prefix checks allow `/tmp/root-secret` when `/tmp/root` is allowed, `realpath()` alone fails with `ENOENT` on not-yet-created download filenames, and intermediate symlinks (`allowed/link -> /etc`) escape confinement; `ValidateLocalPath` must canonicalize the deepest existing ancestor via `realpath()`, reject `..` or symlinked intermediate escapes, and check a strict `/` boundary against canonical `allowed_local_dirs`. *(Pinned in Task 3)*
5. **Credential leakage in proxy URL settings (`ftp:proxy`, `http:proxy`, `https:proxy`, `hftp:proxy`):** Proxy settings store inline credentials (`"http://user:s3cr3t@proxy.local:3128"`); `ApiPolicy::RedactSettingValue` must mask both full-secret settings (`http:authorization`, `http:cookie`, `ftp:acct`, `ftp:anon-pass`) as `"***"` and the password component of `*:proxy` URLs as `"http://user:***@proxy.local:3128"`. *(Pinned in Task 3 & Task 4)*

---

## File Structure

- **Cross-Agent Repo Tooling & Reproducible Dev Environment (Task 1):**
  - Modify: `.gitignore` — ignore `.superpowers/`, `.claude/settings.local.json`, `.claude/worktrees/`, `.gemini/*.local.*`, `compile_commands.json`, `.cache/`, `.scannerwork/`, and gnulib-generated build artifacts if untracked.
  - Create: `.gitattributes` — enforce `eol=lf` across shell scripts, Autotools files, test scripts, C/C++ sources, YAML, and Markdown.
  - Create: `tools/dev/Dockerfile` — cached `ubuntu:24.04` build & verification image (`lftp-api-builder:ubuntu-24.04`) with all Autotools, `gnulib`, compilers, sanitizers, `clang-tidy`, and `bear`.
  - Create: `AGENTS.md` — canonical single-source project instructions loaded natively by Antigravity/Gemini and imported by Claude Code.
  - Create: `CLAUDE.md` — `@AGENTS.md` + `@docs/superpowers/STATUS.md` import entrypoint for Claude Code.
  - Create: `.gemini/settings.json` — configures Gemini CLI to load `AGENTS.md` without needing a duplicate `GEMINI.md`.
  - Create: `.mcp.json` — configures `context7` (`npx -y @upstash/context7-mcp`) for Claude Code workspace parity.
  - Create: `.agents/skills/lftp-dev-workflow/SKILL.md` & `.claude/skills/lftp-dev-workflow/SKILL.md` — shared runbook skill for `gh-swap userdocs`, Docker/WSL build+test commands, and handoff updates.
  - Create: `docs/superpowers/STATUS.md` — live cross-agent progress and handoff ledger.
- **Test & CI Foundation (Task 2):**
  - Modify: `tests/ftp-list.cc`, `tests/ftp-cls-l.cc`, `tests/http-get.cc`, `tests/lftp-https-get` — skip with Automake exit code `77` unless `LFTP_RUN_LIVE_NET_TESTS=1`.
  - Create: `.github/workflows/ci.yml` — self-contained GitHub Actions workflow (`build-matrix`, `asan-ubsan`, `clang-tidy`, conditional `sonarqube`) with least-privilege `permissions: contents: read`.
- **Build Plumbing, Error Taxonomy & Security Policy (Task 3):**
  - Modify: `configure.ac`, `Makefile.am`, `src/Makefile.am`, `tests/Makefile.am` — `--with-api` option (default `yes`), `WITH_API` conditional, `liblftp-api.la` target, header installation, and API unit test targets.
  - Create: `include/lftp/api.h` — public C99/`extern "C"` ABI types, error/tier enums, and error helpers.
  - Create: `src/api/ApiStatus.h`, `src/api/ApiStatus.cc` — internal `ApiStatus` value type and HTTP status / error name helpers.
  - Create: `src/api/ApiPolicy.h`, `src/api/ApiPolicy.cc` — sealable 3-tier capability guard, setting classifier, local path confinement, and secret/URL redactor.
  - Create: `tests/api-policy.cc` — unit tests for `ApiStatus` and `ApiPolicy`.
- **Settings Service over `ResMgr` (Task 4):**
  - Create: `src/api/SettingsService.h`, `src/api/SettingsService.cc` — schema inspection, closure-aware query/list, canonical policy-checked set/unset, anti-`GetPass` guard, and atomic rollback batch mutation.
  - Create: `tests/api-settings.cc` — unit tests for `SettingsService` and Review Focus items #1–#3, #5.
- **Core Context, System Diagnostics & Public C ABI (Task 5):**
  - Modify: `include/lftp/api.h` — add opaque `lftp_api_ctx_t` lifecycle, policy, stepping, system diagnostics, and settings C ABI declarations.
  - Create: `src/api/ApiContext.h`, `src/api/ApiContext.cc` — owns `ApiPolicy` and `SettingsService`, provides `SMTask` stepping, system/capability/task/debug diagnostics, and implements all `extern "C"` functions in `include/lftp/api.h`.
  - Create: `tests/api-c-abi.cc` — black-box C ABI test linking only `include/lftp/api.h` + `liblftp-api.la`.

---

### Task 1: Cross-Agent (Gemini & Claude) Repo Tooling, Dev Image & Handoff Ledger

**Files:**
- Modify: `.gitignore:1-47`
- Create: `.gitattributes`
- Create: `tools/dev/Dockerfile`
- Create: `AGENTS.md`
- Create: `CLAUDE.md`
- Create: `.gemini/settings.json`
- Create: `.mcp.json`
- Create: `.agents/skills/lftp-dev-workflow/SKILL.md`
- Create: `.claude/skills/lftp-dev-workflow/SKILL.md`
- Create: `docs/superpowers/STATUS.md`

**Interfaces:**
- Consumes: Approved spec `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md` Section 6.5 and local Docker `ubuntu:24.04` base image.
- Produces:
  - Reusable local Docker builder image `lftp-api-builder:ubuntu-24.04` invoked via:
    `docker run --rm -v "C:/git/userdocs/lftp:/work" -w /work lftp-api-builder:ubuntu-24.04 bash -lc "<cmd>"`
  - Single-source cross-agent config (`AGENTS.md`, `CLAUDE.md`, `.gemini/settings.json`, `.mcp.json`, `.agents/skills/lftp-dev-workflow/SKILL.md`, `.claude/skills/lftp-dev-workflow/SKILL.md`, `docs/superpowers/STATUS.md`).

- [x] **Step 1: Add `.gitattributes` and update `.gitignore` (including gnulib/autotools & agent scratch paths)**

1. Create `.gitattributes` enforcing `text=auto eol=lf` on `*`, and explicit `text eol=lf` on `*.sh`, `*.ac`, `*.am`, `*.m4`, `*.c`, `*.cc`, `*.h`, `*.md`, `*.yml`, `*.yaml`, `*.json`, `bootstrap`, `bootstrap.conf`, `autogen.sh`, and `tests/*`.
2. Append to `.gitignore`:
   - Agent & IDE scratch: `.superpowers/`, `.claude/settings.local.json`, `.claude/worktrees/`, `.gemini/*.local.*`, `compile_commands.json`, `.cache/`, `.scannerwork/`, `.worktrees/`
   - Note: check `git status` after running `./bootstrap` in Step 4 so any newly generated untracked gnulib/autotools files in `lib/`, `m4/`, `build-aux/`, or `po/` that upstream does not track are either cleaned with `make maintainer-clean` or listed cleanly in `.gitignore` (verify against existing tracked files with `git ls-files` so no tracked file is ignored!).

- [x] **Step 2: Create `tools/dev/Dockerfile` and build `lftp-api-builder:ubuntu-24.04`**

`tools/dev/Dockerfile`:
```dockerfile
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
    gnulib build-essential autoconf automake autopoint libtool pkg-config \
    gettext gperf libncurses-dev libreadline-dev libssl-dev libgnutls28-dev \
    libexpat1-dev zlib1g-dev libidn2-dev clang clang-tidy bear git ca-certificates \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /work
```
Build image:
```powershell
docker build -t lftp-api-builder:ubuntu-24.04 -f tools/dev/Dockerfile tools/dev
```
Expected: Image `lftp-api-builder:ubuntu-24.04` builds with exit code `0`.

- [x] **Step 3: Author `AGENTS.md`, `CLAUDE.md`, `.gemini/settings.json`, `.mcp.json`, skills, and `docs/superpowers/STATUS.md`**

1. `AGENTS.md` (concise, < 180 lines):
   - Project goal & architecture summary (native `liblftp-api` + opt-in `SMTask` HTTP/JSON/SSE daemon; link to `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`).
   - Non-negotiable rules: (a) `gh-swap userdocs` + `git config user.name == userdocs` before any commit/push/gh command; (b) Security #1 (`ApiPolicy` capability tiers, zero `CmdExec::FeedCmd` / `parsecmd` on API inputs, secret/URL password redaction `"***"`); (c) `-fno-exceptions -fno-rtti` and single-threaded `SMTask` only; (d) `LF` line endings only.
   - Exact Docker (`lftp-api-builder:ubuntu-24.04`) & native Ubuntu 24.04 commands for bootstrap (`./bootstrap --copy --no-git --gnulib-srcdir=/usr/share/gnulib --skip-po`), static build, `--with-modules`, `--without-api`, ASan+UBSan, and `clang-tidy`.
   - Cross-agent handoff protocol: read `docs/superpowers/STATUS.md` first on session start; update plan `- [x]` checkboxes and `docs/superpowers/STATUS.md` on every task commit.
2. `CLAUDE.md`:
   ```markdown
   @AGENTS.md

   ## Current Handoff State
   @docs/superpowers/STATUS.md
   ```
3. `.gemini/settings.json`:
   ```json
   {
     "context": {
       "fileName": ["AGENTS.md", "GEMINI.md"]
     }
   }
   ```
4. `.mcp.json`:
   ```json
   {
     "mcpServers": {
       "context7": {
         "command": "npx",
         "args": ["-y", "@upstash/context7-mcp"]
       }
     }
   }
   ```
5. `.agents/skills/lftp-dev-workflow/SKILL.md` (with `name: lftp-dev-workflow` and third-person `description` in YAML frontmatter) documenting the step-by-step pre-commit `gh-swap userdocs` check, the 5-way build/test/ASan/`clang-tidy` verification commands, and the `STATUS.md` handoff update procedure.
6. `.claude/skills/lftp-dev-workflow/SKILL.md` (same YAML frontmatter `name: lftp-dev-workflow` and `description`, instructing Claude Code to read and follow `.agents/skills/lftp-dev-workflow/SKILL.md` verbatim so zero rules are duplicated and no Windows symlinks are required).
7. `docs/superpowers/STATUS.md`: records active branch `feat/native-api`, spec path, Milestone 1 plan path, Milestone roadmap summary (1–8), Task 1 completed status, and Task 2 as next up.

- [x] **Step 4: Verify baseline `lftp` bootstrap, build, and offline tests inside `lftp-api-builder:ubuntu-24.04`**

Run:
```powershell
docker run --rm -v "C:/git/userdocs/lftp:/work" -w /work lftp-api-builder:ubuntu-24.04 bash -lc "./bootstrap --copy --no-git --gnulib-srcdir=/usr/share/gnulib --skip-po && ./configure -q && make -j`$(nproc) && make -C tests check TESTS='ftp-mlsd module1 lftp-queue-kill'"
```
Expected: `PASS: ftp-mlsd`, `PASS: module1`, `PASS: lftp-queue-kill`, `FAIL: 0`. Ensure any untracked bootstrap-generated files (`lib/`, `m4/`, `po/`, etc.) are ignored in `.gitignore` (after checking `git status --ignored` and `git diff` on tracked files) or cleaned so `git status` shows **only** the intended Task 1 files!

- [x] **Step 5: Update Task 1 checkboxes & `STATUS.md`, and commit under `userdocs`**

Run in PowerShell:
```powershell
. $PROFILE; gh-swap userdocs
if ((git config user.name) -ne "userdocs") { throw "Abort: git user is not userdocs" }
git add .gitignore .gitattributes tools/dev/Dockerfile AGENTS.md CLAUDE.md .gemini/settings.json .mcp.json .agents/skills/lftp-dev-workflow/SKILL.md .claude/skills/lftp-dev-workflow/SKILL.md docs/superpowers/STATUS.md docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md
git commit -m "chore(agents): add cross-agent Gemini/Claude repo layout and Ubuntu 24.04 dev image"
```

---

### Task 2: Deterministic Offline Test Gating & Self-Contained GitHub Actions CI

**Files:**
- Modify: `tests/ftp-list.cc:12-16`
- Modify: `tests/ftp-cls-l.cc:7-11`
- Modify: `tests/http-get.cc:8-12`
- Modify: `tests/lftp-https-get:1-4`
- Create: `.github/workflows/ci.yml`
- Modify: `docs/superpowers/STATUS.md`, `docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`

**Interfaces:**
- Consumes: `lftp-api-builder:ubuntu-24.04` from Task 1; Automake `TESTS` runner (`exit 77` = `SKIP`).
- Produces: Deterministic offline `make check` (`0` failures without internet) when `LFTP_RUN_LIVE_NET_TESTS` is unset; opt-in live execution when `LFTP_RUN_LIVE_NET_TESTS=1`; `.github/workflows/ci.yml` executing `build-matrix`, `asan-ubsan`, `clang-tidy`, and conditional `sonarqube`.

- [x] **Step 1: Gate the 4 live-internet tests behind `LFTP_RUN_LIVE_NET_TESTS=1`**

In `tests/ftp-list.cc`, `tests/ftp-cls-l.cc`, and `tests/http-get.cc` (`#include <stdlib.h>` and `<string.h>`), at the very top of `main`:
```cpp
   const char *live = getenv("LFTP_RUN_LIVE_NET_TESTS");
   if(!live || strcmp(live, "1") != 0)
      return 77;
```
In `tests/lftp-https-get` right after `#!/bin/sh`:
```sh
if [ "${LFTP_RUN_LIVE_NET_TESTS:-0}" != "1" ]; then
   exit 77
fi
```

- [x] **Step 2: Run full `make check` with `--network=none` in Docker to prove 100% offline determinism**

Run:
```powershell
docker run --rm --network=none -v "C:/git/userdocs/lftp:/work" -w /work lftp-api-builder:ubuntu-24.04 bash -lc "unset LFTP_RUN_LIVE_NET_TESTS && make -j`$(nproc) && make check"
```
Expected: `PASS: ftp-mlsd`, `PASS: module1`, `PASS: lftp-queue-kill`, `SKIP: ftp-list`, `SKIP: ftp-cls-l`, `SKIP: http-get`, `SKIP: lftp-https-get`, `FAIL: 0` even with `--network=none`!

- [x] **Step 3: Create `.github/workflows/ci.yml` and validate YAML & workflow security**

Define top-level `permissions: contents: read` and triggers on `push` (`master`, `feat/**`) and `pull_request` on `ubuntu-24.04` with 4 jobs:
1. `build-matrix`: matrix over `compiler: [{cc: gcc, cxx: g++}, {cc: clang, cxx: clang++}]` and `configure_flags: ["--with-api", "--with-modules --with-api", "--without-api"]` (note: before Task 3 lands `--with-api` in `configure.ac`, `configure` accepts `--with-*` flags with a harmless unrecognized-option warning; Task 3 wires the `AC_ARG_WITH([api])` macro!), installing the Global Constraints apt packages, running `./bootstrap --copy --no-git --gnulib-srcdir=/usr/share/gnulib --skip-po`, `CC=${{ matrix.compiler.cc }} CXX=${{ matrix.compiler.cxx }} ./configure ${{ matrix.configure_flags }}`, `make -j$(nproc)`, and `make check`.
2. `asan-ubsan`: `CC=clang CXX=clang++ CFLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" CXXFLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" LDFLAGS="-fsanitize=address,undefined"`, `./configure --with-api`, `make -j$(nproc)`, and `ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 make check`.
3. `clang-tidy`: configures with `CC=clang CXX=clang++`, captures compilation database with `bear -- make -j$(nproc)`, and runs `if ls src/api/*.cc >/dev/null 2>&1; then clang-tidy -p compile_commands.json --checks="bugprone-*,clang-analyzer-*,cert-*,security-*,-bugprone-easily-swappable-parameters" --warnings-as-errors="*" src/api/*.cc tests/api-*.cc; fi`.
4. `sonarqube`: `if: ${{ secrets.SONAR_TOKEN != '' }}` — checks `[ -f sonar-project.properties ]` and runs `SonarSource/sonarqube-scan-action@v5` with `SONAR_TOKEN` when present.

If `ghcr.io/zizmorcore/zizmor:latest` is available locally, run `docker run --rm -v "C:/git/userdocs/lftp:/work" -w /work ghcr.io/zizmorcore/zizmor:latest .github/workflows/ci.yml` to verify zero high/medium GitHub Actions security issues.

- [x] **Step 4: Update Task 2 checkboxes & `STATUS.md`, and commit under `userdocs`**

Run in PowerShell:
```powershell
. $PROFILE; gh-swap userdocs
if ((git config user.name) -ne "userdocs") { throw "Abort: git user is not userdocs" }
git add tests/ftp-list.cc tests/ftp-cls-l.cc tests/http-get.cc tests/lftp-https-get .github/workflows/ci.yml docs/superpowers/STATUS.md docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md
git commit -m "ci(api): gate live-internet legacy tests and add GitHub Actions CI"
```

---

### Task 3: `--with-api` Build Plumbing, Error Taxonomy & `ApiPolicy` Security Engine

**Files:**
- Modify: `configure.ac:220-235`
- Modify: `Makefile.am:33-44`
- Modify: `src/Makefile.am:1-25,94-105`
- Modify: `tests/Makefile.am:1-33`
- Create: `include/lftp/api.h`
- Create: `src/api/ApiStatus.h`
- Create: `src/api/ApiStatus.cc`
- Create: `src/api/ApiPolicy.h`
- Create: `src/api/ApiPolicy.cc`
- Test: `tests/api-policy.cc`
- Modify: `docs/superpowers/STATUS.md`, `docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`

**Interfaces:**
- Consumes: `xstring`, `xstring_c`, `xarray`, `ParsedURL` (`src/url.h`), `ResMgr` (`src/ResMgr.h`).
- Produces:
  - In `include/lftp/api.h` (`extern "C"`):
    ```c
    typedef enum lftp_api_err {
       LFTP_API_OK = 0,
       LFTP_API_ERR_INVALID_ARGUMENT = 1,
       LFTP_API_ERR_UNAUTHORIZED = 2,
       LFTP_API_ERR_POLICY_DENIED = 3,
       LFTP_API_ERR_NOT_FOUND = 4,
       LFTP_API_ERR_CONFLICT = 5,
       LFTP_API_ERR_PAYLOAD_TOO_LARGE = 6,
       LFTP_API_ERR_RATE_LIMITED = 7,
       LFTP_API_ERR_REMOTE_PROTOCOL = 8,
       LFTP_API_ERR_TIMEOUT = 9,
       LFTP_API_ERR_INTERNAL = 10
    } lftp_api_err_t;

    typedef enum lftp_api_tier {
       LFTP_API_TIER_1_SAFE = 1,
       LFTP_API_TIER_2_SENSITIVE_FS_TLS = 2,
       LFTP_API_TIER_3_HOST_EXEC = 3
    } lftp_api_tier_t;

    int lftp_api_err_http_status(lftp_api_err_t err);
    const char *lftp_api_err_name(lftp_api_err_t err);
    ```
  - In `src/api/ApiStatus.h` (`namespace lftp_api`):
    ```cpp
    struct ApiStatus {
       lftp_api_err_t code;
       xstring_c message;
       xstring_c field;
       int sys_errno;

       ApiStatus();
       bool ok() const { return code == LFTP_API_OK; }
       static ApiStatus Ok();
       static ApiStatus Error(lftp_api_err_t c, const char *msg, const char *fld = 0, int err_no = 0);
    };
    ```
  - In `src/api/ApiPolicy.h` (`namespace lftp_api`):
    ```cpp
    class ApiPolicy {
    public:
       ApiPolicy();
       ~ApiPolicy();

       void Seal();
       bool IsSealed() const { return sealed; }

       ApiStatus SetAllowTlsTrustMutation(bool allow);
       ApiStatus SetAllowHostExec(bool allow);
       ApiStatus AddAllowedLocalDir(const char *dir_path);
       ApiStatus ClearAllowedLocalDirs();
       bool AllowsTlsTrustMutation() const { return allow_tls_trust_mutation; }
       bool AllowsHostExec() const { return allow_host_exec; }

       static lftp_api_tier_t ClassifySetting(const char *canonical_name);
       static bool IsSecretSetting(const char *canonical_name);
       static bool IsUrlCredentialSetting(const char *canonical_name);

       ApiStatus CheckSettingWrite(const char *canonical_name, const char *closure, const char *new_value) const;
       ApiStatus ValidateLocalPath(const char *input_path, xstring_c *canonical_out = 0) const;

       static void RedactUrl(const char *raw_url, xstring &out);
       static void RedactSettingValue(const char *canonical_name, const char *raw_value, xstring &out);
    };
    ```

- [ ] **Step 1: Write the failing test `tests/api-policy.cc`**

Cover all `ApiStatus` and `ApiPolicy` contracts, including Review Focus #4 and #5:
```cpp
#include <config.h>
#include <assert.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "lftp/api.h"
#include "api/ApiStatus.h"
#include "api/ApiPolicy.h"

char *program_name;

static void test_error_mapping() {
   assert(lftp_api_err_http_status(LFTP_API_OK) == 200);
   assert(lftp_api_err_http_status(LFTP_API_ERR_INVALID_ARGUMENT) == 400);
   assert(lftp_api_err_http_status(LFTP_API_ERR_UNAUTHORIZED) == 401);
   assert(lftp_api_err_http_status(LFTP_API_ERR_POLICY_DENIED) == 403);
   assert(lftp_api_err_http_status(LFTP_API_ERR_NOT_FOUND) == 404);
   assert(lftp_api_err_http_status(LFTP_API_ERR_REMOTE_PROTOCOL) == 502);
}

static void test_tier_classification_and_seal() {
   using namespace lftp_api;
   assert(ApiPolicy::ClassifySetting("net:limit-rate") == LFTP_API_TIER_1_SAFE);
   assert(ApiPolicy::ClassifySetting("ssl:key-file") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("ssl:verify-certificate") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("log:file") == LFTP_API_TIER_2_SENSITIVE_FS_TLS);
   assert(ApiPolicy::ClassifySetting("sftp:connect-program") == LFTP_API_TIER_3_HOST_EXEC);
   assert(ApiPolicy::ClassifySetting("xfer:verify-command") == LFTP_API_TIER_3_HOST_EXEC);
   assert(ApiPolicy::ClassifySetting("module:path") == LFTP_API_TIER_3_HOST_EXEC);
   assert(ApiPolicy::ClassifySetting("cmd:at-exit") == LFTP_API_TIER_3_HOST_EXEC);
   assert(ApiPolicy::ClassifySetting("cmd:at-queue-finish") == LFTP_API_TIER_3_HOST_EXEC);

   ApiPolicy p;
   p.Seal();
   assert(!p.SetAllowHostExec(true).ok());
   assert(p.SetAllowHostExec(true).code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingWrite("sftp:connect-program", 0, "/bin/evil").code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingWrite("ssl:verify-certificate", 0, "no").code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingWrite("api:token-file", 0, "/tmp/tok").code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingWrite("net:max-retries", 0, "5").ok());
}

static void test_local_path_confinement() {
   using namespace lftp_api;
   char tmpl[] = "/tmp/lftp-api-pol-XXXXXX";
   char *base = mkdtemp(tmpl);
   assert(base != 0);

   xstring allowed_dir; allowed_dir.setf("%s/root", base);
   xstring sibling_dir; sibling_dir.setf("%s/root-secret", base);
   xstring outside_dir; outside_dir.setf("%s/outside", base);
   xstring sym_escape;  sym_escape.setf("%s/root/escape", base);
   assert(mkdir(allowed_dir, 0700) == 0);
   assert(mkdir(sibling_dir, 0700) == 0);
   assert(mkdir(outside_dir, 0700) == 0);
   assert(symlink(outside_dir, sym_escape) == 0);

   ApiPolicy p;
   assert(p.ClearAllowedLocalDirs().ok());
   assert(p.AddAllowedLocalDir(allowed_dir).ok());
   p.Seal();

   // Non-existent leaf file inside allowed_dir must SUCCEED
   xstring new_leaf; new_leaf.setf("%s/subdir/new-download.iso", allowed_dir.get());
   xstring_c canon;
   assert(p.ValidateLocalPath(new_leaf, &canon).ok());

   // Prefix collision (/tmp/.../root-secret vs /tmp/.../root) must FAIL
   xstring sib_file; sib_file.setf("%s/steal.txt", sibling_dir.get());
   assert(p.ValidateLocalPath(sib_file).code == LFTP_API_ERR_POLICY_DENIED);

   // Dot-dot traversal must FAIL
   xstring dotdot; dotdot.setf("%s/../outside/file.txt", allowed_dir.get());
   assert(p.ValidateLocalPath(dotdot).code == LFTP_API_ERR_POLICY_DENIED);

   // Intermediate symlink pointing outside allowed_dir must FAIL
   xstring via_sym; via_sym.setf("%s/escape/pwn.txt", allowed_dir.get());
   assert(p.ValidateLocalPath(via_sym).code == LFTP_API_ERR_POLICY_DENIED);

   // xfer:destination-directory write must honor ValidateLocalPath
   assert(p.CheckSettingWrite("xfer:destination-directory", 0, sibling_dir).code == LFTP_API_ERR_POLICY_DENIED);
   assert(p.CheckSettingWrite("xfer:destination-directory", 0, allowed_dir).ok());

   unlink(sym_escape);
   rmdir(outside_dir);
   rmdir(sibling_dir);
   rmdir(allowed_dir);
   rmdir(base);
}

static void test_redaction() {
   using namespace lftp_api;
   xstring out;
   ApiPolicy::RedactSettingValue("http:authorization", "Basic dXNlcjpwYXNz", out);
   assert(!strcmp(out, "***"));

   ApiPolicy::RedactSettingValue("http:proxy", "http://alice:TopSecret123@proxy.internal:3128", out);
   assert(strstr(out, "TopSecret123") == 0);
   assert(strstr(out, "alice:***@proxy.internal:3128") != 0);

   ApiPolicy::RedactSettingValue("ftp:anon-user", "anonymous", out);
   assert(!strcmp(out, "anonymous"));
}

int main(int argc, char **argv) {
   (void)argc;
   program_name = argv[0];
   test_error_mapping();
   test_tier_classification_and_seal();
   test_local_path_confinement();
   test_redaction();
   return 0;
}
```

- [ ] **Step 2: Wire `--with-api` in `configure.ac`, `Makefile.am`, `src/Makefile.am`, and `tests/Makefile.am`, then verify `make -C tests api-policy` fails (RED)**

1. `configure.ac`: add `AC_ARG_WITH([api], AS_HELP_STRING([--without-api], [disable built-in programmatic API (default: enabled)]), [with_api=$withval], [with_api=yes])`, `AM_CONDITIONAL([WITH_API], [test "$with_api" = yes])`, and `if test "$with_api" = yes; then AC_DEFINE([WITH_API], [1], [Define to 1 to build native lftp API]) fi`.
2. `src/Makefile.am`: add `AUTOMAKE_OPTIONS = subdir-objects` and update `AM_CPPFLAGS = -I$(top_srcdir)/include -I$(top_srcdir)/src -I$(top_srcdir)/lib -I$(top_srcdir)/trio`; when `WITH_API`, append `liblftp-api.la` to `lib_LTLIBRARIES`, set `pkginclude_HEADERS = $(top_srcdir)/include/lftp/api.h`, set `liblftp_api_la_CXXFLAGS = $(AM_CXXFLAGS) -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow`, `liblftp_api_la_SOURCES = api/ApiStatus.h api/ApiStatus.cc api/ApiPolicy.h api/ApiPolicy.cc`, and `liblftp_api_la_LIBADD = liblftp-jobs.la liblftp-tasks.la`.
3. `Makefile.am`: include `--without-api` and `--with-modules --with-api` in `release-check`.
4. `tests/Makefile.am`: add `-I$(top_srcdir)/include` to `AM_CPPFLAGS`; when `WITH_API`, append `api-policy` to `check_PROGRAMS`, with `api_policy_SOURCES = api-policy.cc` and `api_policy_LDADD = $(top_builddir)/src/liblftp-api.la $(LIBJOBS) $(LIBTASKS)`.

Run `./bootstrap --copy --no-git --gnulib-srcdir=/usr/share/gnulib --skip-po && ./configure -q --with-api && make -C tests api-policy` in `lftp-api-builder:ubuntu-24.04`.
Expected: FAIL (`lftp/api.h` / `api/ApiPolicy.h` not found).

- [ ] **Step 3: Implement `include/lftp/api.h`, `src/api/ApiStatus.{h,cc}`, and `src/api/ApiPolicy.{h,cc}`**

Key rules pinned by the spec:
- `ApiPolicy()` initializes `allowed_local_dirs` to `realpath(".", ...)` if available so local paths default to the startup working directory until reconfigured before `Seal()`.
- Any mutator (`SetAllowTlsTrustMutation`, `SetAllowHostExec`, `AddAllowedLocalDir`, `ClearAllowedLocalDirs`) returns `LFTP_API_ERR_POLICY_DENIED` once `sealed == true`.
- `ClassifySetting` classifies:
  - Tier 3: `sftp:connect-program`, `sftp:server-program`, `fish:connect-program`, `fish:shell`, `xfer:verify-command`, `module:path`, `dns:use-fork`, and any `cmd:at-*` setting (`strncmp(name, "cmd:at-", 7) == 0`).
  - Tier 2: `ssl:ca-file`, `ssl:ca-path`, `ssl:crl-file`, `ssl:crl-path`, `ssl:cert-file`, `ssl:key-file`, `ssl:verify-certificate`, `ssl:check-hostname`, `ssl:priority`, `log:file`, `xfer:log-file`, plus any `api:*` prefix (`CheckSettingWrite` always rejects `api:*` writes with `LFTP_API_ERR_POLICY_DENIED`).
  - Tier 1: all other settings; if `canonical_name` is `"xfer:destination-directory"` and `new_value` is non-empty, `CheckSettingWrite` delegates to `ValidateLocalPath(new_value)`.
- `ValidateLocalPath`: reject empty paths; convert relative paths against current working directory; reject any raw or normalized `..` traversal segment; walk upward from full path to find the deepest existing directory/entry, resolve it via `realpath()`, verify that none of the remaining non-existent path segments are `".."` or empty, join canonical ancestor + remaining segments, and verify it equals an entry in `allowed_local_dirs` or starts with `allowed_dir + "/"` (handling `"/"` root cleanly).
- `RedactSettingValue`: return `""` for null/empty values; return `"***"` when `IsSecretSetting` matches (`http:authorization`, `http:cookie`, `http:set-cookies`, `ftp:acct`, `ftp:anon-pass`, or `strstr(name, "token")` / `strstr(name, "pass")`); when `IsUrlCredentialSetting` matches (`ftp:proxy`, `http:proxy`, `https:proxy`, `hftp:proxy`), parse via `ParsedURL`, replace non-empty `url.pass` with `"***"`, and reconstruct via `url.CombineTo(...)`.

- [ ] **Step 4: Build and run `tests/api-policy` (GREEN) under `--with-api` and verify `--without-api`**

Run in `lftp-api-builder:ubuntu-24.04`:
```bash
make -j"$(nproc)" && make check
```
Expected: `PASS: api-policy` and `FAIL: 0`. Also verify `./configure -q --without-api && make -j"$(nproc)" && make check` succeeds without building `api-policy`, then restore `./configure -q --with-api && make -j"$(nproc)"`.

- [ ] **Step 5: Update Task 3 checkboxes & `STATUS.md`, and commit under `userdocs`**

Run in PowerShell:
```powershell
. $PROFILE; gh-swap userdocs
if ((git config user.name) -ne "userdocs") { throw "Abort: git user is not userdocs" }
git add configure.ac Makefile.am src/Makefile.am tests/Makefile.am include/lftp/api.h src/api/ApiStatus.h src/api/ApiStatus.cc src/api/ApiPolicy.h src/api/ApiPolicy.cc tests/api-policy.cc docs/superpowers/STATUS.md docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md
git commit -m "feat(api): add --with-api build target, ApiStatus, and ApiPolicy engine"
```

---

### Task 4: `SettingsService` (`ResMgr` Full Parity, Canonical Policy Guard & Atomic Batch)

**Files:**
- Modify: `src/Makefile.am` (append `api/SettingsService.h api/SettingsService.cc` to `liblftp_api_la_SOURCES`)
- Modify: `tests/Makefile.am` (append `api-settings` to `check_PROGRAMS` under `WITH_API`)
- Create: `src/api/SettingsService.h`
- Create: `src/api/SettingsService.cc`
- Test: `tests/api-settings.cc`
- Modify: `docs/superpowers/STATUS.md`, `docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`

**Interfaces:**
- Consumes: `ApiStatus`, `ApiPolicy`, `ResMgr` / `ResType` (`src/ResMgr.h`).
- Produces in `src/api/SettingsService.h` (`namespace lftp_api`):
  ```cpp
  struct ApiSettingSchema {
     xstring_c name;
     xstring_c default_value;   // redacted via ApiPolicy
     xstring_c value_type;      // "bool","tri_bool","number","unumber","float","time_interval","range","eregexp","ipv4","ipv6","unumber_pair","charset","path","string"
     lftp_api_tier_t tier;
     bool writable;
     bool accepts_closure;
     bool requires_closure;
  };

  struct ApiSettingEntry {
     xstring_c name;
     xstring_c closure;         // null if global
     xstring_c effective_value; // redacted via ApiPolicy
     xstring_c default_value;   // redacted via ApiPolicy
     lftp_api_tier_t tier;
     bool is_overridden;
     bool writable;
  };

  struct ApiSettingMutation {
     xstring_c name;
     xstring_c closure;
     xstring_c value;           // null or unset=true to reset override
     bool unset;
     ApiSettingMutation() : unset(false) {}
  };

  class SettingsService {
     const ApiPolicy &policy;
  public:
     explicit SettingsService(const ApiPolicy &pol);

     ApiStatus ListSchema(xarray_p<ApiSettingSchema> &out) const;
     ApiStatus Get(const char *name, const char *closure, ApiSettingEntry *out) const;
     ApiStatus List(bool include_defaults, xarray_p<ApiSettingEntry> &out) const;
     ApiStatus Set(const char *name, const char *closure, const char *value);
     ApiStatus Unset(const char *name, const char *closure);
     ApiStatus ApplyBatch(const ApiSettingMutation *items, int count);
  };
  ```

- [ ] **Step 1: Write the failing test `tests/api-settings.cc`**

Pin full CRUD, closure overrides, atomic batch rollback, and Review Focus #1, #2, #3, and #5:
```cpp
#include <config.h>
#include <assert.h>
#include <string.h>
#include "api/ApiPolicy.h"
#include "api/SettingsService.h"

char *program_name;

static void test_schema_and_crud() {
   using namespace lftp_api;
   ApiPolicy policy;
   policy.Seal();
   SettingsService svc(policy);

   xarray_p<ApiSettingSchema> schema;
   assert(svc.ListSchema(schema).ok());
   assert(schema.count() > 50);

   // Closure-scoped set, get, unset
   assert(svc.Set("net:max-retries", "mirror.example.org", "7").ok());
   ApiSettingEntry entry;
   assert(svc.Get("net:max-retries", "mirror.example.org", &entry).ok());
   assert(!strcmp(entry.name, "net:max-retries"));
   assert(!strcmp(entry.effective_value, "7"));
   assert(entry.is_overridden);

   // Global remains default ("1000")
   ApiSettingEntry global_entry;
   assert(svc.Get("net:max-retries", 0, &global_entry).ok());
   assert(!strcmp(global_entry.effective_value, "1000"));

   assert(svc.Unset("net:max-retries", "mirror.example.org").ok());
   assert(svc.Get("net:max-retries", "mirror.example.org", &entry).ok());
   assert(!strcmp(entry.effective_value, "1000"));
   assert(!entry.is_overridden);
}

static void test_review_focus_security_guards() {
   using namespace lftp_api;
   ApiPolicy policy;
   policy.Seal();
   SettingsService svc(policy);

   // Review Focus #1: ftp:proxy with username and NO password must NOT call GetPass() on /dev/tty
   ApiStatus st = svc.Set("ftp:proxy", 0, "ftp://alice@proxy.example.com:2121");
   assert(st.code == LFTP_API_ERR_INVALID_ARGUMENT);

   // ftp:proxy WITH password succeeds and Review Focus #5 redacts password on Get/List
   assert(svc.Set("ftp:proxy", 0, "ftp://alice:Secret99@proxy.example.com:2121").ok());
   ApiSettingEntry proxy_entry;
   assert(svc.Get("ftp:proxy", 0, &proxy_entry).ok());
   assert(strstr(proxy_entry.effective_value, "Secret99") == 0);
   assert(strstr(proxy_entry.effective_value, "alice:***@proxy.example.com:2121") != 0);
   assert(svc.Unset("ftp:proxy", 0).ok());

   // Review Focus #2: abbreviated name ("sftp:conn") and alias ("xfer:log-file") cannot bypass Tier 2/3 blocklist
   assert(svc.Set("sftp:conn", 0, "/bin/sh").code == LFTP_API_ERR_POLICY_DENIED);
   assert(svc.Set("xfer:log-file", 0, "/tmp/hijack.log").code == LFTP_API_ERR_POLICY_DENIED);

   // Review Focus #3: blocked FileExecutable / FileReadable settings must return POLICY_DENIED before probing host filesystem
   ApiStatus probe = svc.Set("xfer:verify-command", 0, "/nonexistent/secret/probe/binary");
   assert(probe.code == LFTP_API_ERR_POLICY_DENIED);
   assert(strstr(probe.message, "No such file") == 0);
}

static void test_atomic_batch_rollback() {
   using namespace lftp_api;
   ApiPolicy policy;
   policy.Seal();
   SettingsService svc(policy);

   assert(svc.Set("net:max-retries", 0, "12").ok());
   ApiSettingMutation batch[2];
   batch[0].name.set("net:max-retries");
   batch[0].value.set("42");
   batch[1].name.set("sftp:connect-program"); // Tier 3 denied -> triggers rollback of batch[0]
   batch[1].value.set("/bin/false");

   ApiStatus st = svc.ApplyBatch(batch, 2);
   assert(st.code == LFTP_API_ERR_POLICY_DENIED);

   ApiSettingEntry after;
   assert(svc.Get("net:max-retries", 0, &after).ok());
   assert(!strcmp(after.effective_value, "12"));
   assert(svc.Unset("net:max-retries", 0).ok());
}

int main(int argc, char **argv) {
   (void)argc;
   program_name = argv[0];
   test_schema_and_crud();
   test_review_focus_security_guards();
   test_atomic_batch_rollback();
   return 0;
}
```

- [ ] **Step 2: Update `src/Makefile.am` and `tests/Makefile.am`, then run build to confirm test fails (RED)**

Run in `lftp-api-builder:ubuntu-24.04`: `make -C tests api-settings`
Expected: FAIL (`api/SettingsService.h: No such file or directory`).

- [ ] **Step 3: Implement `src/api/SettingsService.h` and `src/api/SettingsService.cc`**

Implementation notes:
- Call `ResType::ClassInit()` in `SettingsService` constructor so `ResType::types_by_name` and defaults are always initialized even in standalone library consumers that haven't instantiated `CmdExec`.
- Map `ResType::val_valid` function pointers (`ResMgr::BoolValidate`, `TriBoolValidate`, `NumberValidate`, `UNumberValidate`, `FloatValidate`, `TimeIntervalValidate`, `RangeValidate`, `ERegExpValidate`, `IPv4AddrValidate`, `IPv6AddrValidate`, `UNumberPairValidate`, `CharsetValidate`, `FileReadable`/`FileExecutable`/`DirReadable`/`FileCreatable`) to the exact `value_type` strings documented in `Interfaces`.
- In `ResolveCanonical`: call `ResType::FindVar(name, &type, &re_closure)`; map `"no such variable"` to `LFTP_API_ERR_NOT_FOUND` and `"ambiguous variable name"` to `LFTP_API_ERR_INVALID_ARGUMENT`.
- In `Set`: (1) `ResolveCanonical`, (2) `policy.CheckSettingWrite(type->name, effective_closure, value)` **before** any validator, (3) if `!strcmp(type->name, "ftp:proxy") && value && *value`, parse with `ParsedURL(value)` and reject `url.user && !url.pass` with `LFTP_API_ERR_INVALID_ARGUMENT`, (4) call `const_cast<ResType*>(type)->Set(effective_closure, value, false)`.
- To query whether an exact `(canonical_name, closure)` override exists without needing `friend` access to `Resource`, iterate `ResMgr::QueryNext(type->name, &cl_scan, &res_iter)` (`cl_scan` initialized to `0`, `res_iter` initialized to `0`) and match `xstrcmp(cl_scan, effective_closure) == 0`. Use this same exact-override snapshot in `ApplyBatch` so rollback restores either the previous override string or `Unset`s if none existed prior to the batch.

- [ ] **Step 4: Run `make check` to verify `api-policy` and `api-settings` pass (GREEN)**

Run in `lftp-api-builder:ubuntu-24.04`:
```bash
make -j"$(nproc)" && make check
```
Expected: `PASS: api-policy`, `PASS: api-settings`, `FAIL: 0`.

- [ ] **Step 5: Update Task 4 checkboxes & `STATUS.md`, and commit under `userdocs`**

Run in PowerShell:
```powershell
. $PROFILE; gh-swap userdocs
if ((git config user.name) -ne "userdocs") { throw "Abort: git user is not userdocs" }
git add src/Makefile.am tests/Makefile.am src/api/SettingsService.h src/api/SettingsService.cc tests/api-settings.cc docs/superpowers/STATUS.md docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md
git commit -m "feat(api): add SettingsService with canonical policy and anti-hang guards"
```

---

### Task 5: `ApiContext`, System Diagnostics & Public C ABI (`include/lftp/api.h`)

**Files:**
- Modify: `include/lftp/api.h`
- Modify: `src/Makefile.am` (append `api/ApiContext.h api/ApiContext.cc` to `liblftp_api_la_SOURCES`)
- Modify: `tests/Makefile.am` (append `api-c-abi` to `check_PROGRAMS` under `WITH_API`)
- Create: `src/api/ApiContext.h`
- Create: `src/api/ApiContext.cc`
- Test: `tests/api-c-abi.cc`
- Modify: `docs/superpowers/STATUS.md`, `docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`

**Interfaces:**
- Consumes: `ApiStatus`, `ApiPolicy`, `SettingsService`, `SMTask` (`src/SMTask.h`), `Job` (`src/Job.h`), `Log` (`src/log.h`), `FileAccess` (`src/FileAccess.h`).
- Produces in `include/lftp/api.h` (`extern "C"`):
  ```c
  typedef struct lftp_api_ctx lftp_api_ctx_t;

  typedef struct lftp_api_setting_schema {
     const char *name;
     const char *default_value;
     const char *value_type;
     lftp_api_tier_t tier;
     int writable;
     int accepts_closure;
     int requires_closure;
  } lftp_api_setting_schema_t;

  typedef struct lftp_api_setting_entry {
     const char *name;
     const char *closure;
     const char *effective_value;
     const char *default_value;
     lftp_api_tier_t tier;
     int is_overridden;
     int writable;
  } lftp_api_setting_entry_t;

  typedef struct lftp_api_setting_mutation {
     const char *name;
     const char *closure;
     const char *value;
     int unset;
  } lftp_api_setting_mutation_t;

  typedef struct lftp_api_system_info {
     const char *version;
     int with_modules;
     int with_ssl;
     int policy_sealed;
     int allow_tls_trust_mutation;
     int allow_host_exec;
     int active_sm_tasks;
     int active_jobs;
     int debug_level;
  } lftp_api_system_info_t;

  lftp_api_ctx_t *lftp_api_ctx_create(void);
  void lftp_api_ctx_destroy(lftp_api_ctx_t *ctx);
  const char *lftp_api_last_error_message(const lftp_api_ctx_t *ctx);

  /* Policy configuration (must be called before lftp_api_ctx_seal) */
  lftp_api_err_t lftp_api_policy_allow_tls_trust_mutation(lftp_api_ctx_t *ctx, int allow);
  lftp_api_err_t lftp_api_policy_allow_host_exec(lftp_api_ctx_t *ctx, int allow);
  lftp_api_err_t lftp_api_policy_clear_allowed_local_dirs(lftp_api_ctx_t *ctx);
  lftp_api_err_t lftp_api_policy_add_allowed_local_dir(lftp_api_ctx_t *ctx, const char *dir_path);
  void lftp_api_ctx_seal(lftp_api_ctx_t *ctx);

  /* Non-blocking cooperative SMTask stepping */
  int lftp_api_ctx_step(lftp_api_ctx_t *ctx);

  /* System & diagnostics (ver, capabilities, tasks, debug level) */
  lftp_api_err_t lftp_api_system_get_info(lftp_api_ctx_t *ctx, lftp_api_system_info_t *out_info);
  lftp_api_err_t lftp_api_system_set_debug_level(lftp_api_ctx_t *ctx, int level);

  /* Settings API */
  lftp_api_err_t lftp_api_settings_get(
     lftp_api_ctx_t *ctx, const char *name, const char *closure,
     lftp_api_setting_entry_t **out_entry);
  void lftp_api_setting_entry_free(lftp_api_setting_entry_t *entry);

  lftp_api_err_t lftp_api_settings_list(
     lftp_api_ctx_t *ctx, int include_defaults,
     lftp_api_setting_entry_t **out_items, size_t *out_count);
  void lftp_api_setting_entry_array_free(lftp_api_setting_entry_t *items, size_t count);

  lftp_api_err_t lftp_api_settings_list_schema(
     lftp_api_ctx_t *ctx,
     lftp_api_setting_schema_t **out_items, size_t *out_count);
  void lftp_api_setting_schema_array_free(lftp_api_setting_schema_t *items, size_t count);

  lftp_api_err_t lftp_api_settings_set(
     lftp_api_ctx_t *ctx, const char *name, const char *closure, const char *value);
  lftp_api_err_t lftp_api_settings_unset(
     lftp_api_ctx_t *ctx, const char *name, const char *closure);
  lftp_api_err_t lftp_api_settings_apply_batch(
     lftp_api_ctx_t *ctx, const lftp_api_setting_mutation_t *items, size_t count);
  ```

- [ ] **Step 1: Write the failing black-box C ABI test `tests/api-c-abi.cc`**

Include **only** `<config.h>`, `<assert.h>`, `<string.h>`, and `"lftp/api.h"` (no internal `src/` headers!) to verify clean ABI isolation:
```cpp
#include <config.h>
#include <assert.h>
#include <string.h>
#include "lftp/api.h"

char *program_name;

int main(int argc, char **argv) {
   (void)argc;
   program_name = argv[0];

   lftp_api_ctx_t *ctx = lftp_api_ctx_create();
   assert(ctx != 0);

   // Pre-seal configuration works; post-seal policy mutation is denied
   assert(lftp_api_policy_allow_host_exec(ctx, 0) == LFTP_API_OK);
   lftp_api_ctx_seal(ctx);
   assert(lftp_api_policy_allow_host_exec(ctx, 1) == LFTP_API_ERR_POLICY_DENIED);
   assert(strlen(lftp_api_last_error_message(ctx)) > 0);

   // System info & debug level
   assert(lftp_api_system_set_debug_level(ctx, 3) == LFTP_API_OK);
   assert(lftp_api_system_set_debug_level(ctx, -1) == LFTP_API_ERR_INVALID_ARGUMENT);
   assert(lftp_api_system_set_debug_level(ctx, 99) == LFTP_API_ERR_INVALID_ARGUMENT);

   lftp_api_system_info_t info;
   assert(lftp_api_system_get_info(ctx, &info) == LFTP_API_OK);
   assert(info.version != 0 && strlen(info.version) > 0);
   assert(info.policy_sealed == 1);
   assert(info.allow_host_exec == 0);
   assert(info.debug_level == 3);

   // Cooperative event-loop step
   assert(lftp_api_ctx_step(ctx) >= 0);

   // Schema & Settings CRUD through C ABI (verifying zero ASan leaks on free)
   lftp_api_setting_schema_t *schemas = 0;
   size_t schema_count = 0;
   assert(lftp_api_settings_list_schema(ctx, &schemas, &schema_count) == LFTP_API_OK);
   assert(schema_count > 50);
   lftp_api_setting_schema_array_free(schemas, schema_count);

   assert(lftp_api_settings_set(ctx, "net:timeout", "api.example.com", "45s") == LFTP_API_OK);
   lftp_api_setting_entry_t *entry = 0;
   assert(lftp_api_settings_get(ctx, "net:timeout", "api.example.com", &entry) == LFTP_API_OK);
   assert(!strcmp(entry->effective_value, "45s"));
   assert(entry->is_overridden == 1);
   lftp_api_setting_entry_free(entry);

   lftp_api_setting_entry_t *overrides = 0;
   size_t override_count = 0;
   assert(lftp_api_settings_list(ctx, 0, &overrides, &override_count) == LFTP_API_OK);
   assert(override_count >= 1);
   lftp_api_setting_entry_array_free(overrides, override_count);

   assert(lftp_api_settings_unset(ctx, "net:timeout", "api.example.com") == LFTP_API_OK);
   assert(lftp_api_settings_set(ctx, "sftp:connect-program", 0, "/bin/sh") == LFTP_API_ERR_POLICY_DENIED);

   lftp_api_ctx_destroy(ctx);
   return 0;
}
```

- [ ] **Step 2: Wire `api/ApiContext.{h,cc}` and `tests/api-c-abi.cc` into Makefiles and confirm build fails before implementation (RED)**

Run in `lftp-api-builder:ubuntu-24.04`: `make -C tests api-c-abi`
Expected: FAIL (undefined references to `lftp_api_ctx_create`, etc.).

- [ ] **Step 3: Implement `include/lftp/api.h` declarations and `src/api/ApiContext.{h,cc}`**

Implementation notes:
- `lftp_api_ctx` wraps `lftp_api::ApiContext` (containing `ApiPolicy policy`, `SettingsService settings`, `ApiStatus last_status`, `int debug_level`).
- Any operational API call (`settings_set`, `settings_unset`, `settings_apply_batch`, `system_set_debug_level`) automatically calls `policy.Seal()` if not yet sealed, preventing unsealed mutation execution.
- `lftp_api_system_set_debug_level`: accept `0 <= level <= 10` (`0` sets `log:enabled/debug = no`, `1..10` sets `log:enabled/debug = yes` and `log:level/debug = <level>`, creating `Log::global = new Log("debug")` if null); return `LFTP_API_ERR_INVALID_ARGUMENT` outside `0..10`.
- `lftp_api_ctx_step`: calls `SMTask::Schedule()`, `SMTask::CollectGarbage()`, and returns `SMTask::TaskCount()`.
- Duplicate returned C strings in `lftp_api_setting_entry_t` / `lftp_api_setting_schema_t` with `xstrdup` and release all fields + array buffers via `xfree` inside `lftp_api_setting_*_free` so callers have standalone lifetimes independent of `ResMgr` mutations.
- Null-pointer checks on `ctx` / required `out_*` arguments return `LFTP_API_ERR_INVALID_ARGUMENT`.

- [ ] **Step 4: Run complete 5-way verification matrix (Static, `--with-modules`, `--without-api`, ASan+UBSan, `clang-tidy`)**

Run in `lftp-api-builder:ubuntu-24.04`:
```bash
# 1. Static --with-api
./configure -q --with-api && make -j"$(nproc)" && make check

# 2. Modular --with-modules --with-api
make distclean >/dev/null
./configure -q --with-modules --with-api && make -j"$(nproc)" && make check

# 3. Disabled --without-api
make distclean >/dev/null
./configure -q --without-api && make -j"$(nproc)" && make check

# 4. ASan + UBSan leak & UB verification
make distclean >/dev/null
CC=clang CXX=clang++ \
  CFLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" \
  CXXFLAGS="-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer" \
  LDFLAGS="-fsanitize=address,undefined" \
  ./configure -q --with-api
make -j"$(nproc)"
ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
  make check

# 5. clang-tidy static security & bugprone check
bear -- make -B -C src liblftp-api.la
clang-tidy -p compile_commands.json \
  --checks="bugprone-*,clang-analyzer-*,cert-*,security-*,-bugprone-easily-swappable-parameters" \
  --warnings-as-errors="*" \
  src/api/*.cc
rm -f compile_commands.json
make distclean >/dev/null
```
Expected: `PASS: api-policy`, `PASS: api-settings`, `PASS: api-c-abi` across `--with-api`, `--with-modules --with-api`, and ASan+UBSan (`0` leaks, `0` UB errors), clean `--without-api` build, `0` `clang-tidy` warnings, and clean working tree after `make distclean`.

- [ ] **Step 5: Update Task 5 checkboxes & `STATUS.md` (Milestone 1 Complete), and commit under `userdocs`**

Run in PowerShell:
```powershell
. $PROFILE; gh-swap userdocs
if ((git config user.name) -ne "userdocs") { throw "Abort: git user is not userdocs" }
git add include/lftp/api.h src/Makefile.am tests/Makefile.am src/api/ApiContext.h src/api/ApiContext.cc tests/api-c-abi.cc docs/superpowers/STATUS.md docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md
git commit -m "feat(api): add ApiContext, system diagnostics, and public C ABI"
```
