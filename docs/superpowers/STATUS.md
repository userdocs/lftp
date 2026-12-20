# Cross-Agent Handoff & Milestone Status Ledger

- **Active Branch:** `feat/native-api`
- **Design Specification:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`
- **Active Milestone:** Milestone 2 — Sessions, Slots, Connection Cache & Bookmarks/Aliases/Cache
- **Active Plan:** `docs/superpowers/plans/2026-12-18-lftp-api-milestone-2-sessions-bookmarks.md`
- **Execution Mode:** Subagent-driven (`superpowers:subagent-driven-development`)
- **Build Image:** `lftp-api-builder:ubuntu-26.04` (`tools/dev/Dockerfile`)

---

## Current State

- **Last Completed Task:** Milestone 2, Task 3 — `SessionSlotService` (`59cf375c`, `83fdafa1`, `f12e9854`, review fixes `6b69a400`). Includes two core changes: `FileAccess::fragile` is now initialised, and `ConnectionSlot` gained `Replace`/`Delete`, which do not pool the old session.
- **Next Task Up:** Milestone 2, Task 4 — `ApiContext` Integration, Public C99 ABI Expansion & 5-Way Verification Matrix
- **Queued After Milestone 2:** Milestone 2b, CMake build alongside Autotools — plan `docs/superpowers/plans/2026-12-19-lftp-cmake-build.md` (design `docs/superpowers/specs/2026-12-19-lftp-cmake-build-design.md`). Plan approved 2026-12-19, subagent-driven; not started.
- **Carry Forward (Task 4), fix first in `SessionSlotService.cc`:** (1) `redact_error_text` masks the session password before the URL scan, so a password such as `http` or `ftp` can expose another URL's password in `last_error`: skip matches inside a `scheme://` token and mask the encoded form first. (2) `store_slot` must also compare `GetVisualProto()` before choosing `SetCwd`. (3) Call `ensure_cwd_url` again after `wanted.Change()` (`cd /~user` on http). (4) The I2 test should check fragment `c:d e` and an encoded password.
- **Carry Forward (Task 4), design:** Verification has no deadline (a silent host stays `VERIFYING` until lftp's retries run out; `CloseSession` cancels). `Step()` must call `TickVerifications()` and `SMTask::CollectGarbage()`. Keep `BorrowSessionFileAccess` out of the C ABI. Editing a slot from the CLI unbinds its API session; document it.
- **Carry Forward (Milestone 3):** Define how long a borrowed `FileAccess` stays valid; re-validate `file:` paths on every operation (symlink swaps); `LsCache::IsDirectory` pools a clone holding credentials on each call.
- **Deferred Minor:** No http verification mock and no positive sftp/fish open test. Core `SFtp.cc`/`Fish.cc` still pass a host starting with `-` to `ssh` (the API refuses such hosts). Percent-encoded nested URLs (`next=ftp%3A%2F%2Fu%3Apw%40h`) are not masked.
- **Latest Verification:** `6b69a400`: all gates pass (static, modules, noapi, ASan+UBSan, clang-tidy, C99 header); 0 failures, 0 leaks. Final scoped re-review passed.

---

## Milestone 2 Task Progress

- [x] **Task 1:** `ApiPolicy` Protocol Allowlist, Embedded-URL Redaction & Core `lftp` Structured Inspection Helpers
- [x] **Task 2:** `BookmarkAliasCacheService` — Bookmarks, Aliases & Directory Listing Cache
- [x] **Task 3:** `SessionSlotService` — Sessions, Working Directories, Named Slots & Connection Cache (`scache`)
- [ ] **Task 4:** `ApiContext` Integration, Public C99 ABI Expansion (`include/lftp/api.h`) & 5-Way Verification Matrix

---

## Completed Milestones

- **Milestone 1** (`docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`): Tasks 1–5 complete (`f3eb6a46`).

---

## 8-Milestone Roadmap Summary

| Milestone | Scope | Status |
| :--- | :--- | :--- |
| **Milestone 1** | Cross-Agent Repo Tooling, GitHub Actions CI, `--with-api` Skeleton, `ApiPolicy`, `SettingsService` (`ResMgr`), System Diagnostics & C ABI | **Complete** (5/5 tasks) |
| **Milestone 2** | Sessions, Slots, Connection Cache (`SessionSlotService`) & Bookmarks/Aliases/Cache (`BookmarkAliasCacheService`) | **In Progress** (3/4 tasks) |
| **Milestone 2b** | CMake build alongside Autotools: presets, `find_package(lftp)`, drift gates | Planned (0/5 tasks) |
| **Milestone 3** | Structured Filesystem & Directory Listings (`FilesystemService`: `cls`, `find`, `du`, `glob`, bounded `cat`, mutations) | Planned |
| **Milestone 4** | Jobs, Typed `QueueAction` Engine (`QueueFeeder`), Scheduling & `ApiEventBus` | Planned |
| **Milestone 5** | Transfers & Recursive Mirror Sync (`TransferSyncService`: `get`, `put`, `mget`, `mput`, `pget`, `MirrorJob`) | Planned |
| **Milestone 6** | BitTorrent & DHT Parity (`TorrentService`) | Planned |
| **Milestone 7** | Hardened HTTP/1.1 + JSON + SSE Daemon Transport (`cmd-api` / `--api`, `llhttp`, `yyjson`, OpenAPI 3.1 + Postman CI) | Planned |
| **Milestone 8** | Opt-In Privileged Host Tier (`--api-allow-host-exec`), `libFuzzer` Harnesses & Final Documentation/Audit | Planned |
