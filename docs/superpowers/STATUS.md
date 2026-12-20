# Cross-Agent Handoff & Milestone Status Ledger

- **Active Branch:** `feat/native-api`
- **Design Specification:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`
- **Active Milestone:** Milestone 2b — CMake build alongside Autotools (not started)
- **Active Plan:** `docs/superpowers/plans/2026-12-19-lftp-cmake-build.md`
- **Execution Mode:** Subagent-driven (`superpowers:subagent-driven-development`)
- **Build Image:** `lftp-api-builder:ubuntu-26.04` (`tools/dev/Dockerfile`)

---

## Current State

- **Last Completed Task:** Milestone 2, Task 4 — `ApiContext` integration and C99 ABI (`b8d9de7c`, `5e91a521`, `49b19c7c`, review fixes `54378d85`), then the final milestone review (fixes `27cfe054`). **Milestone 2 is complete.**
- **Next Task Up:** Milestone 2b, CMake build alongside Autotools, Task 1 — plan `docs/superpowers/plans/2026-12-19-lftp-cmake-build.md` (design `docs/superpowers/specs/2026-12-19-lftp-cmake-build-design.md`). Plan approved 2026-12-19, subagent-driven; not started.
- **Queued After Milestone 2b:** Milestone 3 plan authoring (`FilesystemService`: `cls`, `find`, `du`, `glob`, bounded `cat`, mutations).
- **Fix before Milestone 5 (Important, predates Milestone 2):** `xfer:destination-directory` is validated as a relative path but stored raw, so `file:/etc`, `ftp://host/x` and `bm:loop` are accepted and a later CLI `get` in the same process treats them as URLs. Require an absolute path or store the canonical one (`ApiPolicy::CheckSettingWrite`).
- **Carry Forward (next code change):** `lftp_api_ctx_destroy` must drain with `while(SMTask::CollectGarbage() > 0) {}`: one pass leaves two buffers of a connected FTP session (possibly with `PASS` bytes) until the next step. Test with a connected mock session.
- **Carry Forward (Milestone 3):** Define how long a borrowed `FileAccess` stays valid; re-validate `file:` paths on every operation (symlink swaps); `LsCache::IsDirectory` pools a clone holding credentials on each call; add an http mock, an sftp/fish open test and a foreign-entry `-user` test.
- **Carry Forward (later):** `torrent:retracker` reaches `ParsedURL` unvalidated (before Milestone 6). Rule on saved passwords reaching a client-chosen proxy through Tier 1 proxy settings (before Milestone 7). `sftp:auto-confirm`/`fish:auto-confirm` should be Tier 2. Spec 5.1 `lftp_api_poll_fds()` is in no plan.
- **Deferred Minor:** `lftp_api_bookmark_set` returns OK when the file could not be written, and lock contention blocks up to 5 s. Core `SFtp.cc`/`Fish.cc` still pass a host starting with `-` to `ssh` (the API refuses such hosts). Not masked: percent-encoded nested URLs (`next=ftp%3A%2F%2Fu%3Apw%40h`) and a lower-case percent-encoded echo of the session password. Milestone 1 C functions do not zero outputs on a NULL ctx.
- **Latest Verification:** `27cfe054`: all gates pass (c99, static, modules, noapi, ASan+UBSan, clang-tidy); 0 failures, 0 leaks.

---

## Completed Milestones

- **Milestone 2** (`docs/superpowers/plans/2026-12-18-lftp-api-milestone-2-sessions-bookmarks.md`): Tasks 1–4 complete (`27cfe054`).
- **Milestone 1** (`docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`): Tasks 1–5 complete (`f3eb6a46`).

---

## 8-Milestone Roadmap Summary

| Milestone | Scope | Status |
| :--- | :--- | :--- |
| **Milestone 1** | Cross-Agent Repo Tooling, GitHub Actions CI, `--with-api` Skeleton, `ApiPolicy`, `SettingsService` (`ResMgr`), System Diagnostics & C ABI | **Complete** (5/5 tasks) |
| **Milestone 2** | Sessions, Slots, Connection Cache (`SessionSlotService`) & Bookmarks/Aliases/Cache (`BookmarkAliasCacheService`) | **Complete** (4/4 tasks) |
| **Milestone 2b** | CMake build alongside Autotools: presets, `find_package(lftp)`, drift gates | Planned (0/5 tasks) |
| **Milestone 3** | Structured Filesystem & Directory Listings (`FilesystemService`: `cls`, `find`, `du`, `glob`, bounded `cat`, mutations) | Planned |
| **Milestone 4** | Jobs, Typed `QueueAction` Engine (`QueueFeeder`), Scheduling & `ApiEventBus` | Planned |
| **Milestone 5** | Transfers & Recursive Mirror Sync (`TransferSyncService`: `get`, `put`, `mget`, `mput`, `pget`, `MirrorJob`) | Planned |
| **Milestone 6** | BitTorrent & DHT Parity (`TorrentService`) | Planned |
| **Milestone 7** | Hardened HTTP/1.1 + JSON + SSE Daemon Transport (`cmd-api` / `--api`, `llhttp`, `yyjson`, OpenAPI 3.1 + Postman CI) | Planned |
| **Milestone 8** | Opt-In Privileged Host Tier (`--api-allow-host-exec`), `libFuzzer` Harnesses & Final Documentation/Audit | Planned |
