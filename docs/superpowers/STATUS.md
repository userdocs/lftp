# Cross-Agent Handoff & Milestone Status Ledger

- **Active Branch:** `feat/native-api`
- **Design Specification:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`
- **Active Milestone:** Milestone 2 — Sessions, Slots, Connection Cache & Bookmarks/Aliases/Cache
- **Active Plan:** `docs/superpowers/plans/2026-12-18-lftp-api-milestone-2-sessions-bookmarks.md`
- **Execution Mode:** Subagent-driven (`superpowers:subagent-driven-development`)
- **Build Image:** `lftp-api-builder:ubuntu-24.04` (`tools/dev/Dockerfile`)

---

## Current State

- **Last Completed Task:** Milestone 2 Plan Authoring (`docs/superpowers/plans/2026-12-18-lftp-api-milestone-2-sessions-bookmarks.md`); prior code commit `f3eb6a46` completed Milestone 1 Task 5 (`ApiContext`, System Diagnostics, `SMTask` Stepping & Public C ABI)
- **Next Task Up:** Milestone 2, Task 1 — `ApiPolicy` Protocol Allowlist, Embedded-URL Redaction & Core `lftp` Structured Inspection Helpers (awaiting human partner plan review)
- **Latest Verification:** `f3eb6a46`: all gates pass (static, modules, noapi, ASan+UBSan, clang-tidy, C99 header); 0 failures, 0 leaks.

---

## Milestone 2 Task Progress

- [ ] **Task 1:** `ApiPolicy` Protocol Allowlist, Embedded-URL Redaction & Core `lftp` Structured Inspection Helpers
- [ ] **Task 2:** `BookmarkAliasCacheService` — Bookmarks, Aliases & Directory Listing Cache
- [ ] **Task 3:** `SessionSlotService` — Sessions, Working Directories, Named Slots & Connection Cache (`scache`)
- [ ] **Task 4:** `ApiContext` Integration, Public C99 ABI Expansion (`include/lftp/api.h`) & 5-Way Verification Matrix

---

## Completed Milestones

- **Milestone 1** (`docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`): Tasks 1–5 complete (`f3eb6a46`).

---

## 8-Milestone Roadmap Summary

| Milestone | Scope | Status |
| :--- | :--- | :--- |
| **Milestone 1** | Cross-Agent Repo Tooling, GitHub Actions CI, `--with-api` Skeleton, `ApiPolicy`, `SettingsService` (`ResMgr`), System Diagnostics & C ABI | **Complete** (5/5 tasks) |
| **Milestone 2** | Sessions, Slots, Connection Cache (`SessionSlotService`) & Bookmarks/Aliases/Cache (`BookmarkAliasCacheService`) | **In Progress — Plan Ready** (0/4 tasks) |
| **Milestone 3** | Structured Filesystem & Directory Listings (`FilesystemService`: `cls`, `find`, `du`, `glob`, bounded `cat`, mutations) | Planned |
| **Milestone 4** | Jobs, Typed `QueueAction` Engine (`QueueFeeder`), Scheduling & `ApiEventBus` | Planned |
| **Milestone 5** | Transfers & Recursive Mirror Sync (`TransferSyncService`: `get`, `put`, `mget`, `mput`, `pget`, `MirrorJob`) | Planned |
| **Milestone 6** | BitTorrent & DHT Parity (`TorrentService`) | Planned |
| **Milestone 7** | Hardened HTTP/1.1 + JSON + SSE Daemon Transport (`cmd-api` / `--api`, `llhttp`, `yyjson`, OpenAPI 3.1 + Postman CI) | Planned |
| **Milestone 8** | Opt-In Privileged Host Tier (`--api-allow-host-exec`), `libFuzzer` Harnesses & Final Documentation/Audit | Planned |
