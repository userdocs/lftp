# Cross-Agent Handoff & Milestone Status Ledger

- **Active Branch:** `feat/native-api`
- **Design Specification:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`
- **Active Milestone:** Milestone 5, built on `m5-prep`; the user sees it before it is merged. The core fixes before it (Tasks 1 to 17) are complete
- **Active Plan:** `docs/superpowers/plans/2026-12-23-lftp-core-fixes-before-milestone-5.md`; ledger `.superpowers/sdd/2026-12-23-lftp-core-fixes-before-milestone-5/progress.md`. A draft for Milestone 5 is in the git-ignored `.superpowers/drafts/milestone-5-transfers-draft.md`
- **Execution Mode:** Subagent-driven (`superpowers:subagent-driven-development`)
- **Build Image:** `lftp-api-builder:ubuntu-26.04` (`tools/dev/Dockerfile`)

---

## Current State

- **Priority (set by the user):** The API and the CMake build come first. The fully static binary comes after both.
- **Last Completed Task:** Core fixes, Task 17 (`1ef55508`..`e1be3004`): over HTTP a plain `rm` deletes a name only after the server has just said that it is no directory; `get -E`, `mirror --Move` and `--Remove-source-files` report a source that could not be removed, over every protocol.
- **Before it:** Core fixes, Task 16 (`2247267d`..`9523ff48`): over HTTP a directory is removed only after the server has just said (PROPFIND) that it is empty; `rmdir`, `rm -r` and `mirror --Move` no longer delete what is still in it.
- **Before it:** Core fixes, Tasks 14 and 15 (`004c98ee`..`03c10212`): `mirror --loop` no longer stalls; `mirror --flat` writes through no link, never continues a file, and keeps a source file whose name another one has unless the target holds that very file. The second round (Tasks 9 to 15) is complete.
- **Before it:** Core fixes, Task 11 (`230fc306`): `mirror --Remove-source-files` and `--Move` remove a source file which they did not transfer only after the target server has confirmed that file (FTP, FISH, HTTP).
- **Before it:** Core fixes, Task 12 (`f6fca56a`..`9452158a`): a refused resume of an upload is an error and leaves the server's file as it is; an upload that is tried again never mixes the old file with the new one, and ends after `net:max-retries`.
- **Before it:** Core fixes, Task 10 (`a4311d3d`..`ca670ef8`): a server entry named `~` is a name in every command and URL, never a home directory or a site's root; a bookmark that is no URL, and a URL without a path, give an error instead of a crash.
- **Before it:** Task 13 (`4b052169`..`c394d0ee`): a FISH download and `quote` end at a random marker, a cut one is an error, and downloaded data is not translated.
- **Before it:** Task 9 (`10c56207`..`bab87090`): over FISH with `fish:charset` no file name and no uploaded data runs a command, a name which the charset cannot hold is refused, and `mirror -R -e` keeps what the server lists under another name.
- **Core fixes, first round:** Tasks 1–8 (`2b66f8e1`..`88959a9a`, final review clean): names from listings are no commands, URLs or paths; FISH listings end with a marker (`fish:use-list-marker`); `rm -r`, `chmod -R` and `mirror` follow no link and act on no doubtful entry; FTP listings with unreadable lines are marked (`FileSet::HasRejectedLines()`); `mirror -e` keeps what the source could not show. Rulings and open points: `.superpowers/sdd/2026-12-23-lftp-core-fixes-before-milestone-5/progress.md`; bugs for upstream: `.superpowers/drafts/upstream-reports.md` (the user decides each). Milestone 4: `60a54249`, rulings in `.superpowers/sdd/2026-12-22-lftp-api-milestone-4-jobs-queue-events/progress.md`.
- **After Milestone 4:** small open points of Milestones 3 and 4 (`f0c0fe3c`); an HTTP `mv`/`mmv` without `overwrite` now sends `Overwrite: F`, so a target the server hides is kept if the server honours the header.
- **After Milestone 3:** a cleanup round fixed the flaky `test_fish_no_command_injection`, PROPFIND listings that held the directory itself, and two gaps in `api.h` (`9c401be2`).
- **Next Task Up:** Milestone 5 (on `m5-prep`). Pushed up to `00f6cae0`, CI green; every further push needs the user's word.
- **Milestone 2b complete:** Task 6 (`312fe99f..a6cde3fb`): native Alpine (musl) builds with CMake, gate `bash tools/dev/verify-alpine.sh`, CI job `alpine` (not run on GitHub yet, nor its default gnulib stage). README text for the user: `.superpowers/sdd/2026-12-19-lftp-cmake-build/task-6-readme.md`.
- **Queued After the API and CMake Work:** Fully static musl binary (no dynamic dependencies), built on Alpine. Wanted by the user; no plan yet.
- **Carry Forward (Milestone 3 review):**
  - Open: a change can still be led through a link that `LIST` hides. `mmv` compares names already taken by exact text. FISH `list`/`find`/`du` return uutils' indented names. The CLI sends no `Overwrite: F` on HTTP MOVE. A lookup that ends in 403 after a 404 still reads as absent. Over hftp, MOVE names its target `hftp://` but its source `ftp://`. hftp operands without `%2F`; SFTP with `use-full-path=no` and a bare `~`.
  - Small, open: Over FISH, a killed `ls` still gives a complete-looking listing, and a harmless terminal line during a `cd` gives NOT_FOUND.
  - 32-bit: `tests/api-c-abi.cc:1979` assumes a 64-bit `long`.
  - The README has no filesystem example (the user edits it); a draft and all rulings and deferred Minors are in the git-ignored workspace `.superpowers/sdd/2026-12-20-lftp-api-milestone-3-filesystem/` (`task-10-readme-example.md`, `progress.md`).
