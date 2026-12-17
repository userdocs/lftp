# Cross-Agent Handoff & Milestone Status Ledger

- **Active Branch:** `feat/native-api`
- **Design Specification:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`
- **Active Milestone:** Milestone 1 — Cross-Agent Tooling, CI, `ApiPolicy` & Settings API
- **Active Plan:** `docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`
- **Execution Mode:** Subagent-driven (`superpowers:subagent-driven-development`)
- **Build Image:** `lftp-api-builder:ubuntu-24.04` (`tools/dev/Dockerfile`)

---

## Current State

- **Last Completed Task:** Task 2 — Deterministic Offline Test Gating & Self-Contained GitHub Actions CI
- **Next Task Up:** Task 3 — `--with-api` Build Plumbing, Error Taxonomy & `ApiPolicy` Security Engine (`docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`)
- **Latest Verification:** Offline `make -j$(nproc) && make check` inside `lftp-api-builder:ubuntu-24.04` with `--network=none` and `LFTP_RUN_LIVE_NET_TESTS` unset passed (`TOTAL: 7, PASS: 2, SKIP: 5, FAIL: 0` — `PASS: ftp-mlsd`, `PASS: lftp-queue-kill`, `SKIP: ftp-list`, `SKIP: ftp-cls-l`, `SKIP: http-get`, `SKIP: lftp-https-get`, `SKIP: module1`); opt-in direction verified with `LFTP_RUN_LIVE_NET_TESTS=1` bypassing exit `77`; `.github/workflows/ci.yml` validated with Python `yaml.safe_load` and `zizmor` (`EXIT=0`, 0 findings); `LF` line endings verified (`CRLF=0` across all Task 2 files).

---

## Milestone 1 Task Progress

- [x] **Task 1:** Cross-Agent (Gemini & Claude) Repo Tooling, Dev Image & Handoff Ledger
- [x] **Task 2:** Deterministic Offline Test Gating & Self-Contained GitHub Actions CI
- [ ] **Task 3:** `--with-api` Build Plumbing, Error Taxonomy & `ApiPolicy` Security Engine
- [ ] **Task 4:** `SettingsService` over `ResMgr` (Schema, Closures, Anti-`GetPass`, Canonical Policy Guard & Batch Rollback)
- [ ] **Task 5:** `ApiContext`, System Diagnostics (`ver`, `capabilities`, `tasks`, `debug`), `SMTask` Stepping & Public C ABI

---

## 8-Milestone Roadmap Summary

| Milestone | Scope | Status |
| :--- | :--- | :--- |
| **Milestone 1** | Cross-Agent Repo Tooling, GitHub Actions CI, `--with-api` Skeleton, `ApiPolicy`, `SettingsService` (`ResMgr`), System Diagnostics & C ABI | **In Progress** (Task 2/5 complete) |
| **Milestone 2** | Sessions, Slots, Connection Cache (`SessionSlotService`) & Bookmarks/Aliases/Cache (`BookmarkAliasCacheService`) | Planned |
| **Milestone 3** | Structured Filesystem & Directory Listings (`FilesystemService`: `cls`, `find`, `du`, `glob`, bounded `cat`, mutations) | Planned |
| **Milestone 4** | Jobs, Typed `QueueAction` Engine (`QueueFeeder`), Scheduling & `ApiEventBus` | Planned |
| **Milestone 5** | Transfers & Recursive Mirror Sync (`TransferSyncService`: `get`, `put`, `mget`, `mput`, `pget`, `MirrorJob`) | Planned |
| **Milestone 6** | BitTorrent & DHT Parity (`TorrentService`) | Planned |
| **Milestone 7** | Hardened HTTP/1.1 + JSON + SSE Daemon Transport (`cmd-api` / `--api`, `llhttp`, `yyjson`, OpenAPI 3.1 + Postman CI) | Planned |
| **Milestone 8** | Opt-In Privileged Host Tier (`--api-allow-host-exec`), `libFuzzer` Harnesses & Final Documentation/Audit | Planned |
