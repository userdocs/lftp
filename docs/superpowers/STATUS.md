# Cross-Agent Handoff & Milestone Status Ledger

- **Active Branch:** `feat/native-api`
- **Design Specification:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`
- **Active Milestone:** Milestone 3 — Structured filesystem and directory listings (in progress, 9/12 tasks)
- **Active Plan:** `docs/superpowers/plans/2026-12-20-lftp-api-milestone-3-filesystem.md`
- **Execution Mode:** Subagent-driven (`superpowers:subagent-driven-development`)
- **Build Image:** `lftp-api-builder:ubuntu-26.04` (`tools/dev/Dockerfile`)

---

## Current State

- **Priority (set by the user):** The API and the CMake build come first. Alpine (Milestone 2b, Task 6) stays open but must not delay Milestone 3. The fully static binary comes after both.
- **Last Completed Task:** Milestone 3, Task 8 — recursive `rm` and `chmod`, `mrm` and `mmv` (`2292d719`, five fix rounds). Core fixes on the way: FTP sent an entry named `~` or `~bob` as a home directory (`ftpclass.cc`: `SendCWD`, `path_to_send`), and with `http:use-propfind` a listing of `/~bob` was the root's (`Http.cc`).
- **Next Task Up:** Milestone 3, Task 9A (C ABI: operations and `list`), then 9B with 10 as one dispatch. The user has given the go-ahead for 9A only.
- **Open, Not Blocking:** Milestone 2b, Task 6 (native Alpine builds) — plan `docs/superpowers/plans/2026-12-19-lftp-cmake-build.md`.
- **Queued After the API and CMake Work:** Fully static musl binary (no dynamic dependencies), built on Alpine. Wanted by the user; no plan yet.
- **Before the Milestone 3 Review:** `test_fish_no_command_injection` fails about 2 % of the time under load, because a FISH parent listing comes back empty or without a name; if such listings count as complete, `mrm`/`mmv` can end DONE with matches left behind. PROPFIND listings of `/~bob` hold the directory itself (`HttpDirXML.cc:125`). All deferred Minors are in the ledger `progress.md`.
- **Carry Forward (later):** `ftp://host/%7Ebob/` now means a directory named `~bob`, no longer bob's home: name it in the release notes (Milestone 8). Core `mirror --script` (`src/MirrorJob.cc:380`) and the `set` dump write newlines raw; check whether a server-supplied directory name can reach the script (before Milestone 5). `torrent:retracker` reaches `ParsedURL` unvalidated (before Milestone 6). Rule on saved passwords reaching a client-chosen proxy through Tier 1 proxy settings (before Milestone 7). `sftp:auto-confirm`/`fish:auto-confirm` should be Tier 2. Spec 5.1 `lftp_api_poll_fds()` is in no plan. Core FTP and FISH send newlines in names raw; the API will refuse them, the CLI and `mirror` do not (before Milestone 5). Server file names such as `bm:x` or `file:x` are parsed as URLs in `mirror` (`MirrorJob.cc:408`, `:1082`) and `mget` (`mgetJob.cc:79`): a crash, or a request to a bookmark's site with its saved login; must be fixed before Milestone 5. `torrent:retracker` and `--dht-bootstrap` no longer expand `bm:`; decide in Milestone 6. Core buffers one remote directory listing in memory without a limit (before Milestone 7).
- **Carry Forward (Milestone 2b):** `cmake-gate.sh` overwrites `lib/config.h`, so run it only through `verify.sh`. Other review minors: CMake paths containing spaces or used as a subproject, two-part GnuTLS versions and an empty `.tarball-version`.
- **Review Minors (Milestone 2b, Task 2):** `compare-sources.sh` does not check that each list is used by a target or that the API/non-API split matches. Live assertions were proven by hand; the gate checks only the flags. Object libraries get all TLS/zlib/expat/idn2 flags, and tests link whole archives, unlike Autotools. Static initialisation order follows archive order: only the `Timer` and `ResType` cases were checked.
- **Review Minors (Milestone 2b, Task 3):** The gate sorts skip lists in the container locale. `compare-sources.sh` misses quoted or indirect list names (`list(APPEND ${L} ...)`) and `file(GLOB)`, misreads multi-line bracket comments, and treats any `*_SOURCES` name in a CMake file as a compared list. Target names mix `liblftp-pty` and `liblftp_tasks`.
- **Review Minors (Milestone 2b, Task 4):**
  - Package: `lftp::jobs`/`lftp::tasks` used without `lftp::api` get plain archive order. OpenSSL and no-TLS packages are untested. Archive order is not proven to matter: with a consumer that opens a session, and with `api-c-abi`, every order tried exits 0.
  - Install: RPATHs are relative (`$ORIGIN`), not the plan's full library directory, so `--prefix` installs work; the modular `lftp` still gets a wrong RPATH if only one of bindir and libdir is absolute and `--prefix` moves the other. With prefix `/usr`, `lftp.conf` goes to `/etc` (Autotools' default is `/usr/etc`). With NLS on, a missing `msgfmt` stops configure.
  - Gate: the modular install is compared with Autotools by hand only. `$ORIGIN/../..` is checked for two modules only, an empty RPATH entry passes, and the consumer `ldd` check passes if no `liblftp` library is listed. `find -printf` and `stat -c` are GNU-only (Task 6).
