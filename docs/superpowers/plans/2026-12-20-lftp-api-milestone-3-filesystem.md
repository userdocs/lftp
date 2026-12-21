# Native `lftp` API — Milestone 3 (Structured Filesystem & Directory Listings) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Deliver `FilesystemService`: structured `cls`/`recls`/`ls`/`rels`, `find`, `du`, `glob`, bounded `cat`, `mkdir`, `rm`, `rmdir`, `mrm`, `mv`, `mmv`, `ln` and `chmod`, through the C++ service and the public C ABI.

**Architecture:** Every call starts an *operation* that `lftp_api_ctx_step()` advances and the caller polls, like session verification today. An operation owns everything it needs: a `FileAccess` clone for remote sessions, or a descriptor-relative (`openat`, `O_NOFOLLOW`) backend for `file:` sessions. One tree walker over a small backend interface serves every operation, so limits, name checks and error reporting exist once.

**Tech Stack:** C++ (`-fno-exceptions -fno-rtti`), C99 public ABI, POSIX.1-2008 `*at()` calls, GNU Autotools and CMake, `lftp-api-builder:ubuntu-26.04`.

**Spec:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md` (sections 1–3, 5.1, 5.2, 5.3 row 4, 6, 7 Milestone 3, 8)

## Global Constraints

- **Git authorship (`userdocs` only):** before every `git commit`, run `. $PROFILE; gh-swap userdocs`, then check `(git config user.name) -eq "userdocs"` and `(git config user.email) -eq "16525024+userdocs@users.noreply.github.com"`.
- **Every task commit** ticks its checkboxes here and updates `docs/superpowers/STATUS.md` (completed task, one-line gate result, next task).
- **LF line endings only.** GPLv3+ header on every new `.h` and `.cc`, copied from `src/api/ApiPolicy.h`.
- **No exceptions, no RTTI, no threads.** API code passes `-Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow`. Tests may `fork()`; they may not create threads.
- **No raw command strings:** no `FeedCmd`, `parsecmd`, `system()`, `popen()`. Also no `InputFilter`, `ArgV`-driven job or `MakeDirList`: `LocalAccess` runs `ls` through a shell for `LIST`, `LONG_LIST` and `MakeDirList` (`src/LocalAccess.cc:137`, `:702`).
- **No blocking:** never call `SMTask::Block()`, `SMTask::Roll()` or a nested loop from `src/api/`.
- **`ApiPolicy` first:** protocol check, operand check and path confinement all pass before a backend is started. Starting any operation seals the policy; reading results does not.
- **Redaction:** error text goes through `api_redact_error_text` before it is stored. Redirect targets go through `ApiPolicy::RedactEmbeddedUrls`.
- **New files:** every new source goes in both `src/Makefile.am` (`liblftp_api_la_SOURCES`) and `src/sources.cmake`; every new test program in both `tests/Makefile.am` (`check_PROGRAMS`, `_SOURCES`, `_CXXFLAGS`, `_LDADD`) and `lftp_test_api_programs` in `tests/CMakeLists.txt`. A test program has exactly one source, `<name>.cc` (`compare-sources.sh` checks it); shared test headers go in `EXTRA_DIST`.
- **Portability:** POSIX first. `O_PATH`, when defined, is an optimisation with an `O_RDONLY` fallback. No `openat2`, `renameat2`, `/proc` or GNU-only calls.
- **Tests:** no network (the gates run with `--network=none`), no skips. The container runs as root, so a test must not rely on file permissions to make a call fail.
- **Gates:** `bash tools/dev/verify.sh static` while iterating; each task names the gates it must pass before its commit.

### Test totals

Two test programs are added. The skip lists do not change, and no new test may skip.

| Build | Now | After Task 2A (`api-fs-local`) | After Task 4 (`api-fs-remote`) |
| :--- | :--- | :--- | :--- |
| static | 12 / 5 skips | 13 / 5 | 14 / 5 |
| modules | 12 / 4 | 13 / 4 | 14 / 4 |
| no-API | 7 / 5 | 7 / 5 | 7 / 5 |
| asan | 12 / 5 | 13 / 5 | 14 / 5 |

Tasks 2A and 4 each change the totals in the three lines `run_tests static`, `run_tests modules` and `run_tests asan` of `tools/dev/cmake-gate.sh`. No other task touches them.

Tasks 2 and 9 are each split in two (2A/2B, 9A/9B) to stay near ten public methods per task; "Task 2" and "Task 9" elsewhere mean both halves.

---

## Design Decisions

### D1. Lifetime of a session's `FileAccess`

**Decision: an operation never borrows. It owns a clone** (`FileAccess::Clone()`, as `CMD(rm)`, `CMD(find)` and others do in `src/commands.cc`).

- The clone copies host, port, user, password, cwd and home (`FileAccess` copy constructor), so an operation keeps the identity and directory the session had when it started.
- The clone takes over an idle connection of the same site (`src/ftpclass.cc:1152`, `src/SFtp.cc:37`, `src/Fish.cc:39`, `src/Http.cc:1191`), so it normally costs no new login. When an operation ends, its clone is kept as that session's single *idle worker*, so the next operation finds the connection. Protocol idle timers still close it.

| Event while an operation runs | Result |
| :--- | :--- |
| Session is verifying when the operation is requested | `LFTP_API_ERR_CONFLICT`, nothing starts |
| `cd` | The operation is unaffected: it uses the cwd it started with |
| Login or anonymous login accepted | The session's operations become `CANCELLED` and its idle worker is dropped: nothing goes on under the old identity |
| Slot assigned, rewritten or deleted | No effect: slots never reach an operation |
| `disconnect_idle` | The idle worker is dropped; running operations continue |
| Session closed (pooled or not) | Its operations become `CANCELLED` and its idle worker is dropped. Results already received stay until released |
| Context destroyed | Every operation is aborted and freed before the sessions (member order in `ApiContext`) |

`BorrowSessionFileAccess` stays for in-process tests. Its contract becomes: valid only until the next call on the service or the next step. `FilesystemService` must not use it.

### D2. Long-running operations

**Decision: the verification pattern fits.** `Start*` validates and returns an operation id at once; `ApiContext::Step()` runs `SMTask::Schedule()`, then `sessions.TickVerifications()`, then `filesystem.TickOperations()`, then `CollectGarbage()`; the caller polls `GetOperation`.

- States: `RUNNING`, then exactly one of `DONE`, `FAILED`, `CANCELLED`. A terminal state never changes.
- An operation is a plain object in the service table, not an `SMTask`. The `FileAccess`, `GetFileInfo` and `IOBufferFileAccess` objects inside its backend are tasks and are advanced by `Schedule()`.
- One tick handles at most 256 local directory entries, 64 local mutations or 64 KiB of `cat` data per operation, so no operation starves the loop. Local system calls themselves can still block on slow disks, as `LocalAccess` does today.
- **Cancel** takes effect inside the call. A request already sent may still be applied by the server; `items_ok` counts only confirmed work.
- **Timeout** is per operation, measured with `CLOCK_MONOTONIC` and checked every tick: `FAILED` with `LFTP_API_ERR_TIMEOUT`, partial results kept. It is needed because `net:max-retries` defaults to 1000 (`src/resource.cc:320`).
- Results stay until `ReleaseOperation`. Releasing a running operation is `LFTP_API_ERR_CONFLICT`.

### D3. Path confinement on `file:` sessions

**Decision: `file:` operations do not use `LocalAccess`.** It works on path strings and even calls `chdir()` (`src/LocalAccess.cc:155-320`, `:631`), so a check before it can always be raced. `ConfinedDir` and `LocalFsBackend` replace it:

1. Once, at start: join the operand to the session cwd, then `ApiPolicy::ValidateLocalPath` gives the canonical path (symlinks inside the root may be followed here). For mutations and `itself` listings only the *parent* is resolved and the last component is kept as typed, so a symlink is acted on and never its target. An `itself` listing of the allowed root has no parent inside: it uses `fstat` on the root's own descriptor.
2. On **every** later access, including every directory of a recursive walk: open the *outermost* allowed root that contains the path (roots may be nested, and a nested root can be swapped by anyone who can write to the outer one), then walk the canonical path one component at a time with `openat(O_DIRECTORY | O_NOFOLLOW)`. Act on the last component with an `*at()` call that does not follow symlinks.

**Guaranteed**
- No system call after the check follows a symlink below the root. A component swapped for a symlink gives `LFTP_API_ERR_POLICY_DENIED`, even if the link points to another place inside the root.
- A recursive walk never enters a symlink. `cat` opens with `O_NOFOLLOW | O_NONBLOCK` and refuses anything that is not a regular file (checked with `fstat` on the open descriptor), so a FIFO cannot block the loop.
- `rm`, `rmdir`, `mv`, `ln` and `chmod` never touch the root itself: a mutation needs a parent inside the root.

**Not guaranteed**
- If another process moves a directory that is already open out of the root, the one call using that descriptor acts on the moved directory. The next access walks again and fails.
- Hard links and mount points inside the root are treated as inside.
- The allowed root and its ancestors are trusted after startup.
- `mv`/`ln` "target must not exist" is a check before the call, not atomic (there is no portable no-replace rename).
- Remote servers: lftp sends path text, so a race on the server is out of reach.

**Tested:** Task 2 swaps directories for symlinks between start and tick, and runs a forked process that swaps continuously while listings run. Tasks 6 and 8 repeat it for `cat` and recursive `rm`. A sentinel outside the root must never be listed, read or changed.

Extra local rules: symlink targets must be relative without `..`, or absolute and accepted by `ValidateLocalPath`. `chmod` refuses setuid and setgid bits (`LFTP_API_ERR_POLICY_DENIED`), because a file owned by the API process would give its identity to other local users.

### D4. Credentials in the global caches

Four leaks exist today:
- `LsCache::IsDirectory` holds its clone in a `FileAccessRef` (`src/LsCache.cc:265`). Its destructor calls `SessionPool::Reuse`, so every lookup parks an unconnected clone *with the password* in the 64-entry connection pool.
- Each cache entry holds its own clone (`src/LsCache.cc:34`) until it expires (`cache:expire`, 60 minutes by default) and something trims it.
- `GenericParseListInfo::redir_session` is a `FileAccessRef` (`src/NetAccess.h:173`). A relative redirect puts a clone of the session in it (`src/NetAccess.cc:639`), which ends in the pool too.
- `HttpAuth::cache` (`src/HttpAuth.cc:24`) keeps user and password for the life of the process and is looked up by URI and user only (`:74-100`). A later session with the same user and a *wrong* password is sent the old one.

**Decision: three small core changes.**
1. `IsDirectory` and `redir_session` use `SMTaskRef<FileAccess>`, as `SetDirectory` already does. The clones are deleted, not pooled.
2. New `void LsCache::ForgetSite(const FileAccess *f)` deletes every entry whose clone `SameSiteAs(f)`.
3. New `virtual void FileAccess::ForgetCredentials()`, empty by default. `Http` overrides it and removes the `HttpAuth` entries of its site and user. It is virtual because HTTP is a loadable module in modular builds.

`SessionSlotService` calls both when a session is closed, when its credentials change, and in its destructor. Cached credentials therefore live no longer than the session that used them. The password must stay in the live `LsCache` entry because `SameSiteAs` compares it: without it, two logins would share listings. Cost: another session or the CLI with the *same* login loses cached listings and HTTP challenges, which are only fetched again. Sessions the user closes into the pool on purpose (`disconnect=false`) still keep their password there, as Milestone 2 defines.

### D5. Limits

| Limit | Default | Maximum | When reached |
| :--- | :--- | :--- | :--- |
| Entries returned or scanned (`max_entries`) | 10 000 | 1 000 000 | Reads: `DONE`, flag `TRUNC_ENTRIES`. Mutations: `FAILED`, `PAYLOAD_TOO_LARGE`, nothing changed |
| Recursion depth (`depth_cap`) | 64 | 256 | Reads: `DONE`, `TRUNC_DEPTH`. Mutations: `FAILED`, `PAYLOAD_TOO_LARGE`, nothing changed |
| Result memory of one operation (`max_result_bytes`) | 16 MiB | 64 MiB | Reads: `DONE`, `TRUNC_MEMORY`. Mutations: as above |
| Result memory of one context | 128 MiB | fixed | Same as the operation limit; a new start gives `RATE_LIMITED` |
| `cat` bytes (`max_bytes`) | 1 MiB | 16 MiB | `FAILED`, `PAYLOAD_TOO_LARGE`; with `allow_truncate`: `DONE`, `TRUNC_BYTES` |
| Operands per call / bytes per operand | — | 1000 / 4096 | `INVALID_ARGUMENT` |
| Stored item errors | 1000 | fixed | Counting goes on; only the first 1000 are stored |
| Running / held operations per context | 16 / 64 | fixed | `RATE_LIMITED` |
| Timeout (`timeout_ms`) | 300 000 | 86 400 000 | `FAILED`, `TIMEOUT` |

`0` means the default. A negative value or one above the maximum is `INVALID_ARGUMENT`; a `cat` limit above the maximum is `PAYLOAD_TOO_LARGE`. A depth the caller asked for (`find` with `max_depth`) is not truncation.

**Not bounded:** lftp core reads one remote directory listing completely into memory before the API sees it. Only the timeout limits that. Recorded as a carry-forward for Milestone 7.

### D6. Destructive operations

- **Explicit:** recursion needs `recursive = 1`. Wildcards are expanded only with `patterns = 1` (that is `mrm`) or in `mmv`; otherwise `*` is an ordinary character. `rm` on a directory without `recursive` fails.
- **Scan first, then change:** patterns are expanded and trees scanned completely before the first change. If a limit, the scan of an operand, or one pattern fails, nothing has been changed.
- **Order:** children before parents. A directory with a failed child is not attempted; it is reported as `LFTP_API_ERR_CONFLICT`, "not attempted: an entry below it failed".
- **Partial failure:** the operation goes on with the other items and ends `FAILED`, with the first item's code, `items_ok`, `items_failed`, and one `ApiFsItemError {path, code, message, sys_errno}` per failure. Read operations with unreadable subdirectories end `DONE` with the same counters.
- **Refused before anything starts** (`INVALID_ARGUMENT`): an empty path, `/`, `//`, `.`, `~`, `~user`, and the session's cwd, its home directory (when known) or an ancestor of either, as the target of `rm`, `rmdir` or `chmod` or as the source of `mv`; any `..` component in a mutation. On `file:` sessions the check runs again on the resolved path. It also refuses every allowed root and any ancestor of one, so an inner root of two nested ones is safe too. A new remote session has the cwd `~` and learns its home only on connecting, so these operations first list the target with `itself` (which connects) if the home is unknown, and repeat the check for **every** target before the first change. If the server never reports a home and the cwd is still `~`, an absolute target fails with `CONFLICT`, "change to an absolute directory first". On HTTP `~` means `/`. Local sessions expand `~` and `~/` through `$HOME`, as `cd` does. When the cwd, home or target has a drive letter (`C:/...` or `/C:/...`), all are compared without case, without the drive and with `\` as a separator. Any other form is an unknown base: absolute and `~` targets then fail with `CONFLICT`.
- **A pattern that matches nothing:** `FAILED` with `NOT_FOUND`, nothing changed (the CLI silently succeeds). Patterns do not match a leading `.` unless it is typed.
- **`mv`, `mmv`, `ln`:** an existing target gives `CONFLICT`. A target counts as absent only when a successful listing of its parent does not contain it and a lookup of the target itself does not find it. A `NOT_FOUND` alone is not proof on FTP and FISH, which report denied access the same way; if the parent cannot be listed, the item fails with that error. `overwrite = 1` allows replacing an entry whose type is exactly `FILE` in `mv` and `mmv`, never a directory or a symlink (FISH `mv` would move into a linked directory). On SFTP below version 5 the rename then fails with `REMOTE_PROTOCOL` and the target intact: lftp's only alternative deletes the target first (`src/SFtp.cc:607-612`). A failed `mv` never deletes its target first, unlike `mvJob` and `mmvJob` with `RemoveTargetFirst`.
- **HTTP `rmdir` is refused** with `REMOTE_PROTOCOL` on `http`, `https` and `hftp`. lftp sends a plain `DELETE dir/` (`src/Http.cc:836-840`), which WebDAV servers apply to the whole tree, and "empty" cannot be proved: the listing is normally a parsed HTML index (`http:use-propfind` is off by default), which can hide files. Callers who want the tree gone use `rm` with `recursive = 1`.
- **HTTP `rm`** without `recursive` lists the item first and goes on only if its type is exactly `FILE`; `REDIRECT` and `UNKNOWN` are refused too. `recursive = 1` on HTTP also deletes files the index does not show; this is documented in `api.h`.

