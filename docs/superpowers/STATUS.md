# Cross-Agent Handoff & Milestone Status Ledger

- **Active Branch:** `feat/native-api`
- **Design Specification:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`
- **Active Milestone:** Milestone 1 — Cross-Agent Tooling, CI, `ApiPolicy` & Settings API
- **Active Plan:** `docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`
- **Execution Mode:** Subagent-driven (`superpowers:subagent-driven-development`)
- **Build Image:** `lftp-api-builder:ubuntu-24.04` (`tools/dev/Dockerfile`)

---

## Current State

- **Last Completed Task:** Task 1 — Cross-Agent (Gemini & Claude) Repo Tooling, Dev Image & Handoff Ledger
- **Next Task Up:** Task 2 — Deterministic Offline Test Gating & Self-Contained GitHub Actions CI (`docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`)
- **Latest Verification:** `lftp-api-builder:ubuntu-24.04` built cleanly (including `bison` for `parse-datetime.y`); baseline `./bootstrap --copy --no-git --gnulib-srcdir=/usr/share/gnulib --skip-po && ./configure -q && make -j$(nproc)` succeeded; offline tests `make -C tests check TESTS='ftp-mlsd module1 lftp-queue-kill'` inside `C:/git/userdocs/lftp:/work` passed (`PASS: ftp-mlsd`, `SKIP: module1`, `PASS: lftp-queue-kill`; `TOTAL: 3, PASS: 2, SKIP: 1, FAIL: 0`), `LF` line endings verified (`CRLF=0` across all Task 1 files), and `.gitignore` verified clean.

---

## Milestone 1 Task Progress

- [x] **Task 1:** Cross-Agent (Gemini & Claude) Repo Tooling, Dev Image & Handoff Ledger
- [ ] **Task 2:** Deterministic Offline Test Gating & Self-Contained GitHub Actions CI
- [ ] **Task 3:** `--with-api` Build Plumbing, Error Taxonomy & `ApiPolicy` Security Engine
- [ ] **Task 4:** `SettingsService` over `ResMgr` (Schema, Closures, Anti-`GetPass`, Canonical Policy Guard & Batch Rollback)
- [ ] **Task 5:** `ApiContext`, System Diagnostics (`ver`, `capabilities`, `tasks`, `debug`), `SMTask` Stepping & Public C ABI

---

## 8-Milestone Roadmap Summary

| Milestone | Scope | Status |
| :--- | :--- | :--- |
| **Milestone 1** | Cross-Agent Repo Tooling, GitHub Actions CI, `--with-api` Skeleton, `ApiPolicy`, `SettingsService` (`ResMgr`), System Diagnostics & C ABI | **In Progress** (Task 1/5 complete) |
| **Milestone 2** | Sessions, Slots, Connection Cache (`SessionSlotService`) & Bookmarks/Aliases/Cache (`BookmarkAliasCacheService`) | Planned |
| **Milestone 3** | Structured Filesystem & Directory Listings (`FilesystemService`: `cls`, `find`, `du`, `glob`, bounded `cat`, mutations) | Planned |
| **Milestone 4** | Jobs, Typed `QueueAction` Engine (`QueueFeeder`), Scheduling & `ApiEventBus` | Planned |
| **Milestone 5** | Transfers & Recursive Mirror Sync (`TransferSyncService`: `get`, `put`, `mget`, `mput`, `pget`, `MirrorJob`) | Planned |
| **Milestone 6** | BitTorrent & DHT Parity (`TorrentService`) | Planned |
| **Milestone 7** | Hardened HTTP/1.1 + JSON + SSE Daemon Transport (`cmd-api` / `--api`, `llhttp`, `yyjson`, OpenAPI 3.1 + Postman CI) | Planned |
| **Milestone 8** | Opt-In Privileged Host Tier (`--api-allow-host-exec`), `libFuzzer` Harnesses & Final Documentation/Audit | Planned |