- **Carry Forward (Milestone 4 review), before Milestone 7:** no length limit on `remote_path` in `ChangeRemoteDir`; no limit on sessions, with a look at all of them per step that is quadratic with operations; up to 64 requests in flight through suspended jobs; `lftp_api_fs_op_errors()` gives the operands of a caller's own operations unmasked; a schedule that ends while idle gives no event. An alias whose password was split by a space can still show a rest that looks like a host name.
- **Carry Forward (core fixes, second round), possible data loss, for the user:** `mirror --flat --parallel` can write two files of one name to one target at the same time.
- **Carry Forward (later):** `ftp://host/%7Ebob/` now means a directory named `~bob`, no longer bob's home: name it in the release notes (Milestone 8). Release notes too: `mirror --delete-excluded` now deletes on an SFTP target (it did nothing before), and `fish:charset` is for names and listings only, file data is no longer translated; over FISH a cut or failed download is an error (it could hang or succeed), and servers with a helper program of their own need `fish:use-list-marker no` for downloads too; `mirror --flat` ignores `-c` and, with `--Remove-source-files`, keeps files that share a name, with an error; `mirror --Move` keeps files, and links the target already has, which the target server does not confirm, with an error; a refused `put -c` is an error (it emptied or replaced the file), HTTP uploads never resume, and an FXP copy without `-c` starts from 0 after a failure; over HTTP `rmdir` (also in `rm -r`, `mirror -e`, `--Move`) needs a server with PROPFIND and is refused without it, also for FTP through an HTTP proxy; over HTTP `rm` asks the server before each file (one request more, two where PROPFIND is unknown) and is refused if the answer is unclear; `get -E`, `put -E`, `mirror --Move` and `--Remove-source-files` give an error and a non-zero exit if a source could not be removed, over every protocol; `http://host/~/` is an ordinary path (it was the root), and `ftps` URLs are written like `ftp` ones (`ftps://h/%2Fdir` for `/dir`). The `set` dump writes newlines raw. `torrent:retracker` reaches `ParsedURL` unvalidated (before Milestone 6). Rule on saved passwords reaching a client-chosen proxy through Tier 1 proxy settings (before Milestone 7). `sftp:auto-confirm`/`fish:auto-confirm` should be Tier 2. Spec 5.1 `lftp_api_poll_fds()` is in no plan. `torrent:retracker` and `--dht-bootstrap` no longer expand `bm:`; decide in Milestone 6. Core buffers one remote directory listing in memory without a limit (before Milestone 7).
- **Carry Forward (Milestone 2b):** `cmake-gate.sh` overwrites `lib/config.h`, so run it only through `verify.sh`. Other review minors: CMake paths containing spaces or used as a subproject, two-part GnuTLS versions and an empty `.tarball-version`.
- **Review Minors (Milestone 2b, Task 2):** `compare-sources.sh` does not check that each list is used by a target or that the API/non-API split matches. Live assertions were proven by hand; the gate checks only the flags. Object libraries get all TLS/zlib/expat/idn2 flags, and tests link whole archives, unlike Autotools. Static initialisation order follows archive order: only the `Timer` and `ResType` cases were checked.
- **Review Minors (Milestone 2b, Task 3):** The gate sorts skip lists in the container locale. `compare-sources.sh` misses quoted or indirect list names (`list(APPEND ${L} ...)`) and `file(GLOB)`, misreads multi-line bracket comments, and treats any `*_SOURCES` name in a CMake file as a compared list. Target names mix `liblftp-pty` and `liblftp_tasks`.
- **Review Minors (Milestone 2b, Task 4):**
  - Package: `lftp::jobs`/`lftp::tasks` used without `lftp::api` get plain archive order. OpenSSL and no-TLS packages are untested. Archive order is not proven to matter: with a consumer that opens a session, and with `api-c-abi`, every order tried exits 0.
  - Install: RPATHs are relative (`$ORIGIN`), not the plan's full library directory, so `--prefix` installs work; the modular `lftp` still gets a wrong RPATH if only one of bindir and libdir is absolute and `--prefix` moves the other. With prefix `/usr`, `lftp.conf` goes to `/etc` (Autotools' default is `/usr/etc`). With NLS on, a missing `msgfmt` stops configure.
  - Gate: the modular install is compared with Autotools by hand only. `$ORIGIN/../..` is checked for two modules only, an empty RPATH entry passes, and the consumer `ldd` check passes if no `liblftp` library is listed. `find -printf` and `stat -c` are GNU-only (Task 6).