### D7. Names supplied by the server

- `fs_name_is_operable` is false for an empty name, `.`, `..`, a name with `/`, and (remote only) a name with a control character.
- Such an entry is returned as data: `name` exactly as received, `operable = 0`, `path = ""`. `.` and `..` themselves are dropped. The walker never descends into it, and recursive mutations report it as a failed item instead of sending it. On SFTP and FISH, lftp core already drops names with `/` (`FileSet::ExcludeCompound`, `src/SFtp.cc:2289`, `src/Fish.cc:1183`); FTP passes them on; the HTML index parser cuts them at the slash.
- The same test applies to every component of a client operand. Why control characters are refused on remote sessions:
  - FTP writes a raw `\n` to the control connection (`src/ftpclass.cc:3458`; only `\r` is escaped), so a name could carry a second command.
  - FISH writes the raw name into a `#INFO` comment line (`src/Fish.cc:386`), so a newline would run the rest as shell commands.
- A name that starts with `~` is sent as `./~name`, also when it is the last component after a `Chdir` to its parent (a bare `~bob` means `/~bob` on HTTP, `src/Http.cc:546`, and bob's home on many FTP servers); lftp's own `./` prefix (`src/NetAccess.cc`, `src/LocalAccess.cc`) is removed from output.
- Operands in URL form (`bm:`, `slot:`, `file:`, `scheme://`) are refused as `cd` does. `%` in an operand is literal.
- **Redirects:** an HTTP listing that contains a redirect with an absolute URL makes lftp open that URL with `FileAccess::New` (`src/NetAccess.cc:658`), for any protocol, including `file:` and `sftp:`. That bypasses the protocol allowlist and D3. New core flag `FileAccess::RestrictRedirects`, set on every clone, stops it unless the URL has the session's own protocol, host and port. (`Http` also turns `Location: /path` into an absolute URL, `src/Http.cc:1051`; that one must still resolve, or a directory linked without its slash would become a `REDIRECT`.) Otherwise the entry is returned with type `REDIRECT` and a redacted target. `cat` never follows a redirect: it fails with `REMOTE_PROTOCOL`.

---

## Spec and Code Conflicts

| # | Conflict | Ruling |
| :--- | :--- | :--- |
| 1 | Spec 5.3 row 4 names `FindJob`, `FindJobDu`, `FileGlob`, `CatJob`, `mkdirJob`, `rmJob`, `mvJob`, `mmvJob`, `ChmodJob`. They print results and errors to stdout/stderr (`src/mvJob.cc:52`, `src/mmvJob.cc:56`). `FinderJob`, `mkdirJob`, `GlobURL` and `FileCopyPeerFA` also parse operands as URLs and open new sessions (`src/FindJob.cc:49`, `src/mkdirJob.cc:73`, `src/FileGlob.cc:183`, `src/FileCopy.cc:1403`), which bypasses `ApiPolicy`. | Use the layer below: `GetFileInfo`, `FileSet`, `FileInfo` and `FileAccess`. The jobs define behaviour only. Active jobs appear in Milestone 4. |
| 2 | Spec 5.1 gives `PAYLOAD_TOO_LARGE` for the `cat` limit; spec 7 asks for bounded output. | Error by default, truncation on request (D5). |
| 3 | Spec 5.2 describes `realpath` plus `O_NOFOLLOW`. `LocalAccess` can do neither safely. | D3. |
| 4 | `ls` is raw server text in the CLI. The spec asks for structured data without text scraping. | `ls`/`cls` are the same call; `rels`/`recls` set `refresh = 1`. No raw text. |
| 5 | "Streamed `cat`". There is no transport yet. | `ReadOperationData` can be called while the operation runs, with an offset. Socket streaming is Milestone 7. |
| 6 | `FileInfo::type` has no value for devices, sockets or FIFOs, and the local lister drops them (`FileInfo::LocalFile`). | The API reports them as `LFTP_API_FS_TYPE_OTHER`. |
| 7 | Spec 5.3 row 4 lists `rmdir` for every protocol; lftp cannot do it safely over HTTP. | Refused on HTTP (D6). |
| 8 | Spec 5.1 `lftp_api_poll_fds()` is in no plan. | Unchanged; operations progress through `lftp_api_ctx_step()` only. |

**Later milestones:** nothing here needs the event bus, queues, transfers or HTTP. Progress is polled now; Milestone 4 can publish the same `ApiFsOperation` record as events.

---

## Review Focus

1. **A symlink swap during a recursive delete removes files outside the confined root, or in another part of it.** Every access must walk from the root without following links. *(Task 2 listing; Task 6 `cat`; Task 8 recursive `rm`)*
2. **A file name with a newline becomes an FTP or shell command.** The server log must show no injected command, for client operands and for names from listings. *(Task 4 listings; Task 7 mutations)*
3. **A hostile HTTP listing makes lftp open `file:` or another host.** A redirect must stay data. *(Task 1 core flag; Task 4 end to end)*
4. **`rmdir` or a non-recursive `rm` on HTTP deletes a whole tree**, or `rm -r` deletes the session's own home because the home was not known yet. *(Task 7; Task 8)*
5. **Use after free when a session is closed, or the context destroyed, in the middle of an operation.** Run under ASan for every operation kind. *(Task 3 local; Task 4 remote; Task 9 C ABI)*
6. **Passwords outlive the session in `LsCache`, `SessionPool` or `HttpAuth`, or appear in item errors.** *(Task 1; Task 4)*
7. **A pattern or limit failure after some files are already deleted.** *(Task 8)*

---

## File Structure

| File | Responsibility | Task |
| :--- | :--- | :--- |
| `src/LsCache.{h,cc}`, `src/FileAccess.{h,cc}`, `src/NetAccess.{h,cc}`, `src/HttpAuth.{h,cc}`, `src/Http.{h,cc}`, `src/GetFileInfo.{h,cc}` (modify) | The only core changes: `ForgetSite`, `ForgetCredentials`, clone ownership, `RestrictRedirects`, `ErrorCode` | 1 |
| `src/api/ApiText.{h,cc}` (create) | Text checks and error redaction, moved out of `SessionSlotService.cc` | 1 |
| `src/api/SessionSlotService.{h,cc}` (modify) | `CloneForOperation`, cache purge on close and login | 1 |
| `src/api/FsPath.{h,cc}` (create) | Pure operand, name and target rules (D6, D7) | 2 |
| `src/api/ConfinedDir.{h,cc}` (create) | Descriptor walk below an allowed root (D3) | 2 |
| `src/api/FsBackend.h` (create) | Backend interface, `FsMutation` | 2 |
| `src/api/LocalFsBackend.{h,cc}` (create) | `file:` backend | 2, 6, 7 |
| `src/api/FilesystemService.{h,cc}` (create) | Operation table, limits, start, poll, cancel, results | 3, 5–8 |
| `src/api/FsOperation.{h,cc}` (create) | Operation base class, list and `cat` operations | 3, 6 |
| `src/api/RemoteFsBackend.{h,cc}` (create) | Remote backend on an owned clone | 4, 6, 7 |
| `src/api/FsTree.{h,cc}` (create) | Walker for `find`, `du`, `glob` and the mutation scan | 5 |
| `src/api/FsMutate.{h,cc}` (create) | Mutation operations | 7, 8 |
| `include/lftp/api.h`, `src/api/ApiContext.{h,cc}` (modify) | Types (Task 3 on), context wiring and C ABI | 3, 5–10 |
| `tests/api-fs-local.cc`, `tests/api-fs-remote.cc`, `tests/api-mock-ftp.h`, `tests/api-mock-fs.h` (create) | Tests and mock servers | 2, 4 |

---

### Task 1: Core Safety Fixes, Shared Text Helpers & Operation Clones

**Agent:** `lftp-implementer`, sonnet / high. **Review:** opus / high (redaction, credentials).

**Files:**
- Modify: `src/LsCache.h`, `src/LsCache.cc:261-320`, `src/FileAccess.h`, `src/FileAccess.cc` (copy constructor, `Init`), `src/NetAccess.h:173`, `src/NetAccess.cc:624-670`, `src/HttpAuth.{h,cc}`, `src/Http.{h,cc}`, `src/GetFileInfo.h`, `src/GetFileInfo.cc:258,337,422`
- Create: `src/api/ApiText.h`, `src/api/ApiText.cc`
- Modify: `src/api/SessionSlotService.h`, `src/api/SessionSlotService.cc`, `src/Makefile.am`, `src/sources.cmake`
- Test: `tests/api-policy.cc`, `tests/api-sessions.cc`

**Interfaces:**
- Consumes: `SessionSlotService` as it is at `09cc7398`.
- Produces:
  - `void LsCache::ForgetSite(const FileAccess *f);`
  - `virtual void FileAccess::ForgetCredentials();` (empty; overridden by `Http`) and `static void HttpAuth::ForgetSite(const char *site_url, const char *user);` (target `WWW` only; `site_url` ends with `/`)
  - `void FileAccess::RestrictRedirects(bool y = true);` and `bool FileAccess::RedirectsRestricted() const;` (default false; copied by the copy constructor)
  - `int GetFileInfo::ErrorCode() const;` — the `FileAccess::status` behind `ErrorText()`, `FileAccess::OK` if none is known
  - In `src/api/ApiText.h` (`namespace lftp_api`), moved from the anonymous namespace of `SessionSlotService.cc` without changing behaviour:
    ```cpp
    bool api_has(const char *s);
    const char *api_nz(const char *s);
    bool api_text_is_safe(const char *s, bool check_percent);
    bool api_looks_like_url(const char *text);
    ApiStatus api_bad_arg(const char *msg, const char *field);
    ApiStatus api_unsafe_text(const char *field);
    void api_redact_error_text(const char *raw, const char *password, xstring_c &out);
    lftp_api_err_t api_map_access_error(int res);
    ApiStatus api_join_local(const char *base_dir, const char *path, const char *field, xstring &out);
    ```
    `api_join_local` is the part of `ConfineLocalDir` before `ValidateLocalPath`: `~` and `~/` through `$HOME`, absolute as is, relative joined to `base_dir`. The `text_is_safe(path, true)` check stays in `ConfineLocalDir`, because D7 accepts such local names.
  - `ApiStatus SessionSlotService::CloneForOperation(const char *session_id, FileAccess **out_fa);` — **the caller owns `*out_fa`** (reference count 0; put it in an `SMTaskRef<FileAccess>` at once, never in a `FileAccessRef`). `NOT_FOUND` for an unknown id, `CONFLICT` while verifying, `POLICY_DENIED` if `CheckProtocol` refuses `GetVisualProto()` or `GetProto()`, `INVALID_ARGUMENT` if a remote cwd holds a control character (an SFTP server chooses it). The clone has `RestrictRedirects()` set.

- [x] **Step 1: Write the failing core tests in `tests/api-policy.cc`**

  - `test_cache_forget_site()`: with objects for `ftp://alice:pw@h1`, `ftp://bob:pw@h1` and `ftp://alice:pw@h2` (`FileAccess::New` plus `Login`, held in `SMTaskRef`), call `SetDirectory(fa, "x", true)` on each: `GetStats` reports 3 entries. After `ForgetSite(alice@h1)` it reports 2, and `IsDirectory(fa, "x")` is -1 for that object and 1 for the other two.
  - `test_cache_is_directory_does_not_pool_clones()`: count occupied `SessionPool` entries with `PeekSession`, call `FileAccess::cache->IsDirectory(fa, "x")` 100 times, drain `SMTask::CollectGarbage()`; the count is unchanged.
  - `test_redirect_restriction_is_inherited()`: default false; after `RestrictRedirects()` it is true on the object and on its `Clone()`.

- [x] **Step 2: Write the failing session tests in `tests/api-sessions.cc`**

  - `test_clone_for_operation()`: the clone is a different object with the same user and cwd; it survives `CloseSession`; a verifying session gives `CONFLICT`; an unknown id gives `NOT_FOUND`; `RedirectsRestricted()` is true.
  - `test_cache_credentials_end_with_the_session()`: open a session, `FileAccess::cache->SetDirectory(clone, "x", true)`. After each of these, `GetStats` reports 0 entries: `CloseSession(id, true)`, `CloseSession(id, false)`, `LoginSession` with another password, destruction of the service.
  - `test_foreign_entries_with_option_like_user()` (carried forward): allow `sftp`, `fish`, `ftp`. A slot and a pool entry made by `cli_access("sftp", "127.0.0.1", "-oProxyCommand=evil", "pw")`, and the same for `fish`: `OpenSessionFromSlot` and `AdoptCachedSession` return `INVALID_ARGUMENT`, the slot and pool entry are untouched, no session exists. The same user on `ftp` is accepted, because `ftp` runs no command.

- [x] **Step 3: Run `bash tools/dev/verify.sh static`**

  Expected: FAIL, unknown members `ForgetSite`, `RestrictRedirects` and `CloneForOperation`. Then comment those tests out once to see `test_cache_is_directory_does_not_pool_clones` fail on its count. `test_foreign_entries_with_option_like_user` covers Milestone 2 code that had no test, so it should pass already: prove it works by removing the check at `src/api/SessionSlotService.cc:1268` once.

- [x] **Step 4: Implement the core changes**

  - `ForgetSite`: iterate as `LsCache::Changed` does, with `IterateDelete()` when `f->SameSiteAs(c->loc)`.
  - `ResolveRedirect`: when `u.proto` is set and `session->RedirectsRestricted()`, take the relative branch (a clone of the session) with the URL's path as `loc` if the URL has the session's protocol, host and port; otherwise return false before `redir_session` is assigned. `redir_session` becomes `SMTaskRef<FileAccess>`.
  - `Http::ForgetCredentials`: `HttpAuth::ForgetSite(GetFileURL("/", NO_USER), user)`. `HttpAuth` is in the `proto-http` module, so its behaviour is tested through the HTTP mock in Task 4.
  - `GetFileInfo`: set the code wherever `saved_error_text` or `SetError` takes text from the session (`res` at lines 258 and 422, `session->GetErrorCode()` at 337 and in the `!showdir && was_directory` branch), before any `Close()`.

- [x] **Step 5: Move the helpers to `ApiText` and implement the session changes**

  Call `FileAccess::cache->ForgetSite(fa)` and `fa->ForgetCredentials()` in `CloseSession`, `StartLogin` (before `Login`), `FailVerification` (before the old credentials come back) and `~SessionSlotService`.

- [x] **Step 6: Run `bash tools/dev/verify.sh`**

  Expected: all seven gates PASS; test totals unchanged (12/5, 12/4, 7/5, 12/5).

- [x] **Step 7: Commit** — `fix(core): drop cached credentials with their session and restrict listing redirects`

---

### Task 2A: Path Rules & `ConfinedDir`

**Agent:** `lftp-implementer`, sonnet / high. **Review:** opus / high (path confinement), once for the combined diff of 2A and 2B.

**Files:**
- Create: `src/api/FsPath.{h,cc}`, `src/api/ConfinedDir.{h,cc}`, `tests/api-fs-local.cc`
- Modify: `src/api/ApiPolicy.{h,cc}`, `src/Makefile.am`, `src/sources.cmake`, `tests/Makefile.am`, `tests/CMakeLists.txt`, `tools/dev/cmake-gate.sh` (13 / 13 / 13)

**Interfaces:**
- Consumes: `ApiText.h` from Task 1; `ApiPolicy::ValidateLocalPath`.
- Produces:
  - `const char *ApiPolicy::ContainingRoot(const char *canonical_path) const;` — the **shortest** (outermost) allowed directory that contains the path, or 0. Owned by the policy. No file system access.
  - `src/api/FsPath.h`:
    ```cpp
    bool fs_name_is_operable(const char *name, bool local);
    void fs_join(const char *dir, const char *name, xstring &out);   // "" + "~x" gives "./~x"
    void fs_split(const char *path, xstring &parent, xstring &leaf); // trailing slashes ignored
    ApiStatus fs_check_operand(const char *path, bool local, const char *field);
    ApiStatus fs_check_mutation_target(const char *path, const char *cwd, const char *home, const char *field);
    ```
  - `src/api/ConfinedDir.h`:
    ```cpp
    class ConfinedDir {   // owns one directory descriptor; not copyable
    public:
       ConfinedDir();
       ~ConfinedDir();
       // canonical comes from ValidateLocalPath; no component below the root may be a symlink
       ApiStatus Open(const ApiPolicy &policy, const char *canonical, bool for_reading);
       int Fd() const;
       int Release();     // the caller owns the descriptor
       void Close();
    };
    ApiStatus fs_errno_status(int err, const char *what, const char *field);
    ```

- [x] **Step 1: Register `api-fs-local`, change the gate totals, and write the failing tests**

  - `test_operand_rules()`:
    - `fs_check_operand` refuses `""`, 4097 bytes, `"bm:x"`, `"file:/etc"`, `"ftp://h/x"`; with `local == false` also `"a\nb"`, `"a\rb"`, `"a\x7f"`; with `local == true` it accepts `"a\nb"`. `"100%0A"` and `"a:b"` are accepted.
    - `fs_name_is_operable` is false for `""`, `"."`, `".."`, `"a/b"`, `"../x"`, `"/etc"`; `"a\nb"` is true only for local.
    - `fs_check_mutation_target` with cwd `/home/alice/pub` and home `/home/alice` refuses `""`, `"/"`, `"//"`, `"."`, `"./"`, `"~"`, `"~/"`, `"~bob"`, `".."`, `"a/../b"`, `"/home/alice/pub"`, `"/home/alice"`, `"/home"`, `"~/pub"`; it accepts `"a"`, `"./a"`, `"~/other"`, `"/home/alice/pub/x"`, `"/home/alicex"`.
  - `test_confined_dir_walk()`: in a sandbox root with `a/b`, an `outside` directory beside the root, and `link -> a` inside: `Open(root/a/b)` works. Replace `a` with a symlink to `outside`: `Open(root/a/b)` gives `POLICY_DENIED`. Replace it with a symlink to another directory *inside* the root: also `POLICY_DENIED`. A missing component gives `NOT_FOUND`, a path outside every root `POLICY_DENIED`. With nested roots `root` and `root/a/b`, swapping `a` for a symlink to a directory that also has a `b` still gives `POLICY_DENIED` for `root/a/b`. The number of open descriptors is the same before and after.

- [x] **Step 2: Run `bash tools/dev/verify.sh static`** — expected: FAIL, missing headers.

- [x] **Step 3: Implement**

  - Intermediate components open with `O_PATH` if defined, else `O_RDONLY`, always with `O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC`. `ELOOP`, and `ENOTDIR` where `fstatat(AT_SYMLINK_NOFOLLOW)` shows a symlink, map to `POLICY_DENIED`.
  - Other mappings in `fs_errno_status`: `ENOENT` → `NOT_FOUND`; `EACCES`, `EPERM`, `EROFS` → `POLICY_DENIED`; `EEXIST`, `ENOTEMPTY`, `EBUSY` → `CONFLICT`; `ENOTDIR`, `EISDIR`, `EINVAL`, `ENAMETOOLONG` → `INVALID_ARGUMENT`; the rest → `INTERNAL`. `sys_errno` is always set.

- [x] **Step 4: Run `bash tools/dev/verify.sh`** — expected: all gates PASS with 13/5, 13/4, 7/5, 13/5.

- [x] **Step 5: Commit** — `feat(api): add filesystem path rules and confined directory access`

---

### Task 2B: Backend Interface & Local Listings

**Agent:** `lftp-implementer`, sonnet / high. **Review:** with 2A.

**Files:**
- Create: `src/api/FsBackend.h`, `src/api/LocalFsBackend.{h,cc}`
- Modify: `src/Makefile.am`, `src/sources.cmake`
- Test: `tests/api-fs-local.cc`

**Interfaces:**
- Consumes: `FsPath.h`, `ConfinedDir.h` (Task 2A).
- Produces:
  - `src/api/FsBackend.h`:
    ```cpp
    enum fs_poll_t { FS_PENDING, FS_READY, FS_FAILED };
    struct FsMutation {
       enum kind_t { MAKE_DIR, REMOVE_FILE, REMOVE_DIR, RENAME, HARD_LINK, SYM_LINK, CHANGE_MODE };
       kind_t kind;
       xstring_c path;    // resolved; for links the target (text as given for SYM_LINK)
       xstring_c path2;   // resolved; RENAME, HARD_LINK and SYM_LINK: the new name
       bool parents;
       mode_t mode;
       FsMutation();
    };
    class FsBackend {
    public:
       virtual ~FsBackend() {}
       virtual bool IsLocal() const = 0;
       // follow_leaf: reads that may act on a symlink's target. No network access.
       virtual ApiStatus Resolve(const char *operand, bool follow_leaf, xstring *resolved) = 0;
       // need: FileInfo bits the caller cannot do without; the backend may ask the server for each missing one
       virtual ApiStatus StartList(const char *resolved, bool itself, bool refresh, unsigned need) = 0;
       virtual ApiStatus StartRead(const char *resolved, long long offset) = 0;
       virtual ApiStatus StartMutation(const FsMutation &m) = 0;
       virtual fs_poll_t Poll(ApiStatus *error) = 0;
       // After FS_READY of a list: the caller owns the set. Names are raw, without lftp's "./".
       virtual FileSet *TakeList(bool *was_directory) = 0;
       // Bytes copied to buf; 0 with *eof false means "nothing yet".
       virtual int Read(char *buf, int size, bool *eof) = 0;
       virtual void Abort() = 0;
       // Current cwd and home; home is "" while unknown.
       virtual void GetLocation(xstring_c *cwd, xstring_c *home) const = 0;
       // Aborts and hands the connection to the caller, who owns it; 0 for backends without one.
       virtual FileAccess *TakeAccess() { return 0; }
    };
    ```
  - `class LocalFsBackend : public FsBackend { public: LocalFsBackend(const ApiPolicy &policy, const char *session_cwd); ... };` — `StartRead` and `StartMutation` return `LFTP_API_ERR_INTERNAL`, "not implemented", until Tasks 6 and 7.

- [x] **Step 1: Write the failing tests**

  - `test_local_listing()`: file, directory, symlink, dangling symlink, FIFO, names `"a\nb"`, `"~tilde"` and `"-dash"`. `TakeList` returns them all by raw name with size, mtime, mode, link count and symlink target; the FIFO has no `TYPE` bit. `StartList(link, itself = true)` returns the symlink; with `itself = false` after `Resolve(follow_leaf = true)` it returns the target's contents. `itself = true` on the allowed root returns one `DIRECTORY` entry. `..` in an operand gives `POLICY_DENIED`.
  - `test_local_listing_swap()` (Review Focus 1): `StartList(root/a)`, then swap `a` for a symlink to `outside` before the first `Poll`: `FS_FAILED` with `POLICY_DENIED`, the sentinel name never appears. Then a forked child alternates `a` between a directory and a symlink with `rename()` for two seconds while the parent lists; every result is either the real contents or an error, never the sentinel. The child is killed and reaped.
  - `test_local_listing_is_batched()`: 600 files need at least 3 `Poll` calls.

- [x] **Step 2: Run `bash tools/dev/verify.sh static`** — expected: FAIL, missing `FsBackend.h`.

- [x] **Step 3: Implement**

  - Listing: `fdopendir` on the released descriptor, at most 256 entries per `Poll`, `fstatat(AT_SYMLINK_NOFOLLOW)` and `readlinkat`. User and group names come from `PasswdCache` and `GroupCache`, as in `FileInfo::LocalFile`. The local backend ignores `need` and always fills every field.

- [x] **Step 4: Run `bash tools/dev/verify.sh`** — expected: all gates PASS with 13/5, 13/4, 7/5, 13/5.

- [x] **Step 5: Commit** — `feat(api): add the filesystem backend interface and local listings`

---

### Task 3: `FilesystemService` Operation Engine & `list` on Local Sessions

**Agent:** `lftp-implementer`, sonnet / high. **Review:** opus / high (policy order, lifetimes).

**Files:**
- Create: `src/api/FilesystemService.{h,cc}`, `src/api/FsOperation.{h,cc}`
- Modify: `include/lftp/api.h` (types only), `src/Makefile.am`, `src/sources.cmake`
- Test: `tests/api-fs-local.cc`

**Interfaces:**
- Consumes: `SessionSlotService::CloneForOperation` (Task 1), `FsBackend`, `LocalFsBackend`, `FsPath.h` (Task 2).
- Produces, in `include/lftp/api.h`:
  ```c
  typedef enum lftp_api_fs_op_kind {
     LFTP_API_FS_LIST = 0, LFTP_API_FS_FIND = 1, LFTP_API_FS_DU = 2, LFTP_API_FS_GLOB = 3, LFTP_API_FS_CAT = 4,
     LFTP_API_FS_MKDIR = 5, LFTP_API_FS_RM = 6, LFTP_API_FS_RMDIR = 7, LFTP_API_FS_MV = 8, LFTP_API_FS_MMV = 9,
     LFTP_API_FS_LN = 10, LFTP_API_FS_CHMOD = 11
  } lftp_api_fs_op_kind_t;
  typedef enum lftp_api_fs_op_state {
     LFTP_API_FS_RUNNING = 0, LFTP_API_FS_DONE = 1, LFTP_API_FS_FAILED = 2, LFTP_API_FS_CANCELLED = 3
  } lftp_api_fs_op_state_t;
  typedef enum lftp_api_fs_type {
     LFTP_API_FS_TYPE_UNKNOWN = 0, LFTP_API_FS_TYPE_FILE = 1, LFTP_API_FS_TYPE_DIRECTORY = 2,
     LFTP_API_FS_TYPE_SYMLINK = 3, LFTP_API_FS_TYPE_REDIRECT = 4, LFTP_API_FS_TYPE_OTHER = 5
  } lftp_api_fs_type_t;
  #define LFTP_API_FS_TRUNC_ENTRIES 1
  #define LFTP_API_FS_TRUNC_DEPTH   2
  #define LFTP_API_FS_TRUNC_MEMORY  4
  #define LFTP_API_FS_TRUNC_BYTES   8
  typedef struct lftp_api_fs_limits {   /* 0 in any field: the default */
     long max_entries;
     long depth_cap;
     long long max_result_bytes;
     long timeout_ms;
  } lftp_api_fs_limits_t;
  typedef struct lftp_api_fs_list_params {
     const char *path;        /* NULL or "": the session's directory */
     int itself;              /* describe the path itself, like "cls -d" */
     int refresh;             /* ignore cached listings: "recls", "rels" */
     int exact;               /* 1: also request missing sizes and exact times, one request per file */
     lftp_api_fs_limits_t limits;
  } lftp_api_fs_list_params_t;
  ```
- Produces, in `src/api/FilesystemService.h`:
  ```cpp
  struct ApiFsEntry {
     xstring_c name;               // as received
     xstring_c path;               // usable as an operand; "" when !operable
     bool operable;
     lftp_api_fs_type_t type;
     int depth;                    // 0: the start path or a direct child of a listed directory
     bool has_size;  long long size;
     bool has_mtime; long long mtime; int mtime_precision;
     bool has_mode;  unsigned mode;
     xstring_c user, group;        // "" when unknown
     int nlinks;                   // 0 when unknown
     xstring_c link_target;        // redacted for REDIRECT
     long long du_files;           // Task 5: files counted below a du entry
     ApiFsEntry();
  };
  struct ApiFsItemError { xstring_c path; lftp_api_err_t code; xstring_c message; int sys_errno; ApiFsItemError(); };
  struct ApiFsOperation {
     xstring_c op_id, session_id;
     lftp_api_fs_op_kind_t kind;
     lftp_api_fs_op_state_t state;
     lftp_api_err_t error_code;
     xstring_c error_message;      // redacted
     long entry_count;
     long long byte_count;         // cat: bytes held; du: total size
     long items_ok, items_failed;
     int truncated;                // LFTP_API_FS_TRUNC_* bits
     ApiFsOperation();
  };
  class FilesystemService {
  public:
     FilesystemService(const ApiPolicy &policy, SessionSlotService &sessions);
     ~FilesystemService();
     void TickOperations();
     ApiStatus StartList(const char *session_id, const lftp_api_fs_list_params_t &p, ApiFsOperation *out);
     ApiStatus GetOperation(const char *op_id, ApiFsOperation *out) const;
     ApiStatus ListOperations(xarray_p<ApiFsOperation> &out) const;
     ApiStatus GetEntries(const char *op_id, long offset, long max_count, xarray_p<ApiFsEntry> &out) const;
     ApiStatus GetItemErrors(const char *op_id, xarray_p<ApiFsItemError> &out) const;
     ApiStatus CancelOperation(const char *op_id);
     ApiStatus ReleaseOperation(const char *op_id);
     // Drops the idle worker; with cancel_running also cancels the session's operations.
     void ReleaseSession(const char *session_id, bool cancel_running);
  };
  ```
- Produces, in `src/api/FsOperation.h`: `class FsOperation` with `virtual void Tick() = 0`, the owned `Ref<FsBackend>`, the results, and the protected helpers `bool Charge(long long bytes)`, `bool AddEntry(ApiFsEntry *e)` (takes ownership; false when a limit is reached), `void AddItemError(const char *path, const ApiStatus &st)`, `void Finish(const ApiStatus &st)`. `Finish` calls `backend->TakeAccess()`, keeps the result for `FileAccess *TakeWorker()` (the service calls it after the tick and then owns the object), and then drops the backend. Cancel and timeout call `Abort()` and drop everything, so they leave no worker.
- **Ownership:** out structs and arrays are copies owned by the caller. Ids are `"f1"`, `"f2"`, … and never reused. `GetEntries` with `max_count` 0 returns up to 1000, at most 10 000; an offset past the end returns an empty array.

- [x] **Step 1: Write the failing tests in `tests/api-fs-local.cc`**

  - `test_list_operation()`: start returns `RUNNING`; after stepping, `DONE`, entries sorted by name with `path` joined to the operand. A file path returns one entry. A missing path: `FAILED`, `NOT_FOUND`. `path = 0` lists the session cwd. `/etc`: `StartList` returns `POLICY_DENIED` and creates no operation.
  - `test_listed_path_is_a_valid_operand()`: for every `operable` entry, including `"~tilde"`, `"-dash"` and `"a\nb"`, a list with `itself = 1` on `entry.path` returns the same name and type.
  - `test_list_limits()`: 20 files with `max_entries = 5`: `DONE`, 5 entries, `TRUNC_ENTRIES`. `max_result_bytes = 200`: `TRUNC_MEMORY`. Negative or over-maximum values: `INVALID_ARGUMENT`.
  - `test_operation_lifecycle()`: release while running gives `CONFLICT`; cancel gives `CANCELLED`, and a second cancel `CONFLICT`; after release every getter gives `NOT_FOUND`. The 17th running and the 65th held operation give `RATE_LIMITED`. `timeout_ms = 1` with the steps delayed 5 ms gives `TIMEOUT`.
  - `test_session_events()` (Review Focus 5): for a running list, close its session and call `ReleaseSession(id, true)` (`CANCELLED`), change its cwd (result from the old directory), and destroy the service (nothing leaks under ASan).

- [x] **Step 2: Run `bash tools/dev/verify.sh static`** — expected: FAIL, missing `FilesystemService.h`.

- [x] **Step 3: Implement.** Order in `StartList`: limits, operand, `CloneForOperation`, backend, `Resolve`, operation limits, then create the operation. Until Task 4, a session that is not `file:` gets `LFTP_API_ERR_INTERNAL`, "remote sessions are not supported yet".

- [x] **Step 4: Run `bash tools/dev/verify.sh`** — expected: all gates PASS, totals 13/5, 13/4, 7/5, 13/5.

- [x] **Step 5: Commit** — `feat(api): add the filesystem operation engine and structured listings`

---

### Task 4: Remote Backend & Protocol Mocks

**Agent:** `lftp-implementer`, sonnet / high. **Review:** opus / high (HTTP parsing, credentials).

**Files:**
- Create: `src/api/RemoteFsBackend.{h,cc}`, `tests/api-fs-remote.cc`, `tests/api-mock-ftp.h` (moved from `tests/api-sessions.cc:895-1230`), `tests/api-mock-fs.h`
- Modify: `src/api/FilesystemService.{h,cc}`, `src/api/FsOperation.{h,cc}`, `tests/api-sessions.cc`, `src/Makefile.am`, `src/sources.cmake`, `tests/Makefile.am` (also `EXTRA_DIST`), `tests/CMakeLists.txt`, `tools/dev/cmake-gate.sh` (14 / 14 / 14)

**Interfaces:**
- Consumes: `FsBackend` (Task 2), `GetFileInfo::ErrorCode`, `CloneForOperation` (Task 1).
- Produces:
  - `class RemoteFsBackend : public FsBackend { public: explicit RemoteFsBackend(FileAccess *fa); ... };` — **takes ownership of `fa`**. `TakeAccess` aborts, closes the object, calls `ResumeSlave()` on it if a full `IOBufferFileAccess` left it suspended (`src/buffer.cc:771`), and hands it over. `StartRead` and `StartMutation` return `LFTP_API_ERR_INTERNAL` until Tasks 6 and 7.
  - `tests/api-mock-fs.h`: `MockTree` (an in-memory tree with `AddDir`, `AddFile`, `AddRaw(dir, name)` for hostile names, `Has`), used by `MockFtpServer` (now with `PASV`, `LIST`, `RETR`, `REST`, `SIZE`, `MDTM`, `DELE`, `RMD`, `MKD`, `RNFR`/`RNTO`, `SITE CHMOD`, `SITE LINK`, `SITE SYMLINK`, and a stall switch), by `MockHttpServer` (`GET`, `HEAD`, `DELETE`, `MKCOL`, `MOVE`, Basic authentication, index pages that can hide files, `Location` replies; `PROPFIND` answers 405), and by `int mock_sftp_main(const char *mode)` (SFTP version 3 on stdin and stdout). Every mock records the raw requests in `log` (the SFTP one in a file).

- [x] **Step 1: Move the FTP mock to its header.** `api-sessions` must pass unchanged.

- [x] **Step 2: Write the failing tests in `tests/api-fs-remote.cc`**

  - `test_ftp_list()`: structured entries over a data connection: size, type, mode, symlink target; `itself`; a missing directory gives `NOT_FOUND`; a second list uses the cache (no second `LIST` in the log), and `refresh = 1` sends one. Without `exact` the log has no `MDTM` or `SIZE`; with `exact = 1` it has one per file.
  - `test_http_list()`: the index page of the HTTP mock; a 404 gives `NOT_FOUND`.
  - `test_http_redirect_stays_data()` (Review Focus 3), with `exact = 1`: one index link answers `HEAD` with `302 Location: file://<sentinel>`, another with `http://u:secret@127.0.0.1:<second mock>/x`. Both entries exist, neither has the sentinel's size, the second mock has no connection, and no entry field contains `secret`. A third link `sub` (no slash) answers `301 Location: /sub/`: it resolves to a `DIRECTORY`, also when the URL leaves out or adds the default port (prove the port rule without binding port 80). `Location: bm:NAME`, with a bookmark that names itself, stays data and returns; so does an index link `<a href="bm:NAME">`.
  - `test_destroy_during_redirect()` (Review Focus 5): hold back the `HEAD` answer of a redirect target, then close the session, and in a second run time out: no use after free under ASan.
  - `test_sftp_open_and_list()` and `test_fish_open_and_list()` (carried forward): `sftp:connect-program` is this test program with `--mock-sftp` (path from `realpath(argv[0])`), `fish:connect-program` a script in the sandbox that prints `FISH:`, changes to a sandbox directory and runs `/bin/sh`. Both are set with `ResMgr::Set` before the context exists. A session opened with `verify = 1` becomes `READY`, and its directory lists with correct types.
  - `test_hostile_names_stay_data()` (Review Focus 2): SFTP returns `"a\nDELE x"` (listed, `operable == 0`, `path == ""`), `"~root"` (operable, and listing it works), and `"../evil"` (dropped by lftp core). FTP returns `"../evil"` and `"/etc/passwd"`: listed unchanged, not operable. On FTP and FISH, `StartList` with `"a\nDELE victim"` gives `INVALID_ARGUMENT`, and the mock log or sandbox shows no effect.
  - `test_remote_lifecycle()` (Review Focus 5, 6): close the session, destroy the context, cancel and time out, each while the mock stalls in login and again in the data transfer. (The context is not wired yet: the test destroys `FilesystemService`, then `SessionSlotService`.) Afterwards `LsCache::GetStats` reports 0 entries and the pool count is unchanged. A 550 reply that echoes the password shows `***`.
  - `test_http_credentials_end_with_the_session()` (Review Focus 6): list as `alice` with the right password; close the session; a new session as `alice` with a wrong password gets 401 and never sends the old `Authorization` value (mock log). After a listing with a relative redirect the `SessionPool` count is unchanged.
  - `test_connection_reuse()`: three lists in a row cause one login; after `LoginSession` the next list logs in again.

- [x] **Step 3: Run `bash tools/dev/verify.sh static`** — expected: FAIL, remote sessions are refused.

- [x] **Step 4: Implement `RemoteFsBackend`**

  - Members in this order: `SMTaskRef<FileAccess> fa`, `FileAccessRefS ref` (non-owning; `GetFileInfo` keeps a reference to it), `SMTaskRef<GetFileInfo> info`. `Abort()` and the destructor release `info` first: its `PrepareToDie` uses the session (`src/GetFileInfo.cc:108`).
  - `StartList`: `fa->SetCwd(origin)`, then `new GetFileInfo(ref, path, itself)`, `DontPrependPath()`, `Need(need)`, `UseCache(!refresh)`. `need` decides the cost: with `DATE` or a missing `SIZE`, core sends one `MDTM`/`SIZE`/`HEAD` per entry (`src/NetAccess.cc:588-591`), also for names that are not operable. Callers pass `0` for `list` without `exact`, walks, patterns and `rm` (`NAME | TYPE` alone would stop core from asking about a file that its parent's listing hides); `SIZE` for `du`; `MODE` for a relative `chmod`; `ALL_INFO` only for `list` with `exact`. Fields the listing contains anyway are always returned. `origin` is the clone's cwd at start; an empty path becomes `"."`.
  - `TakeList` rebuilds the set without lftp's `./` prefix on names that start with `~`, because changing a name in place breaks the sort order.
  - Errors: `api_map_access_error(info->ErrorCode())`, text through `api_redact_error_text`.
  - Idle worker: the service stores the object from `TakeWorker()` under the session id in an `SMTaskRef`, replacing the previous one.

- [x] **Step 5: Run `bash tools/dev/verify.sh`** — expected: all gates PASS with 14/5, 14/4, 7/5, 14/5.

- [x] **Step 6: Commit** — `feat(api): list remote directories through operation-owned connections`

---

### Task 5: `find`, `du` and `glob`

**Agent:** `lftp-implementer`, sonnet / medium. **Review:** sonnet / high.

**Files:**
- Create: `src/api/FsTree.{h,cc}`
- Modify: `include/lftp/api.h` (types), `src/api/FilesystemService.{h,cc}`, `src/Makefile.am`, `src/sources.cmake`
- Test: `tests/api-fs-local.cc`, `tests/api-fs-remote.cc`

**Interfaces:**
- Consumes: `FsOperation`, `FsBackend`, `ApiFsEntry`.
- Produces:
  ```c
  typedef struct lftp_api_fs_find_params {
     const char *path;
     int limit_depth;         /* 1: use max_depth; 0: down to depth_cap */
     long max_depth;          /* 0: only the path itself */
     int refresh;
     lftp_api_fs_limits_t limits;
  } lftp_api_fs_find_params_t;
  typedef struct lftp_api_fs_du_params {
     const char *path;
     int limit_depth;
     long max_depth;          /* deepest directory reported; all levels are counted */
     int all_files;           /* report files too */
     int separate_dirs;       /* do not add subdirectories to their parent */
     long long block_size;    /* round each file up to this size; 0: exact bytes */
     const char *const *exclude_globs;   /* matched against the name */
     size_t exclude_count;
     int refresh;
     lftp_api_fs_limits_t limits;
  } lftp_api_fs_du_params_t;
  typedef enum lftp_api_fs_glob_type {
     LFTP_API_FS_GLOB_ANY = 0, LFTP_API_FS_GLOB_FILES = 1, LFTP_API_FS_GLOB_DIRS = 2
  } lftp_api_fs_glob_type_t;
  typedef struct lftp_api_fs_glob_params {
     const char *pattern;
     lftp_api_fs_glob_type_t type;
     int refresh;
     lftp_api_fs_limits_t limits;
  } lftp_api_fs_glob_params_t;
  ```
  - `ApiStatus FilesystemService::StartFind(const char *session_id, const lftp_api_fs_find_params_t &p, ApiFsOperation *out);`, and `StartDu` and `StartGlob` with the same shape.
  - `class FsTreeScan` in `src/api/FsTree.h`, also used by Task 8:
    ```cpp
    struct FsScanNode { xstring_c path; lftp_api_fs_type_t type; bool operable; bool has_mode; unsigned mode; int depth; };
    class FsScanSink {
    public:
       virtual ~FsScanSink() {}
       virtual bool Visit(const FileInfo &fi, const FsScanNode &node) = 0;  // false: stop, a limit was reached
       virtual void Leave(const FsScanNode &dir) = 0;                       // after the last child
       virtual void Failed(const FsScanNode &node, const ApiStatus &st) = 0;
    };
    class FsTreeScan {
    public:
       FsTreeScan(FsBackend &backend, FsScanSink &sink, long max_depth, bool refresh);
       ApiStatus StartTree(const char *resolved);     // visits the start path, then its tree
       ApiStatus StartPattern(const char *resolved_base, const char *pattern, lftp_api_fs_glob_type_t type);
       fs_poll_t Poll(ApiStatus *error);              // FS_FAILED only when the start itself fails
       bool DepthWasCut() const;
    };
    ```
- `byte_count` of a `du` operation is the total. A `du` entry has `size` (sum) and `du_files` (count), so `du -F` needs no option. Human-readable units and sorting are left to the client.

- [x] **Step 1: Write the failing tests**

  Local tree `r/{a/{f1(100),b/{f2(2000)}},c(10),.hid,link->a}`:
  - `test_find()`: preorder by name: `r`, `r/.hid`, `r/a`, `r/a/b`, `r/a/b/f2`, `r/a/f1`, `r/c`, `r/link`; the link is not entered. `max_depth = 1` stops at `r/a` without a truncation flag. `depth_cap = 1` without `limit_depth` sets `TRUNC_DEPTH`.
  - `test_find_unreadable_subdirectory()`: put 600 files in `r/a`; step until an entry below `r/a` is reported (the listing of `r` is then complete), and replace the directory `r/z` by a symlink: `DONE`, `items_failed == 1`, the rest is present.
  - `test_find_at_the_root()`: `find` with an empty path, `du` and a list with `itself = 1`, all with the allowed root as cwd, succeed.
  - `test_du()`: totals for exact bytes; `block_size = 1024` rounds each file; `separate_dirs`; `all_files`; `exclude_globs = {"f*"}`; `max_depth = 0` reports one entry with the full total. A negative `block_size` gives `INVALID_ARGUMENT`.
  - `test_glob()`: `*`, `a/*`, `*/f?`, `[ac]`, `\*` (literal), `*/f?` finds `a/f1` and not `link/f1`, no match (`DONE`, 0 entries), `.h*`; `*` does not return `.hid`. `GLOB_DIRS` keeps symlinks, as `Glob::add` does. `../*` gives `POLICY_DENIED`.
  - Remote, in `api-fs-remote`: `find` and `glob` on FTP; `test_hostile_tree()`: a mock directory that contains itself without end stops at `depth_cap` with `TRUNC_DEPTH`, and an FTP child directory named `"../.."` is listed but never opened (mock log).

- [x] **Step 2: Run `bash tools/dev/verify.sh static`** — expected: FAIL, unknown `StartFind`.

- [x] **Step 3: Implement.** The walk keeps one `FileSet` per level and lists one directory at a time. Before each listing it calls `FsBackend::SetScanLimit` with what is left of the operation's entry and memory limits (local backend; remote listings are read whole by core). When the backend reports that its scan stopped at the limit, the operation sets `TRUNC_ENTRIES` or `TRUNC_MEMORY` itself, so a budget freed by another operation during the scan cannot cut a list without a flag. Also: a test compares the backend's byte sum with the sum of `entry_bytes` over a real listing; the re-inspection charge in `FsOperation.cc` uses the `api_nz` strings; the 100 000-entry tick test prints `SKIP` (or registers as skipped) when `LFTP_API_TEST_BIG_DIR` is unset. Patterns are matched one component at a time with `fnmatch(FNM_PERIOD)`; leading components without wildcards are unquoted (`Glob::UnquoteWildcards`) and become the base, resolved like any operand. From the first wildcard on, every component is matched against a listing, and a symlink is never entered: it can only be the last component of a match. Every scanned entry counts towards `max_entries`, including entries that do not match. A local entry with neither `TYPE` nor `MODE` could not be inspected: it is reported through `Failed` (code and errno from an `itself` listing) and never entered.

- [x] **Step 4: Run `bash tools/dev/verify.sh`** — expected: all gates PASS, totals 14/5, 14/4, 7/5, 14/5.

- [x] **Step 5: Commit** — `feat(api): add find, du and glob operations`

---

### Task 6: Bounded `cat`

**Agent:** `lftp-implementer`, sonnet / medium. **Review:** opus / high (path confinement).

**Files:**
- Modify: `include/lftp/api.h` (type), `src/api/FilesystemService.{h,cc}`, `src/api/FsOperation.{h,cc}`, `src/api/LocalFsBackend.{h,cc}`, `src/api/RemoteFsBackend.{h,cc}`; core fixes in `src/Http.cc`, `src/GetFileInfo.cc`, `src/SFtp.cc`
- Test: `tests/api-fs-local.cc`, `tests/api-fs-remote.cc`

**Interfaces:**
- Consumes: `FsBackend::StartRead`, `FsBackend::Read`, `FsOperation`.
- Produces:
  ```c
  typedef struct lftp_api_fs_cat_params {
     const char *path;
     long long offset;        /* first byte, >= 0 */
     long long max_bytes;     /* 0: 1 MiB; at most 16 MiB */
     int allow_truncate;      /* 0: a longer file fails with PAYLOAD_TOO_LARGE */
     long timeout_ms;
  } lftp_api_fs_cat_params_t;
  ```
  - `ApiStatus FilesystemService::StartCat(const char *session_id, const lftp_api_fs_cat_params_t &p, ApiFsOperation *out);`
  - `ApiStatus FilesystemService::ReadOperationData(const char *op_id, long long offset, long long max_bytes, xstring *out) const;` — copies bytes already received, also while `RUNNING`. Data may contain NUL: use `out->length()`. On an operation that is not `cat`: `INVALID_ARGUMENT`.

- [x] **Step 1: Write the failing tests**

  - Both backends: exact content with NUL and CRLF bytes; empty file; `offset` in the middle and past the end (`DONE`, 0 bytes). A file of exactly `max_bytes` is `DONE` without a flag. One byte more: `FAILED`, `PAYLOAD_TOO_LARGE`, the data is dropped; with `allow_truncate`: `DONE`, `TRUNC_BYTES`, exactly `max_bytes` bytes. `max_bytes` of 16 MiB + 1: `StartCat` returns `PAYLOAD_TOO_LARGE`.
  - Local: a directory and a FIFO give `INVALID_ARGUMENT` at once (the FIFO must not block). `test_cat_swap()` (Review Focus 1): swap the file for a symlink to the sentinel after start: `POLICY_DENIED`, no sentinel byte readable.
  - Remote: a file `dir/~bob` on FTP and HTTP is requested as `./~bob` below `dir`, never as `~bob` or `/~bob` (log); FTP, HTTP and SFTP content; `offset` on FTP sends `REST`; an HTTP 302 gives `REMOTE_PROTOCOL` without a second connection; cancel during a stalled transfer.

- [x] **Step 2: Run `bash tools/dev/verify.sh static`** — expected: FAIL, unknown `StartCat`.

- [x] **Step 3: Implement**

  - Local: `openat(O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)`, `fstat`, `S_ISREG`, `pread`.
  - Remote: split the path; `SetCwd(origin)`, `Chdir(parent, false)`, `Open(leaf, FileAccess::RETRIEVE, offset)`; read through `IOBufferFileAccess` on `ref` with `SetMaxBuffered(65536)`. Read one byte past the limit to tell "exact" from "longer", then close. Release the buffer before `fa`, like `info`.
  - Core fixes carried over from the Task 4 review, each with a test:
    - `src/Http.cc:1245-1253` clears `propfind` and then calls `propfind->ErrorText()` and `ErrorFatal()`: a NULL dereference when a PROPFIND reply body fails. Copy what is needed first (HTTP mock with `http:use-propfind` on).
    - `src/GetFileInfo.cc` (info-array request for `~name`): with `http:use-propfind` on, the reply is named `~bob`, not `./~bob`, and is merged as a second entry, so the file is reported missing. When the first entry has no size or date, also look for the bare name. Use the `./` form only when the resolved directory (the cwd after `Chdir`) has a `/` before its last component.
    - `src/SFtp.cc:2140` (`SFtpDirList`): `fset` can be NULL when the session was closed; same fix as in `SFtpListInfo`. `src/SFtp.cc:2250`: pass `err` to `SetErrorCached` (no test needed, not reachable today).
    - `fish_lifecycle_case` in `tests/api-fs-remote.cc`: the fake `ls` creates a marker file, and the test waits for it before it cancels.

- [x] **Step 4: Run `bash tools/dev/verify.sh`** — expected: all gates PASS, totals 14/5, 14/4, 7/5, 14/5.

- [x] **Step 5: Commit** — `feat(api): add bounded cat operations`

---

### Task 7: Simple Mutations — `mkdir`, `rm`, `rmdir`, `mv`, `ln`, `chmod`

**Agent:** `lftp-implementer`, sonnet / high. **Review:** opus / high (path confinement, command injection).

**Files:**
- Create: `src/api/FsMutate.{h,cc}`
- Modify: `include/lftp/api.h` (types), `src/api/FilesystemService.{h,cc}`, both backends, `src/Makefile.am`, `src/sources.cmake`
- Test: `tests/api-fs-local.cc`, `tests/api-fs-remote.cc`

**Interfaces:**
- Consumes: `FsBackend::StartMutation`, `FsMutation`, `fs_check_mutation_target`.
- Produces:
  ```c
  typedef struct lftp_api_fs_paths_params {      /* mkdir, rmdir */
     const char *const *paths;
     size_t path_count;
     int parents;             /* mkdir only: create missing parents; an existing directory is not an error */
     lftp_api_fs_limits_t limits;
  } lftp_api_fs_paths_params_t;
  typedef struct lftp_api_fs_rm_params {
     const char *const *paths;
     size_t path_count;
     int patterns;            /* 1: expand wildcards ("mrm") */
     int recursive;           /* 1: remove directories with their contents */
     lftp_api_fs_limits_t limits;
  } lftp_api_fs_rm_params_t;
  typedef struct lftp_api_fs_mv_params {
     const char *from;
     const char *to;          /* a trailing "/" appends the name of "from" */
     int overwrite;           /* 1: replace an existing file, never a directory */
     long timeout_ms;
  } lftp_api_fs_mv_params_t;
  typedef struct lftp_api_fs_ln_params {
     const char *target;
     const char *link_path;
     int symbolic;
     long timeout_ms;
  } lftp_api_fs_ln_params_t;
  typedef struct lftp_api_fs_chmod_params {
     const char *const *paths;
     size_t path_count;
     const char *mode;        /* "644", "u+x,go-w" */
     int recursive;
     lftp_api_fs_limits_t limits;
  } lftp_api_fs_chmod_params_t;
  ```
  - `StartMkdir` and `StartRmdir` (`lftp_api_fs_paths_params_t`), `StartRm`, `StartMv`, `StartLn`, `StartChmod` on `FilesystemService`, each `ApiStatus (const char *session_id, const <params> &p, ApiFsOperation *out)`. Until Task 8, `patterns` and `recursive` give `LFTP_API_ERR_INTERNAL`.
  - `class FsMutateOperation : public FsOperation` with `void Append(const FsMutation &m)`; runs its list in order under the rules of D6. A tick takes a finished result before it checks the timeout, so `items_ok` never misses a confirmed change.

- [ ] **Step 1: Write the failing local tests**

  - `test_mutation_basics()`: each operation and its effect on disk. `mkdir` on an existing directory gives `CONFLICT`, with `parents` it is `DONE`. `rm` on a directory and `rmdir` on a file give `INVALID_ARGUMENT`; `rmdir` on a non-empty directory `CONFLICT`. `rm` on a symlink removes the link and keeps its target. `rm` of a file literally named `*` with `patterns = 0` removes only that file.
  - `test_refused_targets()`: every refused value from D6 for `rm`, `rmdir`, `chmod` and the source of `mv`: the `Start*` call itself fails, no operation exists, the tree is unchanged. Every allowed root is refused by its absolute path too, also a nested one.
  - `test_mv_and_ln_targets()`: existing target gives `CONFLICT`; `overwrite = 1` replaces a file, not a directory. `mv x d/` creates `d/x`. A symlink with target `../out` or `/etc/passwd` gives `POLICY_DENIED`; a hard link to a path outside the root too.
  - `test_chmod_modes()`: `"644"`, `"u+x"`, `"go-rwx"`; `"zzz"` gives `INVALID_ARGUMENT`; `"4755"` and `"u+s"` give `POLICY_DENIED`; `chmod` on a symlink does not change its target.
  - `test_partial_failure()`: `rm` of `{"ok1", "missing", "ok2"}`: `FAILED`, `NOT_FOUND`, `items_ok == 2`, `items_failed == 1`, one item error with path `missing` and `sys_errno == ENOENT`.

- [ ] **Step 2: Write the failing remote tests**

  - FTP, SFTP and FISH: each operation changes the mock tree or the sandbox, except a hard link on SFTP version 3, which fails with `REMOTE_PROTOCOL` (`src/SFtp.cc:646`). `mkdir` with `parents` creates `a/b/c` on all four protocols. HTTP: `mkdir`, `rm`, `mv`; `ln`, `chmod` and `rmdir` fail with `REMOTE_PROTOCOL`, "Operation not supported" (`Http::ModeSupported`, `src/Http.cc:507`).
  - `test_no_command_injection()` (Review Focus 2): for every operand of every operation, `"x\nDELE victim"` and `"x\r\nDELE victim"` on FTP and `"x\ntouch pwned"` on FISH give `INVALID_ARGUMENT`; the mock log and the sandbox are unchanged. Names such as `"; touch pwned"`, `"$(touch pwned)"` and `"-rf"` on FISH act only on the file with that name.
  - `test_http_delete_is_not_recursive()` (Review Focus 4): `rmdir` gives `REMOTE_PROTOCOL` for a directory with files, for one whose index hides its files, and for an empty one; `rm` on a directory, and on a link that redirects, gives `INVALID_ARGUMENT`. The log has no `DELETE`.
  - `test_tilde_leaf()`: `rm dir/~bob` on FTP and HTTP deletes `dir/~bob`; the log has no `DELE ~bob` and no `DELETE /~bob`.
  - `test_home_is_protected()` (Review Focus 4): on a new FTP session that has not connected, with home `/home/alice`: `rm`, `rmdir` and `chmod` on `/home/alice` and `/home`, and `mv` from them, end `FAILED` with `INVALID_ARGUMENT`; no changing command is in the log. A server without `PWD` gives `CONFLICT`.
  - `test_sftp_overwrite()`: `mv` with `overwrite = 1` onto an existing file on SFTP version 3 fails with `REMOTE_PROTOCOL`, and both files are still there.
  - `test_remote_mv_existing_target()`: `CONFLICT`, and no `RNFR` is sent.
  - `test_ftp_ln_with_spaces()`: an operand with a space gives `INVALID_ARGUMENT` on FTP.

- [ ] **Step 3: Run `bash tools/dev/verify.sh static`** — expected: FAIL, unknown `StartMkdir`.

- [ ] **Step 4: Implement**

  - Local: `mkdirat` (0777, so the umask decides), `unlinkat`, `renameat`, `linkat` with flags 0, `symlinkat`. `rm` and `rmdir` check the type with `fstatat(AT_SYMLINK_NOFOLLOW)` first. `chmod`: `fchmodat(AT_SYMLINK_NOFOLLOW)`; on `ENOTSUP`, `EOPNOTSUPP` or `EINVAL`, `openat(O_RDONLY | O_NOFOLLOW | O_NONBLOCK)` and `fchmod`; a symlink gives `INVALID_ARGUMENT`.
  - Remote: `rm`, `rmdir` and `chmod` use `SetCwd(origin)`, `Chdir(parent, false)`, then `Open(leaf, mode)` or `Chmod(leaf, mode)`, as `FinderJob` does, with `leaf` written `./~x` when it starts with `~`. FISH and HTTP ignore the `parents` flag of `Mkdir`, so there the operation lists each component with `itself = true` and creates the missing ones one by one. `mkdir` uses `Mkdir(path, parents)`, `mv` and `ln` use `Open2(from, to, mode)`, all with the cwd at `origin`. Operands of `mv`, `mmv`, `ln` and `mkdir` that start with `~/` are refused with `INVALID_ARGUMENT`, because not every protocol expands them there. Read `StrError` before `Close()`.
  - `mkdir` with `parents` on an existing remote directory: after a failure, list the path with `itself = true`; a directory means success.
  - FTP sends both link operands in one line separated by a space (`src/ftpclass.cc:2126`), so spaces are refused there.
  - `fs_check_mutation_target` returns `CONFLICT` at the start when the home is unknown: that means "list first, then check again", and is the final result only if the second check still says so. It returns OK for an absolute target when the cwd is absolute and the home is unknown, so an empty home from `GetLocation` must also lead to the listing first. `file:` targets are also compared, after resolving, with every allowed root and its ancestors, and with `$HOME` both as typed and canonical (a symlinked home must not be unlinked).
  - FTP only, because lftp shows some VMS and Windows paths in Unix form: a target that equals the cwd, the home or an ancestor of either when case and trailing dots are ignored, or that starts with `[` or `NAME:[`, gives `CONFLICT`. Test it with the FTP mock (home `/alice`, targets `/ALICE` and `[ALICE]`).
  - Small corrections to `fs_check_mutation_target` left by its review: the bracket and colon rule applies only when the cwd or home starts with neither `/` nor `~` (cwd and home `~bob`, target `a[1].txt` is accepted); the header sentence "accepted in every mode" gets its exception; one test passes a 4096-byte target and a long cwd.
  - Existence checks before `mv` and `ln`, the HTTP check for `rm` and the home check of D6 are fresh listings with `itself = true`.
  - FISH deletes with `rm -f` (`src/Fish.cc:493`), which succeeds for a missing file, so there `rm` lists the item first to report `NOT_FOUND`.
  - Modes: `mode_compile` and `mode_adjust` with umask 022, as `ChmodJob::GetMode`. A relative mode needs the old mode from a listing; if the server does not report it, the item fails.

- [ ] **Step 5: Run `bash tools/dev/verify.sh`** — expected: all gates PASS, totals 14/5, 14/4, 7/5, 14/5.

- [ ] **Step 6: Commit** — `feat(api): add mkdir, rm, rmdir, mv, ln and chmod operations`

---

### Task 8: Recursive and Pattern Mutations — `rm -r`, `mrm`, `mmv`, `chmod -R`

**Agent:** `lftp-implementer`, sonnet / high. **Review:** opus / high (destructive, path confinement).

**Files:**
- Modify: `include/lftp/api.h` (type), `src/api/FilesystemService.{h,cc}`, `src/api/FsMutate.{h,cc}`
- Test: `tests/api-fs-local.cc`, `tests/api-fs-remote.cc`

**Interfaces:**
- Consumes: `FsTreeScan`, `FsScanSink` (Task 5), `FsMutateOperation` (Task 7).
- Produces:
  ```c
  typedef struct lftp_api_fs_mmv_params {
     const char *const *patterns;
     size_t pattern_count;
     const char *dest_dir;
     int overwrite;
     lftp_api_fs_limits_t limits;
  } lftp_api_fs_mmv_params_t;
  ```
  - `ApiStatus FilesystemService::StartMmv(const char *session_id, const lftp_api_fs_mmv_params_t &p, ApiFsOperation *out);`
  - `patterns` and `recursive` now work in `StartRm` and `StartChmod`.

- **Scan contract (from the Task 5 review).** Nothing is changed when `FsTreeScan::WasCut()` is true or the scan did not end with `FS_READY`. The scan runs with `max_depth = -1`. A directory is removed only after `Leave(dir, true)`, which means that its whole subtree was read and every name in it can be used; otherwise it is reported "not attempted" (an HTTP `DELETE` would remove the unseen files too). Every change uses the node's resolved path, never the typed path resolved again.

- [ ] **Step 1: Write the failing tests**

  - `test_recursive_rm()`: removes the tree children first; a symlink inside is removed and its target kept; a directory without `recursive` stays.
  - `test_recursive_rm_swap()` (Review Focus 1): start on a tree of 600 files so that it needs several ticks; after the scan, swap one directory for a symlink to the outside directory, and in a second run to another directory inside the root. Neither target loses a file; the operation is `FAILED` with `POLICY_DENIED` for those items. Repeat with the forked swapper from Task 2.
  - `test_nothing_changes_before_the_scan_ends()` (Review Focus 7): `max_entries = 10` on a larger tree, `depth_cap = 1` on a deeper one, and patterns `{"a*", "nomatch*"}`: `FAILED` with `PAYLOAD_TOO_LARGE`, `PAYLOAD_TOO_LARGE` and `NOT_FOUND`, `items_ok == 0`, every file still there.
  - `test_failed_child_protects_parent()`: an entry that cannot be removed: its parent directories are reported "not attempted", siblings are removed. Make the failure with a hostile SFTP name remotely, and locally by replacing a file with a directory after the scan.
  - `test_mrm_matches()`: `*` skips `.hid`; `*/f?` with a symlinked directory in the tree removes nothing through the link; a match that is a directory fails without `recursive`; a match equal to the cwd or an ancestor is refused; two patterns that match the same file remove it once.
  - `test_mmv()`: moves every match into `dest_dir`; `dest_dir` missing or not a directory fails before anything moves; an existing target gives `CONFLICT` for that item and the others move; two matches with the same name: the second gives `CONFLICT` even with `overwrite = 1`.
  - `test_recursive_chmod()`: children first; symlinks are skipped and counted in neither counter.
  - Remote: `rm -r`, `mrm` and `mmv` on FTP and SFTP. With the names `"../evil"` (FTP) and `"a\nb"` (SFTP) in the tree, neither appears in a request, both are item errors. HTTP `rm -r` deletes files first. `rm -r /home/alice` and `mrm /home/*` on an unconnected FTP session with that home change nothing.
  - Cancel after some deletions: `CANCELLED`, and `items_ok` equals the number of files gone.

- [ ] **Step 2: Run `bash tools/dev/verify.sh static`** — expected: FAIL, `patterns` and `recursive` give `INTERNAL`.

- [ ] **Step 3: Implement.** Phase 1 scans every operand with `refresh = 1` into one list (`Leave` gives children-first order); any limit, start failure or unmatched pattern ends the operation. An entry that could not be inspected becomes a failed item, is never unlinked, and protects its parents. Phase 2 removes duplicates and checks every operand and every match with `fs_check_mutation_target`, using the cwd and home from `GetLocation` now that the backend is connected. Phase 3 runs the list. `mmv` lists `dest_dir` once and checks names against that list, adding each name it moves.

- [ ] **Step 4: Run `bash tools/dev/verify.sh`** — expected: all gates PASS, totals 14/5, 14/4, 7/5, 14/5.

- [ ] **Step 5: Commit** — `feat(api): add recursive and pattern mutations`

---

### Task 9A: `ApiContext` Wiring & C ABI — Operations and `list`

**Agent:** `lftp-implementer`, sonnet / high. **Review:** sonnet / high, once for the combined diff of 9A and 9B.

**Files:**
- Modify: `include/lftp/api.h`, `src/api/ApiContext.{h,cc}`
- Test: `tests/api-c-abi.cc`

**Interfaces:**
- Consumes: `FilesystemService` (Tasks 3–5).
- Produces in C++: `FilesystemService &ApiContext::Filesystem();`. The member is declared **after** `sessions`, so it is destroyed first. `Step()` calls `filesystem.TickOperations()` after `sessions.TickVerifications()`. `TickOperations` does not keep an idle worker for a session that no longer exists. After a successful session call, `ApiContext` calls `ReleaseSession`: `CloseSession`, `LoginSession` and `AnonymousLoginSession` with `cancel_running = true`; `DisconnectIdleSession` with false (every session for `all_sessions`).
- **Sealing:** each C start function checks its arguments, calls `ApiContext::Seal()`, then the service. Getters, cancel and release do not seal.
- Produces in C:
  ```c
  typedef struct lftp_api_fs_op {
     const char *op_id; const char *session_id;
     lftp_api_fs_op_kind_t kind; lftp_api_fs_op_state_t state;
     lftp_api_err_t error_code; const char *error_message;
     long entry_count; long long byte_count;
     long items_ok; long items_failed;
     int truncated;
  } lftp_api_fs_op_t;
  typedef struct lftp_api_fs_entry {
     const char *name; const char *path; int operable;
     lftp_api_fs_type_t type; int depth;
     int has_size; long long size;
     int has_mtime; long long mtime; int mtime_precision;
     int has_mode; unsigned mode;
     const char *user; const char *group; int nlinks;
     const char *link_target; long long du_files;
  } lftp_api_fs_entry_t;
  typedef struct lftp_api_fs_item_error {
     const char *path; lftp_api_err_t code; const char *message; int sys_errno;
  } lftp_api_fs_item_error_t;

  lftp_api_err_t lftp_api_fs_list(lftp_api_ctx_t *ctx, const char *session_id,
     const lftp_api_fs_list_params_t *params, lftp_api_fs_op_t **out_op);
  lftp_api_err_t lftp_api_fs_op_get(lftp_api_ctx_t *ctx, const char *op_id, lftp_api_fs_op_t **out_op);
  lftp_api_err_t lftp_api_fs_op_list(lftp_api_ctx_t *ctx, lftp_api_fs_op_t **out_items, size_t *out_count);
  lftp_api_err_t lftp_api_fs_op_entries(lftp_api_ctx_t *ctx, const char *op_id, long offset, long max_count,
     lftp_api_fs_entry_t **out_items, size_t *out_count);
  lftp_api_err_t lftp_api_fs_op_errors(lftp_api_ctx_t *ctx, const char *op_id,
     lftp_api_fs_item_error_t **out_items, size_t *out_count);
  lftp_api_err_t lftp_api_fs_op_cancel(lftp_api_ctx_t *ctx, const char *op_id);
  lftp_api_err_t lftp_api_fs_op_release(lftp_api_ctx_t *ctx, const char *op_id);

  void lftp_api_fs_op_free(lftp_api_fs_op_t *op);
  void lftp_api_fs_op_array_free(lftp_api_fs_op_t *items, size_t count);
  void lftp_api_fs_entry_array_free(lftp_api_fs_entry_t *items, size_t count);
  void lftp_api_fs_item_error_array_free(lftp_api_fs_item_error_t *items, size_t count);
  ```
- **Ownership:** as for sessions in `api.h`: the caller frees every returned struct or array with the matching function; free functions accept NULL; outputs are zeroed on entry, then NULL arguments are checked; text is never NULL; `lftp_api_fs_op_free` frees the copy, `lftp_api_fs_op_release` drops the operation. Parameter strings are copied during the call.

- [ ] **Step 1: Write the failing tests in `tests/api-c-abi.cc`**

  - `test_m3_null_guards_and_free_helpers()`: NULL `ctx`, `params`, `op_id` and outputs give `INVALID_ARGUMENT` for every function; outputs are zeroed on refusal; every free function accepts NULL.
  - `test_m3_read_operations()`: in a sandbox, a list to `DONE` with steps; page through entries with `offset`; a zeroed list params struct means "session directory, defaults"; `op_get` after release gives `NOT_FOUND`; the policy is sealed by the first start and not by a getter on a fresh context.
  - `test_m3_session_calls_release_operations()`: `lftp_api_session_close` and `lftp_api_session_login` cancel a running operation of that session and of no other.
  - `test_m3_destroy_with_running_operations()` (Review Focus 5): destroy the context with one running and one finished operation; another context's `active_sm_tasks` returns to its value from before.

- [ ] **Step 2: Run `bash tools/dev/verify.sh static`** — expected: FAIL, undefined `lftp_api_fs_list`.

- [ ] **Step 3: Implement**, with the existing `populate_c_*`, `clear_c_*` and `free_one` helpers. Document operations, limits (the D5 table) and the confinement guarantees in a block comment like the one for sessions.

- [ ] **Step 4: Run `bash tools/dev/verify.sh`** — expected: all gates PASS (`c99` covers the header), totals 14/5, 14/4, 7/5, 14/5.

- [ ] **Step 5: Commit** — `feat(api): expose filesystem operations and listings through the C ABI`

---

### Task 9B: C ABI — `find`, `du` and `glob`

**Agent:** `lftp-implementer`, sonnet / medium. **Review:** with 9A.

**Files:**
- Modify: `include/lftp/api.h`, `src/api/ApiContext.cc`
- Test: `tests/api-c-abi.cc`

**Interfaces:**
- Consumes: Task 5 and Task 9A.
- Produces:
  ```c
  lftp_api_err_t lftp_api_fs_find(lftp_api_ctx_t *ctx, const char *session_id,
     const lftp_api_fs_find_params_t *params, lftp_api_fs_op_t **out_op);
  lftp_api_err_t lftp_api_fs_du(lftp_api_ctx_t *ctx, const char *session_id,
     const lftp_api_fs_du_params_t *params, lftp_api_fs_op_t **out_op);
  lftp_api_err_t lftp_api_fs_glob(lftp_api_ctx_t *ctx, const char *session_id,
     const lftp_api_fs_glob_params_t *params, lftp_api_fs_op_t **out_op);
  ```

- [ ] **Step 1: Write the failing tests:** `test_m3_tree_operations()`: NULL guards as in 9A; `find`, `du` with `exclude_globs`, and `glob` to `DONE` on a sandbox tree, with the entries and the `du` total checked; a NULL or empty `pattern`, and a NULL element in `exclude_globs`, give `INVALID_ARGUMENT`.

- [ ] **Step 2: Run `bash tools/dev/verify.sh static`** — expected: FAIL, undefined `lftp_api_fs_find`.

- [ ] **Step 3: Implement.**

- [ ] **Step 4: Run `bash tools/dev/verify.sh`** — expected: all gates PASS, totals 14/5, 14/4, 7/5, 14/5.

- [ ] **Step 5: Commit** — `feat(api): expose find, du and glob through the C ABI`

---

### Task 10: C ABI — `cat`, Mutations & Milestone Verification

**Agent:** `lftp-implementer`, sonnet / high. **Review:** sonnet / high; then the milestone review: `lftp-reviewer`, opus / high, over the whole Milestone 3 range.

**Files:**
- Modify: `include/lftp/api.h`, `src/api/ApiContext.{h,cc}`, `README.md` (a short filesystem example)
- Test: `tests/api-c-abi.cc`

**Interfaces:**
- Consumes: Tasks 6–9.
- Produces:
  ```c
  lftp_api_err_t lftp_api_fs_cat(lftp_api_ctx_t *ctx, const char *session_id,
     const lftp_api_fs_cat_params_t *params, lftp_api_fs_op_t **out_op);
  lftp_api_err_t lftp_api_fs_op_read(lftp_api_ctx_t *ctx, const char *op_id, long long offset, long long max_bytes,
     void **out_data, size_t *out_size);
  lftp_api_err_t lftp_api_fs_mkdir(lftp_api_ctx_t *ctx, const char *session_id,
     const lftp_api_fs_paths_params_t *params, lftp_api_fs_op_t **out_op);
  lftp_api_err_t lftp_api_fs_rmdir(lftp_api_ctx_t *ctx, const char *session_id,
     const lftp_api_fs_paths_params_t *params, lftp_api_fs_op_t **out_op);
  lftp_api_err_t lftp_api_fs_rm(lftp_api_ctx_t *ctx, const char *session_id,
     const lftp_api_fs_rm_params_t *params, lftp_api_fs_op_t **out_op);
  lftp_api_err_t lftp_api_fs_mv(lftp_api_ctx_t *ctx, const char *session_id,
     const lftp_api_fs_mv_params_t *params, lftp_api_fs_op_t **out_op);
  lftp_api_err_t lftp_api_fs_mmv(lftp_api_ctx_t *ctx, const char *session_id,
     const lftp_api_fs_mmv_params_t *params, lftp_api_fs_op_t **out_op);
  lftp_api_err_t lftp_api_fs_ln(lftp_api_ctx_t *ctx, const char *session_id,
     const lftp_api_fs_ln_params_t *params, lftp_api_fs_op_t **out_op);
  lftp_api_err_t lftp_api_fs_chmod(lftp_api_ctx_t *ctx, const char *session_id,
     const lftp_api_fs_chmod_params_t *params, lftp_api_fs_op_t **out_op);
  void lftp_api_fs_data_free(void *data);
  ```
  `*out_data` belongs to the caller (`lftp_api_fs_data_free`), is never NULL on success, and has a NUL byte after `*out_size` bytes.

- [ ] **Step 1: Write the failing tests in `tests/api-c-abi.cc`**

  - `test_m3_mutation_null_guards()`: as in Task 9; a NULL `paths` with `path_count > 0`, a NULL element, and `path_count` 0 or 1001 give `INVALID_ARGUMENT`.
  - `test_m3_cat_and_mutations()`: `mkdir` with parents, `ln`, `chmod`, `cat` with NUL bytes, `mv`, `mmv`, `rm` with patterns, recursive `rm`, `rmdir`, each checked on disk.
  - `test_m3_zeroed_params_are_harmless()`: a zeroed params struct for every mutation gives `INVALID_ARGUMENT` and changes nothing.

- [ ] **Step 2: Run `bash tools/dev/verify.sh static`** — expected: FAIL, undefined `lftp_api_fs_cat`.

- [ ] **Step 3: Implement, and add the README example.**

- [ ] **Step 4: Run `bash tools/dev/verify.sh`** — expected: all seven gates PASS, totals 14/5, 14/4, 7/5, 14/5.

- [ ] **Step 5: Commit** — `feat(api): expose cat and filesystem mutations through the C ABI`

- [ ] **Step 6: Milestone review.** Fix Critical and Important findings in fresh fix rounds, then set Milestone 3 to complete in `STATUS.md` and add the carry-forwards below.

---

## Carry Forward

- **Before Milestone 5:** core `lftp` still sends newlines in names raw over FTP (`src/ftpclass.cc:3458`) and FISH (`src/Fish.cc:386`). The API blocks them, the CLI and `mirror` do not. Transfers on `file:` sessions need the D3 rules for upload sources and download targets.
- **Before Milestone 7:** one remote directory listing is buffered in memory by core without a limit. `lftp_api_poll_fds()` must also wake the loop for operation timeouts.

## Minor Review Findings

From the plan review of 2026-12-20 (opus / high). Its Critical and Important findings are worked into the tasks above. Of the minor ones, the text check in `api_join_local`, the lifecycle test before the context exists, where sealing happens, HTTP names with `/`, `rm -f` on FISH and the suspended idle worker are fixed in Tasks 1, 4, 7 and 9A. Open:

- Not checked by the reviewer, so prove them early in Task 4: whether the SFTP and FISH mocks work through `PtyShell` under ASan and libtool wrappers, and whether `clang-tidy` accepts the shared test headers.
- The existence check before `mv`, `mmv` and `ln` is not atomic on any backend. HTTP `MOVE` sends no `Overwrite` header (`src/Http.cc:849`), so a target created in between is replaced.
