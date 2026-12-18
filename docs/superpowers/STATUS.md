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
- **Latest Verification:** Inside `lftp-api-builder:ubuntu-24.04` (`--network=none`) on commit `f3eb6a46`: (0) pure C99 header check (`gcc`/`clang` `-std=c99 -Wall -Wextra -pedantic -Werror -fsyntax-only -Iinclude -x c include/lftp/api.h`): 0 warnings/errors; (1) static `--with-api` (`gcc`/`g++` and `clang`/`clang++`): `make -j$(nproc) && make check` passed (`TOTAL: 10, PASS: 5, SKIP: 5, FAIL: 0` — `PASS: ftp-mlsd`, `PASS: api-policy`, `PASS: api-settings`, `PASS: api-c-abi`, `PASS: lftp-queue-kill`); (2) `--with-modules --with-api` (`gcc`/`g++`): `make -j$(nproc) && make check` passed (`TOTAL: 10, PASS: 6, SKIP: 4, FAIL: 0`, including `PASS: api-policy`, `PASS: api-settings`, `PASS: api-c-abi`, `PASS: module1`); (3) `--without-api` (`gcc`/`g++`): `make -j$(nproc) && make check` passed (`TOTAL: 7, PASS: 2, SKIP: 5, FAIL: 0`); (4) Clang ASan + UBSan (`CC=clang CXX=clang++ -fsanitize=address,undefined`, `ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1`, `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`): full `make check` passed (`TOTAL: 10, PASS: 5, SKIP: 5, FAIL: 0` — 0 leaks, 0 UB errors); (5) `clang-tidy` (`bugprone-*,clang-analyzer-*,cert-*,security-*,-bugprone-easily-swappable-parameters`, `--warnings-as-errors="*"`): 0 warnings/errors across all 7 files (`src/api/*.cc` and `tests/api-*.cc`); `LF` line endings verified (`CRLF=0`).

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
