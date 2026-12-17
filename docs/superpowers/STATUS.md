# Cross-Agent Handoff & Milestone Status Ledger

- **Active Branch:** `feat/native-api`
- **Design Specification:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`
- **Active Milestone:** Milestone 1 — Cross-Agent Tooling, CI, `ApiPolicy` & Settings API
- **Active Plan:** `docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`
- **Execution Mode:** Subagent-driven (`superpowers:subagent-driven-development`)
- **Build Image:** `lftp-api-builder:ubuntu-24.04` (`tools/dev/Dockerfile`)

---

## Current State

- **Last Completed Task:** Task 4 — `SettingsService` over `ResMgr` (Schema, Closures, Anti-`GetPass`, Canonical Policy Guard & Batch Rollback)
- **Next Task Up:** Task 5 — `ApiContext`, System Diagnostics (`ver`, `capabilities`, `tasks`, `debug`), `SMTask` Stepping & Public C ABI (`docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`)
- **Latest Verification:** Inside `lftp-api-builder:ubuntu-24.04` (`--network=none`): (1) static `--with-api` (`gcc`/`g++`): `make -j$(nproc) && make check` passed (`TOTAL: 9, PASS: 4, SKIP: 5, FAIL: 0` — `PASS: ftp-mlsd`, `PASS: api-policy`, `PASS: api-settings`, `PASS: lftp-queue-kill`); (2) `--with-modules --with-api`: `make -j$(nproc) && make check` passed (`TOTAL: 9, PASS: 5, SKIP: 4, FAIL: 0`, including `PASS: api-policy`, `PASS: api-settings`, `PASS: module1`); (3) `--without-api`: `make -j$(nproc) && make check` passed (`TOTAL: 7, PASS: 2, SKIP: 5, FAIL: 0`); (4) Clang + `clang-tidy` (`bugprone-*,clang-analyzer-*,cert-*,security-*,-bugprone-easily-swappable-parameters` with `--warnings-as-errors="*"`): 0 errors across `src/api/*.cc` and `tests/api-*.cc`, plus Clang `--with-api` `make check` passed (`TOTAL: 9, PASS: 4, SKIP: 5, FAIL: 0`); (5) GCC ASan + UBSan (`detect_leaks=1:strict_string_checks=1`, `halt_on_error=1`): `TOTAL: 3, PASS: 3, FAIL: 0` (`PASS: api-policy`, `PASS: api-settings`, `PASS: lftp-queue-kill`; note: Clang ASan runtime `libclang-rt-18-dev` is absent in container `--no-install-recommends`, and upstream `tests/ftp-mlsd.cc` has a pre-existing LeakSanitizer leak); `LF` line endings verified (`CRLF=0` across all Task 4 files).

---

## Milestone 1 Task Progress

- [x] **Task 1:** Cross-Agent (Gemini & Claude) Repo Tooling, Dev Image & Handoff Ledger
- [x] **Task 2:** Deterministic Offline Test Gating & Self-Contained GitHub Actions CI
- [x] **Task 3:** `--with-api` Build Plumbing, Error Taxonomy & `ApiPolicy` Security Engine
- [x] **Task 4:** `SettingsService` over `ResMgr` (Schema, Closures, Anti-`GetPass`, Canonical Policy Guard & Batch Rollback)
- [ ] **Task 5:** `ApiContext`, System Diagnostics (`ver`, `capabilities`, `tasks`, `debug`), `SMTask` Stepping & Public C ABI

---

## 8-Milestone Roadmap Summary

| Milestone | Scope | Status |
| :--- | :--- | :--- |
| **Milestone 1** | Cross-Agent Repo Tooling, GitHub Actions CI, `--with-api` Skeleton, `ApiPolicy`, `SettingsService` (`ResMgr`), System Diagnostics & C ABI | **In Progress** (Task 4/5 complete) |
| **Milestone 2** | Sessions, Slots, Connection Cache (`SessionSlotService`) & Bookmarks/Aliases/Cache (`BookmarkAliasCacheService`) | Planned |
| **Milestone 3** | Structured Filesystem & Directory Listings (`FilesystemService`: `cls`, `find`, `du`, `glob`, bounded `cat`, mutations) | Planned |
| **Milestone 4** | Jobs, Typed `QueueAction` Engine (`QueueFeeder`), Scheduling & `ApiEventBus` | Planned |
| **Milestone 5** | Transfers & Recursive Mirror Sync (`TransferSyncService`: `get`, `put`, `mget`, `mput`, `pget`, `MirrorJob`) | Planned |
| **Milestone 6** | BitTorrent & DHT Parity (`TorrentService`) | Planned |
| **Milestone 7** | Hardened HTTP/1.1 + JSON + SSE Daemon Transport (`cmd-api` / `--api`, `llhttp`, `yyjson`, OpenAPI 3.1 + Postman CI) | Planned |
| **Milestone 8** | Opt-In Privileged Host Tier (`--api-allow-host-exec`), `libFuzzer` Harnesses & Final Documentation/Audit | Planned |
