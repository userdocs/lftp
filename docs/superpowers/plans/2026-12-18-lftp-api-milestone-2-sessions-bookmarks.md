# Native `lftp` API — Milestone 2 (Sessions, Slots, Connection Cache & Bookmarks/Aliases/Cache) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Deliver `BookmarkAliasCacheService` (`bookmark`, `alias`, `cache`) and `SessionSlotService` (`open`, `user`, `anon`, `close`, `cd`, `pwd`, `lcd`, `lpwd`, `slot`, `scache`, `local` `file:` sessions) inside `liblftp-api` and its public C99 ABI (`include/lftp/api.h`), enforced by `ApiPolicy` protocol/path confinement and `"***"` credential redaction, and verified against both local `file:` sandboxes and a single-threaded loopback mock FTP server.

**Architecture:** Milestone 2 adds two typed domain services directly over `FileAccess`, `SessionPool`, `ConnectionSlot`, `Bookmark`, `Alias`, and `LsCache` on `lftp`'s single-threaded `SMTask` scheduler—never calling `CmdExec::FeedCmd`, `parsecmd`, `GetPass`, or blocking `SMTask::Block()`. Small structured read/cleanup helpers on `ConnectionSlot`, `SessionPool`, `Alias`, and `LsCache` eliminate `stdout`/`Format()` text scraping; per-session local working directories (`local_cwd`) enforce `ApiPolicy::ValidateLocalPath` without mutating process-global `chdir()`; and optional live host/path verification runs non-blockingly via `FileAccess::PathVerify` / `Chdir(..., true)` across `ApiContext::Step()` ticks.

**Tech Stack:** C++ (`-fno-exceptions -fno-rtti -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow`), C99 public ABI (`include/lftp/api.h`), GNU Autotools (`libtool`), POSIX non-blocking loopback `AF_INET` sockets (mock FTP test fixture), AddressSanitizer + UndefinedBehaviorSanitizer, `clang-tidy`, `lftp-api-builder:ubuntu-24.04` Docker builder.

**Spec:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`

## Global Constraints

- **Git Authorship (`userdocs` ONLY):** Before **every** `git commit`, `git push`, or `gh` CLI call on Windows PowerShell, run `. $PROFILE; gh-swap userdocs` and verify `(git config user.name) -eq "userdocs"` and `(git config user.email) -eq "16525024+userdocs@users.noreply.github.com"`. Never commit under any other identity.
- **Cross-Agent Handoff Bookkeeping:** Every task commit must mark completed `- [x]` checkboxes in this plan file and update `docs/superpowers/STATUS.md` (completed task, verification summary, and exact next task).
- **LF Line Endings Only:** All modified and created files must contain zero `CRLF` (`\r\n`) bytes. On Windows Docker bind mounts, always pass `--copy` to `./bootstrap` when Autotools inputs change.
- **No Exceptions / No RTTI:** Compile cleanly under `-fno-exceptions -fno-rtti -Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow` with zero `try`/`catch`, `throw`, `dynamic_cast`, or `typeid`.
- **Single-Threaded `SMTask` Invariant:** Never spawn `std::thread` or `pthread` threads (including in loopback test fixtures) and never call blocking `SMTask::Block()` inside `liblftp-api` methods.
- **Zero Raw String Command Parsing:** Never pass API inputs, bookmark values, or alias values to `CmdExec::FeedCmd()`, `parsecmd`, `system()`, or `popen()`.
- **Redaction Rule:** Always mask secret values and embedded URL passwords (`user:pass@host`) as `"***"` across all session, slot, `scache`, bookmark, alias, and error outputs.
- **License:** GPLv3+ header on all new `.h` and `.cc` files matching `src/api/ApiPolicy.h`.

## Review Focus

1. **`dlopen` shared-object path-traversal via unvalidated URL scheme (`FileAccess::Protocol::NewSession` -> `module_load("proto-" + proto)`):** Under `--with-modules`, passing a scheme containing `/` or `..` (e.g., `"../../../../tmp/evil"`) causes `src/module.cc:155` to `dlopen()` an arbitrary `.so` path; `ApiPolicy::CheckProtocol` must enforce ASCII `[A-Za-z0-9]+` syntax and membership in `allowed_protocols` before `FileAccess::New` is called. *(Pinned in Task 1 & Task 3)*
2. **Local root confinement bypass via `file:` sessions (`LocalAccess` initial `cwd` / `cd` / `~`) and unconfined default `lpwd`:** `LocalAccess()` defaults `cwd` to process `xgetcwd()` and `home` to `$HOME`; opening `file:///etc`, opening `file:` when process `getcwd()` is outside `allowed_local_dirs`, calling `cd("..")` / `cd("~")` on a `file:` session, or initializing `local_cwd` from an unconfined `getcwd()` must never escape `allowed_local_dirs`, and `SetLocalDir` (`lcd`) must not call process-global `chdir()`. *(Pinned in Task 3)*
3. **Host `~/.netrc` and cross-session password oracle in `FileAccess::Login(user, NULL)`:** In `src/FileAccess.cc:319-335`, passing `pass == 0` (`NULL`) with non-empty `user` copies passwords from existing `FileAccess` instances or reads `~/.netrc`; `SessionSlotService` (`OpenSession` and `LoginSession`) must reject non-empty `user` when `password` is omitted/`NULL` with `LFTP_API_ERR_INVALID_ARGUMENT` (allowing explicit `""` for blank passwords). *(Pinned in Task 3)*
4. **CLI command-injection & `bm:` infinite stack recursion via bookmarks and aliases (`lftp_bookmarks`, `Alias`, `ParsedURL`):** `KeyValueDB` frames entries with whitespace/newlines, `ParsedURL` recursively expands `bm:<name>` (`src/url.cc:212-237`), and interactive `CmdExec` expands bookmarks/aliases as raw CLI commands; `BookmarkAliasCacheService` must reject whitespace/control chars, `%00`, `bm:`/`slot:` pseudo-schemes, and command metacharacters in bookmarks, and block Tier-3 host-exec commands (`!`, `shell`, `edit`, `source`, `module`, `eval`) and chaining/redirection (`;|&\n><()`) in aliases unless `ApiPolicy::AllowsHostExec()` is enabled. *(Pinned in Task 2)*
5. **Credential leakage in session/slot/`scache`/bookmark/alias reads, upstream redirect/error strings, and `SetBookmark` persistence:** `FileAccess` connect URLs, `ConnectionSlot` pairs, `SessionPool` entries, `Bookmark` URLs, `Alias` strings containing URLs, and `FileAccess::StrError` messages can embed plaintext passwords; all read outputs and error texts must redact passwords to `"***"`, and `SetBookmark` must strip URL passwords unless `save_password` or `bmk:save-passwords` is true. *(Pinned in Task 1, Task 2 & Task 3)*

---

## File Structure

- **Policy Protocol Guard & Core `lftp` Structured Helpers (Task 1):**
  - Modify: `src/ConnectionSlot.h`, `src/ConnectionSlot.cc` — define missing `ConnectionSlot::Remove` and add `ConnectionSlot::ListNames`.
  - Modify: `src/FileAccess.h`, `src/FileAccess.cc` — add non-destructive/non-blocking `SessionPool::PoolCapacity`, `PeekSession`, `CloseSession`, and `CloseAllNonBlocking`.
  - Modify: `src/alias.h` — add read-only linked-list accessors (`First`, `Next`, `Name`, `Value`) on `Alias`.
  - Modify: `src/LsCache.h`, `src/LsCache.cc` — add `LsCache::GetStats` returning byte usage, entry count, limit, and enabled flag without `stdout` printing.
  - Modify: `src/api/ApiPolicy.h`, `src/api/ApiPolicy.cc` — add startup-sealable `allowed_protocols`, `CheckProtocol`, `FirstAllowedLocalDir`, and `RedactEmbeddedUrls`.
  - Modify: `tests/api-policy.cc` — unit tests for protocol policy, `RedactEmbeddedUrls`, and the 4 core helpers.
