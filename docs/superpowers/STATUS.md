# Cross-Agent Handoff & Milestone Status Ledger

- **Active Branch:** `feat/native-api`
- **Design Specification:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`
- **Active Milestone:** core fixes before Milestone 5 (ordered by the user 2026-12-23); Milestone 4 is complete
- **Active Plan:** `docs/superpowers/plans/2026-12-23-lftp-core-fixes-before-milestone-5.md`; ledger `.superpowers/sdd/2026-12-23-lftp-core-fixes-before-milestone-5/progress.md`. A draft for Milestone 5 is in the git-ignored `.superpowers/drafts/milestone-5-transfers-draft.md`
- **Execution Mode:** Subagent-driven (`superpowers:subagent-driven-development`)
- **Build Image:** `lftp-api-builder:ubuntu-26.04` (`tools/dev/Dockerfile`)

---

## Current State

- **Priority (set by the user):** The API and the CMake build come first. Alpine (Milestone 2b, Task 6) stays open but must not delay Milestone 3. The fully static binary comes after both.
- **Last Completed Task:** Core fixes, Task 7 (`4fa66887`: an FTP listing with lines which were not understood is marked, `FileSet::HasRejectedLines()`; nothing is removed on its word), after Task 6 (`c016476d`: `rm -r`, `chmod -R` and `mirror` check links and skip doubtful entries), after Task 4 (`bea5fae0`: `mirror -e` goes through no linked directory of the target), after Task 5 (`cd0da7df`: every FISH listing ends with a random marker, `fish:use-list-marker`), after Task 3 (`bb24f7fc`: no name from a listing can put a command into a `mirror` script), after Tasks 1 (`2b66f8e1`: names from a listing are never read as URLs; a heap overflow in `Buffer::Prepend` that a redirect could reach) and 2 (`8fd00893`: FTP and FISH refuse names with a line break). Milestone 4 is complete (`60a54249`); its rulings: `.superpowers/sdd/2026-12-22-lftp-api-milestone-4-jobs-queue-events/progress.md`.
- **After Milestone 4:** small open points of Milestones 3 and 4 (`f0c0fe3c`); an HTTP `mv`/`mmv` without `overwrite` now sends `Overwrite: F`, so a target the server hides is kept if the server honours the header.
- **After Milestone 3:** a cleanup round fixed the flaky `test_fish_no_command_injection`, PROPFIND listings that held the directory itself, and two gaps in `api.h` (`9c401be2`).
- **Next Task Up:** Task 8 of the core fixes (final review). Then stop: Milestone 5 and Alpine wait for the user's decisions. Nothing is pushed yet.
- **Open, Not Blocking:** Milestone 2b, Task 6 (native Alpine builds) — plan `docs/superpowers/plans/2026-12-19-lftp-cmake-build.md`.
- **Queued After the API and CMake Work:** Fully static musl binary (no dynamic dependencies), built on Alpine. Wanted by the user; no plan yet.
- **Carry Forward (Milestone 3 review):**
  - Before Milestone 5: the CLI's `rm -r` (and by reading `mirror`) still trusts forged FISH/FTP `ls` lines and FISH end markers; the API guards are off there. On FTP servers that send newlines in names raw, a change can still be led through a link by twelve forged DOS lines (`FtpListInfo.cc`, `ParseLongList`), by a link that `LIST` hides, or by a link with a leading space (single `chmod`). `mmv` compares names already taken by exact text. FISH `list`/`find`/`du` return uutils' indented names. The CLI sends no `Overwrite: F` on HTTP MOVE. A lookup that ends in 403 after a 404 still reads as absent. Over hftp, MOVE names its target `hftp://` but its source `ftp://`. hftp operands without `%2F`; SFTP with `use-full-path=no` and a bare `~`.
  - Small, open: Over FISH, a killed `ls` still gives a complete-looking listing, and a harmless terminal line during a `cd` gives NOT_FOUND.
  - Alpine: `tests/api-c-abi.cc:1979` assumes a 64-bit `long`; `test_m3_item_errors` needs a build tree that uid 65534 can search.
  - The README has no filesystem example (the user edits it); a draft and all rulings and deferred Minors are in the git-ignored workspace `.superpowers/sdd/2026-12-20-lftp-api-milestone-3-filesystem/` (`task-10-readme-example.md`, `progress.md`).
