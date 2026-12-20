# Cross-Agent Handoff & Milestone Status Ledger

- **Active Branch:** `feat/native-api`
- **Design Specification:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`
- **Active Milestone:** Milestone 2b — CMake build alongside Autotools (in progress, 3/6 tasks)
- **Active Plan:** `docs/superpowers/plans/2026-12-19-lftp-cmake-build.md`
- **Execution Mode:** Subagent-driven (`superpowers:subagent-driven-development`)
- **Build Image:** `lftp-api-builder:ubuntu-26.04` (`tools/dev/Dockerfile`)

---

## Current State

- **Priority (set by the user):** The API and the CMake build come first. Alpine (Milestone 2b, Task 6) must not delay them: Milestone 3 can start once Task 5 is done. The fully static binary comes after both.
- **Last Completed Task:** Milestone 2b, Task 3 — modules, no-API, OpenSSL and no-TLS CMake builds; exact test and skip checks in the gate (`eac29741`, review fix `dea1d6d8`, re-review clean).
- **Next Task Up:** Milestone 2b, Task 4 (installation and `find_package`) — plan `docs/superpowers/plans/2026-12-19-lftp-cmake-build.md` (design `docs/superpowers/specs/2026-12-19-lftp-cmake-build-design.md`).
- **Queued After Milestone 2b, Task 5:** Milestone 3 plan authoring (`FilesystemService`: `cls`, `find`, `du`, `glob`, bounded `cat`, mutations).
- **Queued After the API and CMake Work:** Fully static musl binary (no dynamic dependencies), built on Alpine. Wanted by the user; no plan yet.
- **Carry Forward (Milestone 3):** Define how long a borrowed `FileAccess` stays valid; re-validate `file:` paths on every operation (symlink swaps); `LsCache::IsDirectory` stores clones holding credentials in the global cache (a verified `cd` already reaches it, and they outlive the context); add an http mock, an sftp/fish open test and a foreign-entry `-user` test.
- **Carry Forward (later):** Core `mirror --script` (`src/MirrorJob.cc:380`) and the `set` dump write newlines raw; check whether a server-supplied directory name can reach the script (before Milestone 5). `torrent:retracker` reaches `ParsedURL` unvalidated (before Milestone 6). Rule on saved passwords reaching a client-chosen proxy through Tier 1 proxy settings (before Milestone 7). `sftp:auto-confirm`/`fish:auto-confirm` should be Tier 2. Spec 5.1 `lftp_api_poll_fds()` is in no plan.
- **Carry Forward (Milestone 2b):** `compare-config.sh` does not scan the copied gnulib headers, so `ENABLE_NLS` drift is unseen (Task 4). `cmake-gate.sh` overwrites `lib/config.h`, so run it only through `verify.sh`. Other review minors: CMake paths containing spaces or used as a subproject, two-part GnuTLS versions and an empty `.tarball-version`.
- **Review Minors (Milestone 2b, Task 2):** `compare-sources.sh` does not check that each list is used by a target or that the API/non-API split matches. Live assertions were proven by hand; the gate checks only the flags. Object libraries get all TLS/zlib/expat/idn2 flags, and tests link whole archives, unlike Autotools. Static initialisation order follows archive order: only the `Timer` and `ResType` cases were checked.
- **Review Minors (Milestone 2b, Task 3):** The gate does not check shared library names or SONAMEs (`liblftp-*.so.0`), prints no message if `ctest -N` or `ldd` itself fails, and sorts skip lists in the container locale. `compare-sources.sh` misses quoted or indirect list names (`list(APPEND ${L} ...)`) and `file(GLOB)`, misreads multi-line bracket comments, and treats any `*_SOURCES` name in a CMake file as a compared list. Target names mix `liblftp-pty` and `liblftp_tasks`.
- **Note for Task 4:** Modules link `liblftp-tasks`/`-jobs` explicitly (libtool leaves those symbols undefined), so installed modules need an RPATH to their own directory and to the main library directory.
- **Deferred Minor:** `lftp_api_bookmark_set` returns OK when the file could not be written, and lock contention blocks up to 5 s. Core `SFtp.cc`/`Fish.cc` still pass a host starting with `-` to `ssh` (the API refuses such hosts). Not masked: percent-encoded nested URLs (`next=ftp%3A%2F%2Fu%3Apw%40h`) and a lower-case percent-encoded echo of the session password. Milestone 1 C functions do not zero outputs on a NULL ctx.
- **Latest Verification:** `dea1d6d8`: `cmake` gate passes in 73 s with 0 failed (static 12 tests/5 skips, modules 12/4, no-API 7/5; OpenSSL and no-TLS `ldd` checks pass). All other gates last passed at `599e2ccd`; no file they build has changed since.

---

## Completed Milestones

- **Milestone 2** (`docs/superpowers/plans/2026-12-18-lftp-api-milestone-2-sessions-bookmarks.md`): Tasks 1–4 complete (`02cf25aa`).
- **Milestone 1** (`docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`): Tasks 1–5 complete (`f3eb6a46`).

---

## 8-Milestone Roadmap Summary

| Milestone | Scope | Status |
| :--- | :--- | :--- |
| **Milestone 1** | Cross-Agent Repo Tooling, GitHub Actions CI, `--with-api` Skeleton, `ApiPolicy`, `SettingsService` (`ResMgr`), System Diagnostics & C ABI | **Complete** (5/5 tasks) |
| **Milestone 2** | Sessions, Slots, Connection Cache (`SessionSlotService`) & Bookmarks/Aliases/Cache (`BookmarkAliasCacheService`) | **Complete** (4/4 tasks) |
| **Milestone 2b** | CMake build alongside Autotools: presets, `find_package(lftp)`, drift gates, native Alpine (musl) builds | In progress (3/6 tasks) |
| **Milestone 3** | Structured Filesystem & Directory Listings (`FilesystemService`: `cls`, `find`, `du`, `glob`, bounded `cat`, mutations) | Planned |
| **Milestone 4** | Jobs, Typed `QueueAction` Engine (`QueueFeeder`), Scheduling & `ApiEventBus` | Planned |
| **Milestone 5** | Transfers & Recursive Mirror Sync (`TransferSyncService`: `get`, `put`, `mget`, `mput`, `pget`, `MirrorJob`) | Planned |
| **Milestone 6** | BitTorrent & DHT Parity (`TorrentService`) | Planned |
| **Milestone 7** | Hardened HTTP/1.1 + JSON + SSE Daemon Transport (`cmd-api` / `--api`, `llhttp`, `yyjson`, OpenAPI 3.1 + Postman CI) | Planned |
| **Milestone 8** | Opt-In Privileged Host Tier (`--api-allow-host-exec`), `libFuzzer` Harnesses & Final Documentation/Audit | Planned |