- **Bookmarks, Aliases & Directory Listing Cache Service (Task 2):**
  - Modify: `src/Makefile.am`, `tests/Makefile.am` — register `BookmarkAliasCacheService.{h,cc}` and `api-bookmarks-cache` test binary.
  - Create: `src/api/BookmarkAliasCacheService.h`, `src/api/BookmarkAliasCacheService.cc` — bookmark CRUD + validated raw URL lookup, alias CRUD + Tier-3 policy guard, and `LsCache` status/flush/atomic configuration.
  - Create: `tests/api-bookmarks-cache.cc` — unit tests for `BookmarkAliasCacheService` and Review Focus items #4 and #5.
- **Sessions, Slots & Connection Cache Service (Task 3):**
  - Modify: `include/lftp/api.h`, `src/Makefile.am`, `tests/Makefile.am` — declare `lftp_api_session_state_t`, register `SessionSlotService.{h,cc}` and `api-sessions` test binary.
  - Create: `src/api/SessionSlotService.h`, `src/api/SessionSlotService.cc` — managed per-session table, cooperative `SMTask` verification, `cd`/`pwd`/`lcd`/`lpwd`, `slot` CRUD, and `scache` inspection/adoption/cleanup.
  - Create: `tests/api-sessions.cc` — unit & integration tests using confined `file:` directories and a single-threaded non-blocking loopback mock FTP server (Review Focus items #1–#3, #5).
- **`ApiContext` Wiring & Public C99 ABI Expansion (Task 4):**
  - Modify: `include/lftp/api.h` — declare C99 structs, functions, and `*_free` helpers for protocol policy, sessions, slots, `scache`, bookmarks, aliases, and cache.
  - Modify: `src/api/ApiContext.h`, `src/api/ApiContext.cc` — integrate both services into `ApiContext`, tick session verifications in `Step()`, and implement all `extern "C"` entrypoints.
  - Modify: `tests/api-c-abi.cc` — black-box C ABI tests for all Milestone 2 entrypoints and `*_free` functions, followed by the full 5-way verification matrix.

---

### Task 1: `ApiPolicy` Protocol Allowlist, Embedded-URL Redaction & Core `lftp` Structured Inspection Helpers

**Files:**
- Modify: `src/ConnectionSlot.h:43-55`, `src/ConnectionSlot.cc:70-89`
- Modify: `src/FileAccess.h:389-403`, `src/FileAccess.cc:662-705`
- Modify: `src/alias.h:36-45`
- Modify: `src/LsCache.h:90-98`, `src/LsCache.cc:182-198`
- Modify: `src/api/ApiPolicy.h:30-63`, `src/api/ApiPolicy.cc:51-135,435-470`
- Test: `tests/api-policy.cc`

**Interfaces:**
- Consumes: `ApiStatus`, `ApiPolicy::RedactUrl`, `KeyValueDB`, `SessionPool`, `ConnectionSlot`, `Alias`, `LsCache`, `StringSet`.
- Produces:
  - `ConnectionSlot`:
    - `static void Remove(const char *n);`
    - `static void ListNames(StringSet &out_names);`
  - `SessionPool`:
    - `static int PoolCapacity();`
    - `static const FileAccess *PeekSession(int n);`
    - `static bool CloseSession(int n);`
    - `static int CloseAllNonBlocking();`
  - `Alias`:
    - `static const Alias *First();`
    - `const Alias *Next() const;`
    - `const char *Name() const;`
    - `const char *Value() const;`
  - `LsCache`:
    - `void GetStats(long *out_bytes_used, int *out_entry_count, long *out_max_bytes, bool *out_enabled);`
  - `lftp_api::ApiPolicy`:
    - `ApiStatus ClearAllowedProtocols();`
    - `ApiStatus AddAllowedProtocol(const char *proto);`
    - `ApiStatus CheckProtocol(const char *proto) const;`
    - `const char *FirstAllowedLocalDir() const;`
    - `static void RedactEmbeddedUrls(const char *raw_text, xstring &out);`

- [x] **Step 1: Write failing tests in `tests/api-policy.cc`**

Add test functions invoked from `main()` in `tests/api-policy.cc`:
1. `test_protocol_allowlist_and_dlopen_traversal_guard()`:
   - Default `ApiPolicy` allows `"ftp"`, `"FTPS"` (case-insensitive check), `"http"`, `"https"`, `"hftp"`, `"sftp"`, `"fish"`, `"file"` (`CheckProtocol` returns `LFTP_API_OK`).
   - Default `ApiPolicy` rejects unknown schemes (`"gopher"`, `"bm"`, `"slot"`) with `LFTP_API_ERR_POLICY_DENIED` (`field == "proto"`), empty/null/over-32-char schemes with `LFTP_API_ERR_INVALID_ARGUMENT`, and path-traversal/metacharacter schemes (`"../../../../tmp/evil"`, `"ftp/../../evil"`, `"file:"`, `"ftp://host"`) with `LFTP_API_ERR_POLICY_DENIED` before any module load can occur.
   - Pre-seal `ClearAllowedProtocols()` + `AddAllowedProtocol("HTTPS")` restricts `CheckProtocol` solely to `"https"`; `AddAllowedProtocol("../bad")` fails with `LFTP_API_ERR_INVALID_ARGUMENT`; after `Seal()`, both `ClearAllowedProtocols()` and `AddAllowedProtocol("ftp")` fail with `LFTP_API_ERR_POLICY_DENIED` (`field == "allowed_protocols"`).
   - `FirstAllowedLocalDir()` returns canonical startup CWD by default and `0` after `ClearAllowedLocalDirs()`.
2. `test_redact_embedded_urls()`:
   - `ApiPolicy::RedactEmbeddedUrls("File moved to `ftp://alice:s3cr3t@127.0.0.1:2121/new' (retry)", out)` sets `out` to `"File moved to `ftp://alice:***@127.0.0.1:2121/new' (retry)"`.
   - Strings with multiple URLs (`"open http://u1:p1@h1 && open https://u2:p2@h2/p"`) redact both passwords to `"***"`, while credential-free URLs and plain text pass through unchanged.
3. `test_core_structured_helpers()`:
   - `ConnectionSlot`: set `"alpha"` and `"beta"` via `ConnectionSlot::Set` with `FileAccess::New("ftp", "example.com")`, verify `ListNames` returns sorted `["alpha", "beta"]`, call `ConnectionSlot::Remove("alpha")`, verify `FindSession("alpha") == 0`, then `ConnectionSlot::Cleanup()`.
   - `SessionPool`: push a `FileAccess::New("ftp", "cache.example.com")` into `SessionPool::Reuse`, verify `PeekSession(idx)` returns non-null twice without consuming it, verify `CloseSession(idx)` returns `true` (and `false` on repeat or out-of-range `-1` / `PoolCapacity()`), and verify `CloseAllNonBlocking()` clears multiple pooled entries followed by `SMTask::CollectGarbage()`.
   - `Alias`: add `"zz"` and `"aa"`, walk `Alias::First()`/`Next()` verifying sorted names `"aa"`, `"zz"` and values, then `Alias::Del`.
   - `LsCache`: call `FileAccess::cache->Flush()`, verify `GetStats` reports `bytes_used == 0`, `entry_count == 0`, `enabled == true`, add one cached entry on an `"ftp"` `FileAccess`, verify `entry_count == 1` and `bytes_used > 0`, then `Flush()`.

- [x] **Step 2: Run build in Docker to verify `tests/api-policy.cc` fails to compile**

Run:
```powershell
docker run --rm -v "C:/git/userdocs/lftp:/work" -w /work lftp-api-builder:ubuntu-24.04 bash -lc "./configure --with-api && make -j\$(nproc) check TESTS=api-policy"
```
Expected: FAIL with missing declarations for `CheckProtocol`, `RedactEmbeddedUrls`, `ConnectionSlot::ListNames`, `SessionPool::PeekSession`, `Alias::First`, and `LsCache::GetStats`.

- [x] **Step 3: Implement core `lftp` helpers and `ApiPolicy` protocol/redaction methods**

1. In `src/ConnectionSlot.h` / `src/ConnectionSlot.cc` (include `"StringSet.h"` in `ConnectionSlot.h`):
   - Define `void ConnectionSlot::Remove(const char *n) { if(n) lftp_slots.KeyValueDB::Remove(n); }`.
   - Define `void ConnectionSlot::ListNames(StringSet &out_names)` sorting `lftp_slots`, emptying `out_names`, and walking `Rewind()`/`CurrentKey()`/`Next()`.
2. In `src/FileAccess.h` / `src/FileAccess.cc` (`SessionPool`):
   - Implement `PoolCapacity()`, `PeekSession(int n)`, `CloseSession(int n)` (`pool[n]->Close(); pool[n]->Disconnect(); SMTask::Delete(pool[n]); pool[n] = 0;`), and `CloseAllNonBlocking()`.
3. In `src/alias.h`:
   - Add inline `First()`, `Next()`, `Name()`, `Value()` read-only accessors on `Alias`.
4. In `src/LsCache.h` / `src/LsCache.cc`:
   - Implement `LsCache::GetStats(long *out_bytes_used, int *out_entry_count, long *out_max_bytes, bool *out_enabled)` calling `Trim()` first.
5. In `src/api/ApiPolicy.h` / `src/api/ApiPolicy.cc`:
   - Populate `allowed_protocols` in `ApiPolicy::ApiPolicy()` with `"ftp"`, `"ftps"`, `"http"`, `"https"`, `"hftp"`, `"sftp"`, `"fish"`, `"file"`.
   - Implement `ClearAllowedProtocols()`, `AddAllowedProtocol(const char *proto)`, `CheckProtocol(const char *proto) const`, `FirstAllowedLocalDir() const`, and `RedactEmbeddedUrls(const char *raw_text, xstring &out)` (note: skip `"bm:"` / `"slot:"` as non-`://` tokens so `ParsedURL` inside `RedactUrl` never triggers `bm:` lookup).

- [x] **Step 4: Run `api-policy`, ASan+UBSan, and `clang-tidy` to verify Task 1 passes**

Run:
```powershell
docker run --rm --network=none -v "C:/git/userdocs/lftp:/work" -w /work lftp-api-builder:ubuntu-24.04 bash -lc "make -j\$(nproc) && make check && make distclean && CC=clang CXX=clang++ CFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer' CXXFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer' LDFLAGS='-fsanitize=address,undefined' ./configure --with-api && make -j\$(nproc) && ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 make check && make distclean && CC=clang CXX=clang++ ./configure --with-api && bear -- make -j\$(nproc) && clang-tidy -p compile_commands.json --checks='bugprone-*,clang-analyzer-*,cert-*,security-*,-bugprone-easily-swappable-parameters' --warnings-as-errors='*' src/api/*.cc tests/api-*.cc"
```
Expected: `PASS: api-policy`, `FAIL: 0`, 0 sanitizer errors/leaks, 0 `clang-tidy` warnings.

- [x] **Step 5: Update Task 1 checkboxes & `STATUS.md`, verify `LF` endings, and commit under `userdocs`**

1. Mark Task 1 steps `- [x]` in this plan and update `docs/superpowers/STATUS.md` (`Last Completed Task: Milestone 2, Task 1`, `Next Task Up: Milestone 2, Task 2`).
2. Verify clean `git status` and zero `CRLF` bytes on all touched files.
3. Run `. $PROFILE; gh-swap userdocs`, assert `userdocs` Git identity, and commit:
   `git commit -m "feat(api): add protocol policy guard, embedded URL redaction, and core inspection helpers"`

---

### Task 2: `BookmarkAliasCacheService` — Bookmarks, Aliases & Directory Listing Cache

**Files:**
- Create: `src/api/BookmarkAliasCacheService.h`
- Create: `src/api/BookmarkAliasCacheService.cc`
- Create: `tests/api-bookmarks-cache.cc`
- Modify: `src/Makefile.am:23-30`
- Modify: `tests/Makefile.am:1-5,30-44`

**Interfaces:**
- Consumes: `ApiPolicy` (`CheckProtocol`, `ValidateLocalPath`, `AllowsHostExec`, `RedactUrl`, `RedactEmbeddedUrls`), `Bookmark` (`lftp_bookmarks`), `Alias`, `LsCache` (`FileAccess::cache`), `ResMgr`.
- Produces (`namespace lftp_api` in `src/api/BookmarkAliasCacheService.h`):
  - `struct ApiBookmarkEntry { xstring_c name; xstring_c url; };`
  - `struct ApiAliasEntry { xstring_c name; xstring_c value; };`
  - `struct ApiCacheStatus { bool enabled; long bytes_used; int entry_count; long max_bytes; xstring_c expire; xstring_c expire_negative; bool cache_empty_listings; };`
  - `class BookmarkAliasCacheService`:
    - `explicit BookmarkAliasCacheService(const ApiPolicy &policy);`
    - `ApiStatus ListBookmarks(xarray_p<ApiBookmarkEntry> &out) const;`
    - `ApiStatus GetBookmark(const char *name, ApiBookmarkEntry *out) const;`
    - `ApiStatus SetBookmark(const char *name, const char *url, bool save_password = false);`
    - `ApiStatus DeleteBookmark(const char *name);`
    - `ApiStatus LookupValidatedBookmarkRawUrl(const char *name, xstring_c *raw_url_out) const;`
    - `ApiStatus ListAliases(xarray_p<ApiAliasEntry> &out) const;`
    - `ApiStatus GetAlias(const char *name, ApiAliasEntry *out) const;`
    - `ApiStatus SetAlias(const char *name, const char *value);`
    - `ApiStatus DeleteAlias(const char *name);`
    - `ApiStatus GetCacheStatus(ApiCacheStatus *out) const;`
    - `ApiStatus FlushCache();`
    - `ApiStatus ConfigureCache(int enable_tri, long max_bytes, const char *expire, const char *expire_negative, int cache_empty_tri = -1);`

- [x] **Step 1: Wire `BookmarkAliasCacheService` into `Makefile.am` and write failing tests in `tests/api-bookmarks-cache.cc`**

1. Add `api/BookmarkAliasCacheService.h api/BookmarkAliasCacheService.cc` to `liblftp_api_la_SOURCES` in `src/Makefile.am`, and add `api-bookmarks-cache` (`api_bookmarks_cache_SOURCES`, `CXXFLAGS`, `LDADD`) under `if WITH_API` in `tests/Makefile.am`.
2. Create `tests/api-bookmarks-cache.cc` (setting `ResMgr::Set("bmk:auto-sync", 0, "no")` in setup so unit tests never touch `~/.local/share/lftp/bookmarks`) testing:
   - `test_bookmark_crud_and_password_hygiene()`:
     - `SetBookmark("mirror1", "ftp://alice:s3cr3t@127.0.0.1:2121/pub", /*save_password=*/false)` strips password in storage (`LookupValidatedBookmarkRawUrl` returns `"ftp://alice@127.0.0.1:2121/pub"`).
     - `SetBookmark("mirror2", "ftp://alice:s3cr3t@127.0.0.1:2121/pub", /*save_password=*/true)` preserves raw password for `LookupValidatedBookmarkRawUrl`, while `GetBookmark("mirror2", ...)` and `ListBookmarks(...)` return redacted `"ftp://alice:***@127.0.0.1:2121/pub"`.
     - `DeleteBookmark("mirror1")` succeeds; deleting or getting unknown bookmark returns `LFTP_API_ERR_NOT_FOUND`.
   - `test_bookmark_injection_recursion_and_confinement_guards()` (Review Focus #4 & #5):
     - Reject names containing spaces, tabs, `\r`, `\n`, or `"://"` with `LFTP_API_ERR_INVALID_ARGUMENT`.
     - Reject URLs containing `\r`, `\n`, unencoded spaces, `%00` / `%00` case variants, or unencoded command separators (`;`, `|`, `&`, `` ` ``, `$`, `>`, `<`) with `LFTP_API_ERR_INVALID_ARGUMENT`.
     - Reject `"bm:mirror2"` and `"slot:main"` pseudo-URLs and disallowed schemes (`"gopher://host"`) with `LFTP_API_ERR_POLICY_DENIED` (never triggering `ParsedURL` `bm:` recursion).
     - Reject `"file:///etc"` outside `allowed_local_dirs` and `"file://remotehost/tmp"` with `LFTP_API_ERR_POLICY_DENIED` / `LFTP_API_ERR_INVALID_ARGUMENT`; allow `"file:///tmp/..."` inside an allowed temp dir.
     - Pre-seed a legacy tainted entry directly via `lftp_bookmarks.Add("tainted", "ftp://host/dir; !id")` and `lftp_bookmarks.Add("loop", "bm:loop")`; verify `LookupValidatedBookmarkRawUrl` rejects `"tainted"` (`LFTP_API_ERR_INVALID_ARGUMENT`) and `"loop"` (`LFTP_API_ERR_POLICY_DENIED`), and `ListBookmarks` safely redacts/lists without stack overflow.
   - `test_alias_crud_policy_and_redaction()` (Review Focus #4 & #5):
     - Tier 1 default (`!AllowsHostExec()`): `SetAlias("ll", "cls -la")` and `SetAlias("myopen", "open ftp://bob:pw123@example.com/pub")` succeed; `GetAlias("myopen", ...)` and `ListAliases(...)` redact the embedded URL to `"open ftp://bob:***@example.com/pub"`.
     - Tier 1 default rejects `SetAlias("pwn", "!id")`, `SetAlias("pwn", "shell id")`, `SetAlias("pwn", "source /tmp/rc")`, `SetAlias("pwn", "edit foo")`, `SetAlias("pwn", "module evil")`, `SetAlias("pwn", "eval !id")`, and chaining/redirection (`"cls; !id"`, `"cls | cat"`, `"cls > /tmp/x"`, `"cls &"`, `"(cls)"`) with `LFTP_API_ERR_POLICY_DENIED`.
     - Reject alias names with whitespace/quotes/metacharacters (`"bad name"`, `"a;b"`) or values containing `\r`/`\n` with `LFTP_API_ERR_INVALID_ARGUMENT`.
     - With a second unsealed `ApiPolicy` having `SetAllowHostExec(true)`, `SetAlias("sh_ls", "shell ls")` is allowed (`LFTP_API_OK`), while `\r`/`\n` in name/value still fails with `LFTP_API_ERR_INVALID_ARGUMENT`.
     - `DeleteAlias` returns `LFTP_API_OK` when present and `LFTP_API_ERR_NOT_FOUND` when missing.
   - `test_lscache_status_flush_and_atomic_config()`:
     - Populate `FileAccess::cache` with a sample `"ftp"` listing, verify `GetCacheStatus` reports `entry_count >= 1` and `bytes_used > 0`.
     - Verify `ConfigureCache(/*enable_tri=*/0, /*max_bytes=*/4096, /*expire=*/"10m", /*expire_negative=*/"30s", /*cache_empty_tri=*/1)` updates all settings; verify invalid `expire = "bad-interval"` or `max_bytes = -5` returns `LFTP_API_ERR_INVALID_ARGUMENT` without partially mutating the other fields.
     - Verify `FlushCache()` resets `entry_count` and `bytes_used` to `0`.

- [x] **Step 2: Bootstrap and run build to verify failure**

Run:
```powershell
docker run --rm -v "C:/git/userdocs/lftp:/work" -w /work lftp-api-builder:ubuntu-24.04 bash -lc "./bootstrap --copy --no-git --gnulib-srcdir=/usr/share/gnulib --skip-po && ./configure --with-api && make -j\$(nproc) check TESTS=api-bookmarks-cache"
```
Expected: FAIL because `src/api/BookmarkAliasCacheService.{h,cc}` does not exist yet.

- [x] **Step 3: Implement `BookmarkAliasCacheService` in `src/api/BookmarkAliasCacheService.{h,cc}`**

1. Bookmark validation rules (shared by `SetBookmark` and `LookupValidatedBookmarkRawUrl`):
   - Reject raw URLs containing ASCII control chars (`< 0x20` or `0x7f`), unencoded whitespace, case-insensitive `"%00"`, or unencoded `;`, `|`, `&`, `` ` ``, `$`, `<`, `>` (`LFTP_API_ERR_INVALID_ARGUMENT`, `field = "url"`).
   - Check explicit scheme prefix `[A-Za-z][A-Za-z0-9]*:` BEFORE constructing `ParsedURL`: extract scheme, run `policy.CheckProtocol(scheme)` (this rejects `"bm"`, `"slot"`, and disallowed protocols with `LFTP_API_ERR_POLICY_DENIED` before `ParsedURL` can ever expand `bm:`!).
   - Parse with `ParsedURL u(url, true)`. Verify decoded `u.user`, `u.pass`, `u.host`, `u.path` have no embedded NUL (`length() == strlen()`).
   - If `u.proto == "file"`: require `!u.host || !*u.host || !strcasecmp(u.host, "localhost")` (`LFTP_API_ERR_INVALID_ARGUMENT` otherwise), require non-empty `u.path` starting with `'/'`, and validate via `policy.ValidateLocalPath(u.path, &canonical_path)`.
   - Otherwise (network protocols): require non-empty `u.host` (`LFTP_API_ERR_INVALID_ARGUMENT`).
   - In `SetBookmark`: if `u.pass` is set and `!save_password && !ResMgr::QueryBool("bmk:save-passwords", u.host)`, clear `u.pass.set(0)` and re-serialize via `u.CombineTo(...)` before `lftp_bookmarks.Add(name, stored_url)`.
   - In `GetBookmark` / `ListBookmarks`: never pass `"bm:..."` into `ParsedURL`; if a pre-existing on-disk bookmark starts with `"bm:"` (case-insensitive), output `url` as `"***"` or raw scheme without password; otherwise format via `ApiPolicy::RedactUrl`.
2. Alias validation rules:
   - `name`: non-empty, zero control chars (`<= 0x20` or `0x7f`), zero chars in `"\"'\\>|;&()"`.
   - `value`: non-empty, zero `\r` or `\n` or other control chars (`< 0x20` except `'\t'`, and `!= 0x7f`).
   - When `!policy.AllowsHostExec()`: reject if `value` contains any of `";|&><`()"` or if its leading non-whitespace token starts with `'!'` or case-insensitively matches `"shell"`, `"edit"`, `"source"`, `"module"`, or `"eval"` (`LFTP_API_ERR_POLICY_DENIED`, `field = "value"`).
3. Cache configuration (`ConfigureCache`):
   - Validate `max_bytes >= -1` (`max_bytes == -1` means unchanged; `>= 0` formats `"%ld"`), validate `expire` and `expire_negative` via `ResMgr::TimeIntervalValidate` before mutating any setting, then apply via `ResMgr::Set` and call `FileAccess::cache->Trim()`.

- [x] **Step 4: Verify `api-bookmarks-cache` across static, ASan+UBSan, and `clang-tidy` gates**

Run:
```powershell
docker run --rm --network=none -v "C:/git/userdocs/lftp:/work" -w /work lftp-api-builder:ubuntu-24.04 bash -lc "make -j\$(nproc) && make check && make distclean && CC=clang CXX=clang++ CFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer' CXXFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer' LDFLAGS='-fsanitize=address,undefined' ./configure --with-api && make -j\$(nproc) && ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 make check && make distclean && CC=clang CXX=clang++ ./configure --with-api && bear -- make -j\$(nproc) && clang-tidy -p compile_commands.json --checks='bugprone-*,clang-analyzer-*,cert-*,security-*,-bugprone-easily-swappable-parameters' --warnings-as-errors='*' src/api/*.cc tests/api-*.cc"
```
Expected: `PASS: api-bookmarks-cache` and all prior tests, `FAIL: 0`, 0 leaks/UB, 0 `clang-tidy` warnings.

- [x] **Step 5: Update Task 2 checkboxes & `STATUS.md`, verify `LF` endings, and commit under `userdocs`**

1. Mark Task 2 steps `- [x]` in this plan and update `docs/superpowers/STATUS.md` (`Last Completed Task: Milestone 2, Task 2`, `Next Task Up: Milestone 2, Task 3`).
2. Verify clean `git status` (no untracked bootstrap artifacts) and `CRLF=0`.
3. Run `. $PROFILE; gh-swap userdocs`, verify `userdocs` authorship, and commit:
   `git commit -m "feat(api): add BookmarkAliasCacheService with injection and policy guards"`

---

### Task 3: `SessionSlotService` — Sessions, Working Directories, Named Slots & Connection Cache (`scache`)

**Files:**
- Modify: `include/lftp/api.h:48-55` (add `lftp_api_session_state_t` enum)
- Create: `src/api/SessionSlotService.h`
- Create: `src/api/SessionSlotService.cc`
- Create: `tests/api-sessions.cc`
- Modify: `src/Makefile.am:23-30`
- Modify: `tests/Makefile.am:1-5,30-48`

**Interfaces:**
- Consumes: `ApiPolicy`, `BookmarkAliasCacheService::LookupValidatedBookmarkRawUrl`, `FileAccess`, `SessionPool`, `ConnectionSlot`, `SMTask`.
- Produces:
  - In `include/lftp/api.h`:
    ```c
    typedef enum lftp_api_session_state {
       LFTP_API_SESSION_READY = 0,
       LFTP_API_SESSION_VERIFYING = 1,
       LFTP_API_SESSION_ERROR = 2
    } lftp_api_session_state_t;
    ```
  - In `src/api/SessionSlotService.h` (`namespace lftp_api`):
    - `struct ApiSessionOpenParams { xstring_c url_or_host; xstring_c proto; xstring_c port; xstring_c user; xstring_c password; bool has_password; bool anonymous; bool no_bookmark; xstring_c slot_name; bool verify; ApiSessionOpenParams(); };`
    - `struct ApiSessionInfo { xstring_c session_id; xstring_c proto; xstring_c host; xstring_c port; xstring_c user; bool has_password; xstring_c connect_url; xstring_c remote_cwd; xstring_c local_cwd; xstring_c slot_name; bool is_connected; lftp_api_session_state_t state; lftp_api_err_t last_error_code; xstring_c last_error; ApiSessionInfo(); };`
    - `struct ApiSlotEntry { xstring_c name; xstring_c proto; xstring_c host; xstring_c port; xstring_c user; bool has_password; xstring_c connect_url; xstring_c remote_cwd; bool is_connected; ApiSlotEntry(); };`
    - `struct ApiCachedSessionEntry { int pool_index; xstring_c proto; xstring_c host; xstring_c port; xstring_c user; bool has_password; xstring_c connect_url; xstring_c remote_cwd; bool is_connected; ApiCachedSessionEntry(); };`
    - `class SessionSlotService`:
      - `SessionSlotService(const ApiPolicy &policy, const BookmarkAliasCacheService &bookmarks);`
      - `~SessionSlotService();`
      - `void TickVerifications();`
      - `ApiStatus OpenSession(const ApiSessionOpenParams &params, ApiSessionInfo *out);`
      - `ApiStatus GetSession(const char *session_id, ApiSessionInfo *out);`
      - `ApiStatus ListSessions(xarray_p<ApiSessionInfo> &out);`
      - `ApiStatus LoginSession(const char *session_id, const char *user, const char *password, bool verify, ApiSessionInfo *out);`
      - `ApiStatus AnonymousLoginSession(const char *session_id, bool verify, ApiSessionInfo *out);`
      - `ApiStatus ChangeRemoteDir(const char *session_id, const char *remote_path, bool verify, ApiSessionInfo *out);`
      - `ApiStatus SetLocalDir(const char *session_id, const char *local_path, ApiSessionInfo *out);`
      - `ApiStatus DisconnectIdleSession(const char *session_id, bool all_sessions);`
      - `ApiStatus CloseSession(const char *session_id, bool disconnect);`
      - `ApiStatus BorrowSessionFileAccess(const char *session_id, FileAccess **out_fa);`
      - `ApiStatus GetSessionLocalCwd(const char *session_id, xstring_c *out_local_cwd) const;`
      - `ApiStatus ListSlots(xarray_p<ApiSlotEntry> &out) const;`
      - `ApiStatus GetSlot(const char *slot_name, ApiSlotEntry *out) const;`
      - `ApiStatus AssignSlotFromSession(const char *slot_name, const char *session_id, ApiSlotEntry *out);`
      - `ApiStatus SetSlotUrl(const char *slot_name, const char *url, ApiSlotEntry *out);`
      - `ApiStatus OpenSessionFromSlot(const char *slot_name, ApiSessionInfo *out);`
      - `ApiStatus DeleteSlot(const char *slot_name);`
      - `ApiStatus ListCachedSessions(xarray_p<ApiCachedSessionEntry> &out) const;`
      - `ApiStatus AdoptCachedSession(int pool_index, ApiSessionInfo *out);`
      - `ApiStatus CloseCachedSession(int pool_index);`
      - `ApiStatus ClearCachedSessions(int *out_closed_count = 0);`

- [ ] **Step 1: Wire `SessionSlotService` into `Makefile.am` and write failing tests in `tests/api-sessions.cc`**

1. Add `lftp_api_session_state_t` to `include/lftp/api.h`, add `api/SessionSlotService.{h,cc}` to `src/Makefile.am`, and add `api-sessions` to `tests/Makefile.am`.
2. Create `tests/api-sessions.cc` with:
   - `test_file_session_and_lcd_confinement()` (Review Focus #2):
     - Configure `ApiPolicy` with `ClearAllowedLocalDirs()` and `AddAllowedLocalDir(sandbox_root)` (where `sandbox_root` is a `/tmp/lftp-api-sess-XXXXXX` tree containing `dir_a/sub` and `dir_b`, **distinct** from process `getcwd()`!).
     - Verify `OpenSession` with `"ftp://127.0.0.1:2121"` initializes `info.local_cwd` to canonical `sandbox_root` (not the unconfined process `getcwd()`).
     - Verify `SetLocalDir` (`lcd`) to `"dir_a/sub"` (relative to `session.local_cwd`) and to canonical `dir_b` updates `session.local_cwd` **without changing process `getcwd()`**, rejects `".."` and `"/etc"` with `LFTP_API_ERR_POLICY_DENIED`, rejects non-existent `"missing_dir"` with `LFTP_API_ERR_NOT_FOUND`, and rejects a regular file path with `LFTP_API_ERR_INVALID_ARGUMENT`.
     - Verify `OpenSession` for `"file://"` / `proto = "file"` confines initial `remote_cwd` inside `sandbox_root`, rejects `"file:///etc"` with `LFTP_API_ERR_POLICY_DENIED`, allows `ChangeRemoteDir` (`cd`) to `"dir_a/sub"`, and rejects `ChangeRemoteDir` to `".."`, `"~"`, or `"/etc"` with `LFTP_API_ERR_POLICY_DENIED`.
   - `test_protocol_auth_netrc_bookmark_and_redaction_guards()` (Review Focus #1, #3, #5):
     - Reject `proto = "../../../../tmp/evil"` and disallowed schemes with `LFTP_API_ERR_POLICY_DENIED`.
     - Reject `OpenSession` and `LoginSession` when `user = "alice"` and `has_password = false` (omitted password) with `LFTP_API_ERR_INVALID_ARGUMENT` so `~/.netrc` is never read; allow explicit empty password (`has_password = true, password = ""`) and `AnonymousLoginSession`.
     - Verify `OpenSession` with `url_or_host = "ftp://alice:topsecret@127.0.0.1:2121/pub"` sets `remote_cwd == "~/pub"` (or `"/pub"` for `%2Fpub`), `has_password == true`, and `connect_url == "ftp://alice:***@127.0.0.1:2121/pub"` (zero `"topsecret"` substring anywhere in `GetSession` or `ListSessions`).
     - Verify `OpenSession` resolves a bookmark created via `BookmarkAliasCacheService::SetBookmark(..., /*save_password=*/true)` when `no_bookmark == false`, skips bookmarks when `no_bookmark == true`, and rejects `CloseSession` stale IDs with `LFTP_API_ERR_NOT_FOUND`.
   - `test_slots_and_scache_lifecycle()` (Review Focus #5):
     - Bind a session with password to slot `"prod"`, verify `GetSlot("prod")` and `ListSlots` redact the password to `"***"`, verify `ChangeRemoteDir` on the bound session updates the slot's `remote_cwd`, verify `OpenSessionFromSlot("prod")` clones a new independent session ID, verify `SetSlotUrl("stage", "http://u:pw@127.0.0.1:8080/app/")` validates protocol/confinement and redacts `"pw"`, and verify `DeleteSlot`.
     - Close an `"ftp"` session with `CloseSession(id, /*disconnect=*/false)`, verify it appears in `ListCachedSessions` (`scache`) with password redacted `"***"`, adopt it via `AdoptCachedSession(pool_index)` into a new `session_id`, recycle again, and test `CloseCachedSession` + `ClearCachedSessions`.
   - `test_loopback_mock_ftp_live_verification()`:
     - Single-threaded non-blocking `MockFtpServer` (`socket` + `O_NONBLOCK` + `bind(127.0.0.1:0)` + `listen`) stepped inside the test loop alongside `SMTask::Schedule()` + `SessionSlotService::TickVerifications()` (with `ResMgr::Set("net:max-retries", 0, "1")` and `ResMgr::Set("ftp:ssl-allow", 0, "no")` for fast deterministic plain-FTP loopback handshakes).
     - Case 1 (Valid login + initial path `verify = true`): `OpenSession` `"ftp://alice:goodpass@127.0.0.1:<port>/pub"` starts in `LFTP_API_SESSION_VERIFYING` (`BorrowSessionFileAccess` returns `LFTP_API_ERR_CONFLICT` while verifying), completes `220` -> `USER alice` (`331`) -> `PASS goodpass` (`230`) -> `PWD` (`257 "/home/alice"`) -> `CWD /home/alice/pub` (`250`), transitions to `LFTP_API_SESSION_READY` with `is_connected == true` and `remote_cwd == "/home/alice/pub"`.
     - Case 2 (Verified `cd` success & `550` failure rollback): `ChangeRemoteDir(id, "releases", /*verify=*/true)` transitions through `VERIFYING` -> `READY` (`remote_cwd == "/home/alice/pub/releases"`); `ChangeRemoteDir(id, "missing", /*verify=*/true)` receives `550 No such directory`, transitions to `LFTP_API_SESSION_ERROR` with `last_error_code == LFTP_API_ERR_NOT_FOUND`, and **preserves `remote_cwd == "/home/alice/pub/releases"`**!
     - Case 3 (Failed login `530` + credential redaction): `OpenSession` with `"badpass"` and `verify = true` receives `530 Login incorrect for ftp://alice:badpass@127.0.0.1`, transitions to `LFTP_API_SESSION_ERROR` with `last_error_code == LFTP_API_ERR_REMOTE_PROTOCOL`, and `last_error` contains `"***"` instead of `"badpass"`.
     - Case 4 (`DisconnectIdleSession`): disconnects active control socket (`is_connected == false`).

- [ ] **Step 2: Bootstrap and run build to verify failure**

Run:
```powershell
docker run --rm -v "C:/git/userdocs/lftp:/work" -w /work lftp-api-builder:ubuntu-24.04 bash -lc "./bootstrap --copy --no-git --gnulib-srcdir=/usr/share/gnulib --skip-po && ./configure --with-api && make -j\$(nproc) check TESTS=api-sessions"
```
Expected: FAIL because `src/api/SessionSlotService.{h,cc}` does not exist yet.

- [ ] **Step 3: Implement `SessionSlotService` in `src/api/SessionSlotService.{h,cc}`**

Key implementation rules:
1. Each `SessionEntry` holds monotonic `xstring_c id` (`"s1"`, `"s2"`, ...), `SMTaskRef<FileAccess> fa` (**not** `FileAccessRef`, so recycling to `SessionPool` happens *only* on `CloseSession(id, /*disconnect=*/false)` for non-`file` protocols), `xstring_c local_cwd`, `xstring_c slot_name`, `FileAccess::Path prev_cwd` (for rollback if verified `cd` fails), `bool verifying_cd`, `lftp_api_session_state_t state`, `lftp_api_err_t last_error_code`, and `xstring_c last_error`.
2. Initial `local_cwd` resolution: try `xgetcwd()` through `policy.ValidateLocalPath(cwd, &canon)`; if denied, use `policy.FirstAllowedLocalDir()`; if none configured, `local_cwd` starts empty.
3. Confined local directory helper (used by `SetLocalDir` and all `proto == "file"` `OpenSession` / `ChangeRemoteDir` calls):
   - Reject `"~"` or `"~/..."` on `file:` / `lcd` unless expanded against `$HOME` AND passing `policy.ValidateLocalPath` — even simpler and safer: expand leading `"~"` via `$HOME` if set (rejecting if unset), join relative paths against current session `local_cwd` (for `lcd`) or `fa->GetCwd().path` (for `file:` `cd`), pass the candidate absolute path to `policy.ValidateLocalPath(candidate, &canonical)`, then `stat(canonical, &st)`: return `LFTP_API_ERR_NOT_FOUND` on `ENOENT` and `LFTP_API_ERR_INVALID_ARGUMENT` on `!S_ISDIR(st.st_mode)`.
   - For `proto == "file"`, instantiate via `FileAccess::New("file", 0, 0)` and call `fa->SetCwd(FileAccess::Path(canonical))` (never leaving `LocalAccess`'s default `xgetcwd()` in place).
4. Verification state machine (`TickEntry(SessionEntry *e)`):
   - When `e->state == LFTP_API_SESSION_VERIFYING`: check `int res = e->fa->Done();`.
   - If `res == FileAccess::IN_PROGRESS`, remain `VERIFYING`.
   - If `res == FileAccess::OK`: call `e->fa->Close()`, set `e->state = LFTP_API_SESSION_READY`, `e->last_error_code = LFTP_API_OK`, `e->last_error.set("")`, and if `e->slot_name` is set, call `ConnectionSlot::Set(e->slot_name, e->fa)` / `ConnectionSlot::SetCwd(e->slot_name, e->fa->GetCwd())`.
   - If `res < 0`: capture `e->fa->StrError(res)`, redact via `ApiPolicy::RedactEmbeddedUrls` (and also replace raw `e->fa->GetPassword()` if non-empty with `"***"`!), map `FileAccess::NO_FILE` (when `e->verifying_cd`) -> `LFTP_API_ERR_NOT_FOUND` and all other protocol/login/lookup errors -> `LFTP_API_ERR_REMOTE_PROTOCOL`, call `e->fa->Close()`, restore `e->fa->SetCwd(e->prev_cwd)` if `e->verifying_cd`, and set `e->state = LFTP_API_SESSION_ERROR`.
5. Redacted `connect_url` construction: call `fa->GetConnectURL(FileAccess::NO_PASSWORD)` when `!fa->GetPassword() || !*fa->GetPassword()`, and when a password is present, call `ApiPolicy::RedactUrl(fa->GetConnectURL(FileAccess::WITH_PASSWORD), redacted)` so `connect_url` consistently displays `proto://user:***@host...` regardless of `pass_open`.

- [ ] **Step 4: Verify `api-sessions` across static, modular (`--with-modules`), ASan+UBSan, and `clang-tidy` gates**

Run:
```powershell
docker run --rm --network=none -v "C:/git/userdocs/lftp:/work" -w /work lftp-api-builder:ubuntu-24.04 bash -lc "make -j\$(nproc) && make check && make distclean && ./configure --with-modules --with-api && make -j\$(nproc) && make check && make distclean && CC=clang CXX=clang++ CFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer' CXXFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer' LDFLAGS='-fsanitize=address,undefined' ./configure --with-api && make -j\$(nproc) && ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 make check && make distclean && CC=clang CXX=clang++ ./configure --with-api && bear -- make -j\$(nproc) && clang-tidy -p compile_commands.json --checks='bugprone-*,clang-analyzer-*,cert-*,security-*,-bugprone-easily-swappable-parameters' --warnings-as-errors='*' src/api/*.cc tests/api-*.cc"
```
Expected: `PASS: api-sessions` in static, `--with-modules`, and ASan+UBSan builds (`FAIL: 0`), 0 leaks/UB, 0 `clang-tidy` warnings.

- [ ] **Step 5: Update Task 3 checkboxes & `STATUS.md`, verify `LF` endings, and commit under `userdocs`**

1. Mark Task 3 steps `- [x]` in this plan and update `docs/superpowers/STATUS.md` (`Last Completed Task: Milestone 2, Task 3`, `Next Task Up: Milestone 2, Task 4`).
2. Verify clean `git status` and `CRLF=0`.
3. Run `. $PROFILE; gh-swap userdocs`, verify `userdocs` authorship, and commit:
   `git commit -m "feat(api): add SessionSlotService with path confinement and non-blocking verification"`

---

### Task 4: `ApiContext` Integration, Public C99 ABI Expansion (`include/lftp/api.h`) & 5-Way Verification Matrix

**Files:**
- Modify: `include/lftp/api.h:97-138`
- Modify: `src/api/ApiContext.h:23-72`
- Modify: `src/api/ApiContext.cc:47-528`
- Test: `tests/api-c-abi.cc`

**Interfaces:**
- Consumes: `ApiPolicy`, `BookmarkAliasCacheService`, `SessionSlotService`, `SettingsService`.
- Produces:
  - In `src/api/ApiContext.h` (declare `BookmarkAliasCacheService bookmarks_cache;` before `SessionSlotService sessions;` so `-Wreorder` passes cleanly):
    - `BookmarkAliasCacheService &BookmarksAliasesCache()` / `const BookmarkAliasCacheService &BookmarksAliasesCache() const`
    - `SessionSlotService &Sessions()` / `const SessionSlotService &Sessions() const`
    - `ApiStatus ClearAllowedProtocols();`
    - `ApiStatus AddAllowedProtocol(const char *proto);`
    - `Step()` updated to call `SMTask::Schedule()`, `sessions.TickVerifications()`, and `SMTask::CollectGarbage()`.
  - In `include/lftp/api.h` (pure C99-compatible structs & function prototypes):
    - Structs:
      - `lftp_api_session_open_params_t` (`const char *url_or_host; const char *proto; const char *port; const char *user; const char *password; int anonymous; int no_bookmark; const char *slot_name; int verify;`) — note: `password != NULL` maps to `has_password = true`
      - `lftp_api_session_info_t` (`const char *session_id; const char *proto; const char *host; const char *port; const char *user; int has_password; const char *connect_url; const char *remote_cwd; const char *local_cwd; const char *slot_name; int is_connected; lftp_api_session_state_t state; lftp_api_err_t last_error_code; const char *last_error;`)
      - `lftp_api_slot_entry_t` (`const char *name; const char *proto; const char *host; const char *port; const char *user; int has_password; const char *connect_url; const char *remote_cwd; int is_connected;`)
      - `lftp_api_scache_entry_t` (`int pool_index; const char *proto; const char *host; const char *port; const char *user; int has_password; const char *connect_url; const char *remote_cwd; int is_connected;`)
      - `lftp_api_bookmark_entry_t` (`const char *name; const char *url;`)
      - `lftp_api_alias_entry_t` (`const char *name; const char *value;`)
      - `lftp_api_cache_status_t` (`int enabled; long bytes_used; int entry_count; long max_bytes; const char *expire; const char *expire_negative; int cache_empty_listings;`)
      - `lftp_api_cache_config_t` (`int enable_tri; long max_bytes; const char *expire; const char *expire_negative; int cache_empty_tri;`)
    - Exact C99 Function Prototypes:
      ```c
      lftp_api_err_t lftp_api_policy_clear_allowed_protocols(lftp_api_ctx_t *ctx);
      lftp_api_err_t lftp_api_policy_add_allowed_protocol(lftp_api_ctx_t *ctx, const char *proto);

      lftp_api_err_t lftp_api_session_open(
         lftp_api_ctx_t *ctx, const lftp_api_session_open_params_t *params,
         lftp_api_session_info_t **out_info);
      lftp_api_err_t lftp_api_session_get(
         lftp_api_ctx_t *ctx, const char *session_id,
         lftp_api_session_info_t **out_info);
      lftp_api_err_t lftp_api_session_list(
         lftp_api_ctx_t *ctx,
         lftp_api_session_info_t **out_items, size_t *out_count);
      lftp_api_err_t lftp_api_session_login(
         lftp_api_ctx_t *ctx, const char *session_id,
         const char *user, const char *password, int verify,
         lftp_api_session_info_t **out_info);
      lftp_api_err_t lftp_api_session_anon(
         lftp_api_ctx_t *ctx, const char *session_id, int verify,
         lftp_api_session_info_t **out_info);
      lftp_api_err_t lftp_api_session_cd(
         lftp_api_ctx_t *ctx, const char *session_id,
         const char *remote_path, int verify,
         lftp_api_session_info_t **out_info);
      lftp_api_err_t lftp_api_session_lcd(
         lftp_api_ctx_t *ctx, const char *session_id,
         const char *local_path,
         lftp_api_session_info_t **out_info);
      lftp_api_err_t lftp_api_session_disconnect_idle(
         lftp_api_ctx_t *ctx, const char *session_id, int all_sessions);
      lftp_api_err_t lftp_api_session_close(
         lftp_api_ctx_t *ctx, const char *session_id, int disconnect);
      void lftp_api_session_info_free(lftp_api_session_info_t *info);
      void lftp_api_session_info_array_free(lftp_api_session_info_t *items, size_t count);

      lftp_api_err_t lftp_api_slot_list(
         lftp_api_ctx_t *ctx,
         lftp_api_slot_entry_t **out_items, size_t *out_count);
      lftp_api_err_t lftp_api_slot_get(
         lftp_api_ctx_t *ctx, const char *slot_name,
         lftp_api_slot_entry_t **out_entry);
      lftp_api_err_t lftp_api_slot_assign_session(
         lftp_api_ctx_t *ctx, const char *slot_name, const char *session_id,
         lftp_api_slot_entry_t **out_entry);
      lftp_api_err_t lftp_api_slot_set_url(
         lftp_api_ctx_t *ctx, const char *slot_name, const char *url,
         lftp_api_slot_entry_t **out_entry);
      lftp_api_err_t lftp_api_slot_open_session(
         lftp_api_ctx_t *ctx, const char *slot_name,
         lftp_api_session_info_t **out_info);
      lftp_api_err_t lftp_api_slot_delete(lftp_api_ctx_t *ctx, const char *slot_name);
      void lftp_api_slot_entry_free(lftp_api_slot_entry_t *entry);
      void lftp_api_slot_entry_array_free(lftp_api_slot_entry_t *items, size_t count);

      lftp_api_err_t lftp_api_scache_list(
         lftp_api_ctx_t *ctx,
         lftp_api_scache_entry_t **out_items, size_t *out_count);
      lftp_api_err_t lftp_api_scache_adopt(
         lftp_api_ctx_t *ctx, int pool_index,
         lftp_api_session_info_t **out_info);
      lftp_api_err_t lftp_api_scache_close(lftp_api_ctx_t *ctx, int pool_index);
      lftp_api_err_t lftp_api_scache_clear(lftp_api_ctx_t *ctx, int *out_closed_count);
      void lftp_api_scache_entry_array_free(lftp_api_scache_entry_t *items, size_t count);

      lftp_api_err_t lftp_api_bookmark_list(
         lftp_api_ctx_t *ctx,
         lftp_api_bookmark_entry_t **out_items, size_t *out_count);
      lftp_api_err_t lftp_api_bookmark_get(
         lftp_api_ctx_t *ctx, const char *name,
         lftp_api_bookmark_entry_t **out_entry);
      lftp_api_err_t lftp_api_bookmark_set(
         lftp_api_ctx_t *ctx, const char *name, const char *url, int save_password);
      lftp_api_err_t lftp_api_bookmark_delete(lftp_api_ctx_t *ctx, const char *name);
      void lftp_api_bookmark_entry_free(lftp_api_bookmark_entry_t *entry);
      void lftp_api_bookmark_entry_array_free(lftp_api_bookmark_entry_t *items, size_t count);

      lftp_api_err_t lftp_api_alias_list(
         lftp_api_ctx_t *ctx,
         lftp_api_alias_entry_t **out_items, size_t *out_count);
      lftp_api_err_t lftp_api_alias_get(
         lftp_api_ctx_t *ctx, const char *name,
         lftp_api_alias_entry_t **out_entry);
      lftp_api_err_t lftp_api_alias_set(
         lftp_api_ctx_t *ctx, const char *name, const char *value);
      lftp_api_err_t lftp_api_alias_delete(lftp_api_ctx_t *ctx, const char *name);
      void lftp_api_alias_entry_free(lftp_api_alias_entry_t *entry);
      void lftp_api_alias_entry_array_free(lftp_api_alias_entry_t *items, size_t count);

      lftp_api_err_t lftp_api_cache_get_status(
         lftp_api_ctx_t *ctx, lftp_api_cache_status_t **out_status);
      void lftp_api_cache_status_free(lftp_api_cache_status_t *status);
      lftp_api_err_t lftp_api_cache_flush(lftp_api_ctx_t *ctx);
      lftp_api_err_t lftp_api_cache_configure(
         lftp_api_ctx_t *ctx, const lftp_api_cache_config_t *config);
      ```

- [ ] **Step 1: Extend `tests/api-c-abi.cc` with black-box C ABI tests for all Milestone 2 entrypoints**

Add test functions in `tests/api-c-abi.cc` (including **only** `"lftp/api.h"`, `<sys/stat.h>`, `<unistd.h>`, `<stdlib.h>`, `<string.h>`, `<assert.h>`):
1. `test_m2_null_guards_and_free_helpers()`:
   - Verify null `ctx`, null `params`, and null output pointer calls across every new `lftp_api_policy_*`, `lftp_api_session_*`, `lftp_api_slot_*`, `lftp_api_scache_*`, `lftp_api_bookmark_*`, `lftp_api_alias_*`, and `lftp_api_cache_*` function return `LFTP_API_ERR_INVALID_ARGUMENT` without crashing, and every `*_free(0)` / `*_array_free(0, 0)` is a safe no-op.
2. `test_m2_sessions_slots_scache_c_abi()`:
   - Configure allowed local dirs to a temporary `/tmp/lftp-c-abi-m2-XXXXXX` directory and restrict protocols via `lftp_api_policy_clear_allowed_protocols` + `lftp_api_policy_add_allowed_protocol(ctx, "ftp")` + `lftp_api_policy_add_allowed_protocol(ctx, "file")`.
   - Verify opening `"http://example.com"` fails with `LFTP_API_ERR_POLICY_DENIED` (and auto-seals policy so subsequent `lftp_api_policy_add_allowed_protocol` returns `LFTP_API_ERR_POLICY_DENIED`).
   - Open an `"ftp"` session with `user = "alice"`, `password = "s3cr3t"`, `slot_name = "s_main"`, verify `connect_url` redacts `"s3cr3t"` to `"***"`, exercise `lftp_api_session_cd`, `lftp_api_session_lcd`, `lftp_api_session_list`, `lftp_api_slot_get`, `lftp_api_slot_list`, `lftp_api_slot_open_session`, `lftp_api_session_close(..., /*disconnect=*/0)` -> `lftp_api_scache_list` -> `lftp_api_scache_adopt` -> `lftp_api_scache_clear`, and free all returned structs/arrays cleanly.
3. `test_m2_bookmarks_aliases_cache_c_abi()`:
   - Disable `bmk:auto-sync` via `lftp_api_settings_set(ctx, "bmk:auto-sync", 0, "no")`, exercise `lftp_api_bookmark_set` (`save_password = 1`), `lftp_api_bookmark_get` / `list` (asserting `"***"` redaction), `lftp_api_bookmark_delete`, `lftp_api_alias_set` (safe alias `LFTP_API_OK`, Tier-3 `"!id"` `LFTP_API_ERR_POLICY_DENIED`), `lftp_api_alias_get` / `list` / `delete`, and `lftp_api_cache_get_status` / `lftp_api_cache_configure` / `lftp_api_cache_flush`.

- [ ] **Step 2: Run build to verify `tests/api-c-abi.cc` fails to compile**

Run:
```powershell
docker run --rm -v "C:/git/userdocs/lftp:/work" -w /work lftp-api-builder:ubuntu-24.04 bash -lc "./configure --with-api && make -j\$(nproc) check TESTS=api-c-abi"
```
Expected: FAIL with undeclared Milestone 2 C ABI types and functions.

- [ ] **Step 3: Declare C99 ABI in `include/lftp/api.h` and implement wrappers in `src/api/ApiContext.{h,cc}`**

1. Add all structs and function prototypes to `include/lftp/api.h` using pure C99 types (`int` booleans, `size_t` counts, zero trailing commas in enums, zero C++-only syntax).
2. Wire `BookmarkAliasCacheService bookmarks_cache;` and `SessionSlotService sessions;` into `ApiContext` (constructed with `policy` and `bookmarks_cache`).
3. Ensure every state-mutating runtime method on `ApiContext` (session open/login/anon/cd/lcd/disconnect/close, slot assign/set/open/delete, `scache` adopt/close/clear, bookmark set/delete, alias set/delete, cache flush/configure) seals `policy` first (`if(!policy.IsSealed()) policy.Seal();`) so startup policy cannot be mutated after API operations begin.
4. Allocate all C ABI returned structs and arrays via `xmalloc`/`xstrdup` with overflow checks matching Milestone 1's `lftp_api_settings_list` pattern, and free via `xfree`.

- [ ] **Step 4: Execute strict C99 header check and full 5-way verification matrix**

Run inside `lftp-api-builder:ubuntu-24.04` (`--network=none`):
```powershell
docker run --rm --network=none -v "C:/git/userdocs/lftp:/work" -w /work lftp-api-builder:ubuntu-24.04 bash -lc "
  set -euo pipefail
  gcc -std=c99 -Wall -Wextra -pedantic -Werror -fsyntax-only -Iinclude -x c include/lftp/api.h
  clang -std=c99 -Wall -Wextra -pedantic -Werror -fsyntax-only -Iinclude -x c include/lftp/api.h

  make distclean || true
  ./configure --with-api && make -j\$(nproc) && make check

  make distclean
  ./configure --with-modules --with-api && make -j\$(nproc) && make check

  make distclean
  ./configure --without-api && make -j\$(nproc) && make check

  make distclean
  CC=clang CXX=clang++ \
    CFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer' \
    CXXFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer' \
    LDFLAGS='-fsanitize=address,undefined' \
    ./configure --with-api && make -j\$(nproc) && \
    ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1 \
    UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
    make check

  make distclean
  CC=clang CXX=clang++ ./configure --with-api && bear -- make -j\$(nproc)
  clang-tidy -p compile_commands.json \
    --checks='bugprone-*,clang-analyzer-*,cert-*,security-*,-bugprone-easily-swappable-parameters' \
    --warnings-as-errors='*' src/api/*.cc tests/api-*.cc
  make distclean
"
```
Expected:
- Pure C99 syntax check: 0 warnings/errors on both `gcc` and `clang`
- Static `--with-api`: `PASS: 7` (`ftp-mlsd`, `api-policy`, `api-settings`, `api-bookmarks-cache`, `api-sessions`, `api-c-abi`, `lftp-queue-kill`), `FAIL: 0`
- Modular `--with-modules --with-api`: `PASS: 8` (above 7 + `module1`), `FAIL: 0`
- Disabled `--without-api`: `PASS: 2`, `SKIP: 5`, `FAIL: 0`
- Clang ASan + UBSan (`detect_leaks=1`): `PASS: 7`, `FAIL: 0`, 0 leaks, 0 UB errors
- `clang-tidy`: 0 warnings/errors across all `src/api/*.cc` and `tests/api-*.cc` files.

- [ ] **Step 5: Update Task 4 checkboxes & `STATUS.md` (Milestone 2 complete), verify `LF` endings, and commit under `userdocs`**

1. Mark Task 4 steps `- [x]` in this plan and update `docs/superpowers/STATUS.md` marking **Milestone 2 Complete (4/4 tasks)** and setting **Next Task Up** to `Milestone 3 Plan Authoring — Structured Filesystem & Directory Listings (FilesystemService: cls, find, du, glob, bounded cat, mutations)`.
2. Verify `git status` is clean and `CRLF=0` across all modified/added files.
3. Run `. $PROFILE; gh-swap userdocs`, verify `userdocs` authorship, and commit:
   `git commit -m "feat(api): expose Milestone 2 sessions, slots, bookmarks, aliases, and cache in ApiContext and C ABI"`