- **Carry Forward (Milestone 4 review), before Milestone 7:** no length limit on `remote_path` in `ChangeRemoteDir`; no limit on sessions, with a look at all of them per step that is quadratic with operations; up to 64 requests in flight through suspended jobs; `lftp_api_fs_op_errors()` gives the operands of a caller's own operations unmasked; a schedule that ends while idle gives no event. An alias whose password was split by a space can still show a rest that looks like a host name.
- **Carry Forward (later):** `ftp://host/%7Ebob/` now means a directory named `~bob`, no longer bob's home: name it in the release notes (Milestone 8). Core `mirror --script` (`src/MirrorJob.cc:380`) and the `set` dump write newlines raw; check whether a server-supplied directory name can reach the script (before Milestone 5). `torrent:retracker` reaches `ParsedURL` unvalidated (before Milestone 6). Rule on saved passwords reaching a client-chosen proxy through Tier 1 proxy settings (before Milestone 7). `sftp:auto-confirm`/`fish:auto-confirm` should be Tier 2. Spec 5.1 `lftp_api_poll_fds()` is in no plan. With `fish:charset` Shift_JIS, Big5 or GBK a file name can still run a command on a FISH server (a `|` or `\` byte made after quoting; not shown through lftp yet). `torrent:retracker` and `--dht-bootstrap` no longer expand `bm:`; decide in Milestone 6. Core buffers one remote directory listing in memory without a limit (before Milestone 7).
- **Carry Forward (Milestone 2b):** `cmake-gate.sh` overwrites `lib/config.h`, so run it only through `verify.sh`. Other review minors: CMake paths containing spaces or used as a subproject, two-part GnuTLS versions and an empty `.tarball-version`.
- **Review Minors (Milestone 2b, Task 2):** `compare-sources.sh` does not check that each list is used by a target or that the API/non-API split matches. Live assertions were proven by hand; the gate checks only the flags. Object libraries get all TLS/zlib/expat/idn2 flags, and tests link whole archives, unlike Autotools. Static initialisation order follows archive order: only the `Timer` and `ResType` cases were checked.
- **Review Minors (Milestone 2b, Task 3):** The gate sorts skip lists in the container locale. `compare-sources.sh` misses quoted or indirect list names (`list(APPEND ${L} ...)`) and `file(GLOB)`, misreads multi-line bracket comments, and treats any `*_SOURCES` name in a CMake file as a compared list. Target names mix `liblftp-pty` and `liblftp_tasks`.
- **Review Minors (Milestone 2b, Task 4):**
  - Package: `lftp::jobs`/`lftp::tasks` used without `lftp::api` get plain archive order. OpenSSL and no-TLS packages are untested. Archive order is not proven to matter: with a consumer that opens a session, and with `api-c-abi`, every order tried exits 0.
  - Install: RPATHs are relative (`$ORIGIN`), not the plan's full library directory, so `--prefix` installs work; the modular `lftp` still gets a wrong RPATH if only one of bindir and libdir is absolute and `--prefix` moves the other. With prefix `/usr`, `lftp.conf` goes to `/etc` (Autotools' default is `/usr/etc`). With NLS on, a missing `msgfmt` stops configure.
  - Gate: the modular install is compared with Autotools by hand only. `$ORIGIN/../..` is checked for two modules only, an empty RPATH entry passes, and the consumer `ldd` check passes if no `liblftp` library is listed. `find -printf` and `stat -c` are GNU-only (Task 6).
- **Review Minors (Milestone 2b, Task 5):** The sanitizer options and flags are repeated in `verify.sh`, `ci.yml` and `CMakePresets.json`, and nothing compares them. A modular build installed with another `--prefix` looks for modules under its configured prefix (the gate's modular consumer sets `LFTP_MODULE_PATH`); the README does not say so, nor that prefix `/usr` puts `lftp.conf` in `/etc`. `tidy-gate.sh` matches CMake's JSON text, so a format change would fail it. The CI `cmake` and `clang-tidy` jobs have not run on GitHub yet; their commands and package lists pass in a plain `ubuntu:26.04` container.
- **Deferred Minor:** `lftp_api_bookmark_set` returns OK when the file could not be written, and lock contention blocks up to 5 s. Core `SFtp.cc`/`Fish.cc` still pass a host starting with `-` to `ssh` (the API refuses such hosts). Not masked: percent-encoded nested URLs (`next=ftp%3A%2F%2Fu%3Apw%40h`) and a lower-case percent-encoded echo of the session password. Milestone 1 C functions do not zero outputs on a NULL ctx.
- **Latest Verification:** `4fa66887`: all gates PASS (static 24 tests/5 skips, modules 24/4, no-API 16/5, asan 24/5).

---

## Completed Milestones

- **Milestone 4** (`docs/superpowers/plans/2026-12-22-lftp-api-milestone-4-jobs-queue-events.md`): Tasks 1–8 complete (`60a54249`).
- **Milestone 3** (`docs/superpowers/plans/2026-12-20-lftp-api-milestone-3-filesystem.md`): Tasks 1–10 complete (`5fbe89b0`).
- **Milestone 2** (`docs/superpowers/plans/2026-12-18-lftp-api-milestone-2-sessions-bookmarks.md`): Tasks 1–4 complete (`02cf25aa`).
- **Milestone 1** (`docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`): Tasks 1–5 complete (`f3eb6a46`).

---

## 8-Milestone Roadmap Summary

| Milestone | Scope | Status |
| :--- | :--- | :--- |
| **Milestone 1** | Cross-Agent Repo Tooling, GitHub Actions CI, `--with-api` Skeleton, `ApiPolicy`, `SettingsService` (`ResMgr`), System Diagnostics & C ABI | **Complete** (5/5 tasks) |
| **Milestone 2** | Sessions, Slots, Connection Cache (`SessionSlotService`) & Bookmarks/Aliases/Cache (`BookmarkAliasCacheService`) | **Complete** (4/4 tasks) |
| **Milestone 2b** | CMake build alongside Autotools: presets, `find_package(lftp)`, drift gates, native Alpine (musl) builds | In progress (5/6 tasks) |
| **Milestone 3** | Structured Filesystem & Directory Listings (`FilesystemService`: `cls`, `find`, `du`, `glob`, bounded `cat`, mutations) | **Complete** (12/12 tasks) |
| **Milestone 4** | Jobs, Typed Queues (`ApiQueue`, separate from `QueueFeeder`), Scheduling & `ApiEventBus` | **Complete** (12/12 tasks) |
| **Milestone 5** | Transfers & Recursive Mirror Sync (`TransferSyncService`: `get`, `put`, `mget`, `mput`, `pget`, `MirrorJob`) | Planned |
| **Milestone 6** | BitTorrent & DHT Parity (`TorrentService`) | Planned |
| **Milestone 7** | Hardened HTTP/1.1 + JSON + SSE Daemon Transport (`cmd-api` / `--api`, `llhttp`, `yyjson`, OpenAPI 3.1 + Postman CI) | Planned |
| **Milestone 8** | Opt-In Privileged Host Tier (`--api-allow-host-exec`), `libFuzzer` Harnesses & Final Documentation/Audit | Planned |
