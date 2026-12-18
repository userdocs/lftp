# Cross-Agent Handoff & Milestone Status Ledger

- **Active Branch:** `feat/native-api`
- **Design Specification:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md`
- **Active Milestone:** Milestone 1 — Cross-Agent Tooling, CI, `ApiPolicy` & Settings API
- **Active Plan:** `docs/superpowers/plans/2026-12-17-lftp-api-milestone-1-foundation-settings.md`
- **Execution Mode:** Subagent-driven (`superpowers:subagent-driven-development`)
- **Build Image:** `lftp-api-builder:ubuntu-24.04` (`tools/dev/Dockerfile`)

---

## Current State

- **Last Completed Task:** Task 5 — `ApiContext`, System Diagnostics (`ver`, `capabilities`, `tasks`, `debug`), `SMTask` Stepping & Public C ABI (`include/lftp/api.h`, `src/api/ApiContext.{h,cc}`, `tests/api-c-abi.cc`)
- **Next Task Up:** Milestone 2 Plan Authoring — Sessions, Slots, Connection Cache & Bookmarks/Aliases/Cache
- **Latest Verification:** Inside rebuilt `lftp-api-builder:ubuntu-24.04` (with `libclang-rt-18-dev`, `--network=none`): (0) pure C99 header check (`gcc`/`clang` `-std=c99 -Wall -Wextra -pedantic -Werror -fsyntax-only -Iinclude -x c include/lftp/api.h`): 0 warnings/errors; (1) static `--with-api` (`gcc`/`g++` and `clang`/`clang++`): `make -j$(nproc) && make check` passed (`TOTAL: 10, PASS: 5, SKIP: 5, FAIL: 0` — `PASS: ftp-mlsd`, `PASS: api-policy`, `PASS: api-settings`, `PASS: api-c-abi`, `PASS: lftp-queue-kill`); (2) `--with-modules --with-api` (`gcc`/`g++`): `make -j$(nproc) && make check` passed (`TOTAL: 10, PASS: 6, SKIP: 4, FAIL: 0`, including `PASS: api-policy`, `PASS: api-settings`, `PASS: api-c-abi`, `PASS: module1`); (3) `--without-api` (`gcc`/`g++`): `make -j$(nproc) && make check` passed (`TOTAL: 7, PASS: 2, SKIP: 5, FAIL: 0`); (4) Clang ASan + UBSan (`CC=clang CXX=clang++ -fsanitize=address,undefined`, `ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1`, `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`): full `make check` passed (`TOTAL: 10, PASS: 5, SKIP: 5, FAIL: 0` — 0 leaks, 0 UB errors across `ftp-mlsd`, `api-policy`, `api-settings`, `api-c-abi`, `lftp-queue-kill`); (5) `clang-tidy` (`bugprone-*,clang-analyzer-*,cert-*,security-*,-bugprone-easily-swappable-parameters`, `--warnings-as-errors="*"`): 0 warnings/errors across all 7 files (`src/api/*.cc` and `tests/api-*.cc`); `LF` line endings verified (`CRLF=0` across all touched files).

---

## Milestone 1 Task Progress

- [x] **Task 1:** Cross-Agent (Gemini & Claude) Repo Tooling, Dev Image & Handoff Ledger
- [x] **Task 2:** Deterministic Offline Test Gating & Self-Contained GitHub Actions CI
- [x] **Task 3:** `--with-api` Build Plumbing, Error Taxonomy & `ApiPolicy` Security Engine
- [x] **Task 4:** `SettingsService` over `ResMgr` (Schema, Closures, Anti-`GetPass`, Canonical Policy Guard & Batch Rollback)
- [x] **Task 5:** `ApiContext`, System Diagnostics (`ver`, `capabilities`, `tasks`, `debug`), `SMTask` Stepping & Public C ABI

---

## 8-Milestone Roadmap Summary

| Milestone | Scope | Status |
| :--- | :--- | :--- |
| **Milestone 1** | Cross-Agent Repo Tooling, GitHub Actions CI, `--with-api` Skeleton, `ApiPolicy`, `SettingsService` (`ResMgr`), System Diagnostics & C ABI | **Complete** (5/5 tasks) |
| **Milestone 2** | Sessions, Slots, Connection Cache (`SessionSlotService`) & Bookmarks/Aliases/Cache (`BookmarkAliasCacheService`) | Planned |
| **Milestone 3** | Structured Filesystem & Directory Listings (`FilesystemService`: `cls`, `find`, `du`, `glob`, bounded `cat`, mutations) | Planned |
| **Milestone 4** | Jobs, Typed `QueueAction` Engine (`QueueFeeder`), Scheduling & `ApiEventBus` | Planned |
| **Milestone 5** | Transfers & Recursive Mirror Sync (`TransferSyncService`: `get`, `put`, `mget`, `mput`, `pget`, `MirrorJob`) | Planned |
| **Milestone 6** | BitTorrent & DHT Parity (`TorrentService`) | Planned |
| **Milestone 7** | Hardened HTTP/1.1 + JSON + SSE Daemon Transport (`cmd-api` / `--api`, `llhttp`, `yyjson`, OpenAPI 3.1 + Postman CI) | Planned |
| **Milestone 8** | Opt-In Privileged Host Tier (`--api-allow-host-exec`), `libFuzzer` Harnesses & Final Documentation/Audit | Planned |