- **Review Minors (Milestone 2b, Task 5):** The sanitizer options and flags are repeated in `verify.sh`, `ci.yml` and `CMakePresets.json`, and nothing compares them. A modular build installed with another `--prefix` looks for modules under its configured prefix (the gate's modular consumer sets `LFTP_MODULE_PATH`); the README does not say so, nor that prefix `/usr` puts `lftp.conf` in `/etc`. `tidy-gate.sh` matches CMake's JSON text, so a format change would fail it. The CI `cmake` and `clang-tidy` jobs have not run on GitHub yet; their commands and package lists pass in a plain `ubuntu:26.04` container.
- **Deferred Minor:** `lftp_api_bookmark_set` returns OK when the file could not be written, and lock contention blocks up to 5 s. Core `SFtp.cc`/`Fish.cc` still pass a host starting with `-` to `ssh` (the API refuses such hosts). Not masked: percent-encoded nested URLs (`next=ftp%3A%2F%2Fu%3Apw%40h`) and a lower-case percent-encoded echo of the session password. Milestone 1 C functions do not zero outputs on a NULL ctx.
- **Latest Verification:** `2292d719`: all gates PASS (static 14 tests/5 skips, modules 14/4, no-API 7/5, asan 14/5); `cmake` on a rerun after the intermittent FISH test above.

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
| **Milestone 2b** | CMake build alongside Autotools: presets, `find_package(lftp)`, drift gates, native Alpine (musl) builds | In progress (5/6 tasks) |
| **Milestone 3** | Structured Filesystem & Directory Listings (`FilesystemService`: `cls`, `find`, `du`, `glob`, bounded `cat`, mutations) | In progress (9/12 tasks) |
| **Milestone 4** | Jobs, Typed `QueueAction` Engine (`QueueFeeder`), Scheduling & `ApiEventBus` | Planned |
| **Milestone 5** | Transfers & Recursive Mirror Sync (`TransferSyncService`: `get`, `put`, `mget`, `mput`, `pget`, `MirrorJob`) | Planned |
| **Milestone 6** | BitTorrent & DHT Parity (`TorrentService`) | Planned |
| **Milestone 7** | Hardened HTTP/1.1 + JSON + SSE Daemon Transport (`cmd-api` / `--api`, `llhttp`, `yyjson`, OpenAPI 3.1 + Postman CI) | Planned |
| **Milestone 8** | Opt-In Privileged Host Tier (`--api-allow-host-exec`), `libFuzzer` Harnesses & Final Documentation/Audit | Planned |