- **Review Minors (Milestone 2b, Task 5):** The sanitizer options and flags are repeated in `verify.sh`, `ci.yml` and `CMakePresets.json`, and nothing compares them. A modular build installed with another `--prefix` looks for modules under its configured prefix (the gate's modular consumer sets `LFTP_MODULE_PATH`); the README does not say so, nor that prefix `/usr` puts `lftp.conf` in `/etc`. `tidy-gate.sh` matches CMake's JSON text, so a format change would fail it. The CI `cmake` and `clang-tidy` jobs have not run on GitHub yet; their commands and package lists pass in a plain `ubuntu:26.04` container.
- **Review Minors (Milestone 2b, Task 6):** Cases which musl cannot run (missing charsets, names read back as others) are left out with a line in the log, but the gate does not count the lines; the tests know glibc by `getconf`. libintl is linked and exported by absolute path on Alpine, also with NLS off. Wrappers whose `-dumpmachine` does not name musl (Debian's `musl-gcc`, `zig cc`) are refused. An installed modular build and `LFTP_TLS=openssl` are untested on musl. Over FTP and SFTP a character which the charset lacks goes out as `*` on musl, `?` on glibc.
- **Deferred Minor:** `lftp_api_bookmark_set` returns OK when the file could not be written, and lock contention blocks up to 5 s. Core `SFtp.cc`/`Fish.cc` still pass a host starting with `-` to `ssh` (the API refuses such hosts). Not masked: percent-encoded nested URLs (`next=ftp%3A%2F%2Fu%3Apw%40h`) and a lower-case percent-encoded echo of the session password. Milestone 1 C functions do not zero outputs on a NULL ctx.
- **Latest Verification:** `e1be3004`: all gates PASS as a normal user (static 26 tests/5 skips, modules 26/4, no-API 18/5, asan 26/5), and `verify-alpine.sh` (26/5 static, 26/4 modules).

---

## Completed Milestones

- **Milestone 4** (`docs/superpowers/plans/2026-12-22-lftp-api-milestone-4-jobs-queue-events.md`): Tasks 1–8 complete (`60a54249`).
- **Milestone 3** (`docs/superpowers/plans/2026-12-20-lftp-api-milestone-3-filesystem.md`): Tasks 1–10 complete (`5fbe89b0`).
- **Milestone 2b** (`docs/superpowers/plans/2026-12-19-lftp-cmake-build.md`): Tasks 1–6 complete (`312fe99f..a6cde3fb`).
- **Milestone 2** (`docs/superpowers/plans/2026-12-18-lftp-api-milestone-2-sessions-bookmarks.md`): Tasks 1–4 complete (`02cf25aa`).
- **Milestone 1** (`docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`): Tasks 1–5 complete (`f3eb6a46`).

---

## 8-Milestone Roadmap Summary

| Milestone | Scope | Status |
| :--- | :--- | :--- |
| **Milestone 1** | Cross-Agent Repo Tooling, GitHub Actions CI, `--with-api` Skeleton, `ApiPolicy`, `SettingsService` (`ResMgr`), System Diagnostics & C ABI | **Complete** (5/5 tasks) |
| **Milestone 2** | Sessions, Slots, Connection Cache (`SessionSlotService`) & Bookmarks/Aliases/Cache (`BookmarkAliasCacheService`) | **Complete** (4/4 tasks) |
| **Milestone 2b** | CMake build alongside Autotools: presets, `find_package(lftp)`, drift gates, native Alpine (musl) builds | **Complete** (6/6 tasks) |
| **Milestone 3** | Structured Filesystem & Directory Listings (`FilesystemService`: `cls`, `find`, `du`, `glob`, bounded `cat`, mutations) | **Complete** (12/12 tasks) |
| **Milestone 4** | Jobs, Typed Queues (`ApiQueue`, separate from `QueueFeeder`), Scheduling & `ApiEventBus` | **Complete** (12/12 tasks) |
| **Milestone 5** | Transfers & Recursive Mirror Sync (`TransferSyncService`: `get`, `put`, `mget`, `mput`, `pget`, `MirrorJob`) | Planned |
| **Milestone 6** | BitTorrent & DHT Parity (`TorrentService`) | Postponed by the user until after Milestones 5, 7 and 8 |
| **Milestone 7** | Hardened HTTP/1.1 + JSON + SSE Daemon Transport (`cmd-api` / `--api`, `llhttp`, `yyjson`, OpenAPI 3.1 + Postman CI) | Planned |
| **Milestone 8** | Opt-In Privileged Host Tier (`--api-allow-host-exec`), `libFuzzer` Harnesses & Final Documentation/Audit | Planned |
