# Native `lftp` Programmatic & Daemon API — Architectural Design Specification

- **Date:** 2026-12-17
- **Repository:** `userdocs/lftp`
- **Status:** Ready for User Review (Builder Check Completed)
- **License:** GPLv3+ (matching `lftp`; bundled third-party C parsers must be GPLv3-compatible, e.g., MIT)

---

## 1. Intent and Why

`lftp` is one of the most capable file-transfer engines available (FTP/FTPS, HTTP/HTTPS, HFTP, SFTP, FISH, local `file:`, segmented `pget`, recursive `mirror`, BitTorrent + DHT, persistent queues, bookmarks, slots, and granular per-host settings). Today, however, `lftp` has **no built-in programmatic or network API**: external tools, automation pipelines, and UIs must spawn `lftp` subprocesses, stitch together shell-escaped CLI strings, and scrape unstructured human terminal output (`stdout`/`stderr`).

Those CLI wrappers are fragile, lose live structured telemetry, struggle with persistent sessions and queues, and easily introduce command-injection vulnerabilities.

This project builds a **first-class, high-integrity API natively inside `lftp`**—exposing **full feature parity with all `lftp` capabilities** through:
1. An in-process typed C/C++ Core API (`liblftp-api`) built directly on `lftp`'s internal state machines (`SMTask`, `Job`, `FileAccess`, `FileSet`, `ResMgr`, `QueueFeeder`, `Torrent`), and
2. An **off-by-default**, hardened HTTP/1.1 REST + JSON + Server-Sent Events (SSE) daemon transport running natively on `lftp`'s single-threaded `SMTask` event loop (enabling automation, CLI clients, Postman testing, and future web interfaces without making a web UI itself the primary focus).

**Security and implementation integrity are the #1 priority.** Work must proceed as a sequence of **small, tightly scoped, thoroughly tested, CI-backed modular changes**, never as a monolithic rewrite.

---

## 2. Goals, Non-Goals, and Anti-Goals

### Goals (Decided with Human Partner)
1. **Security & Integrity First:**
   - Zero raw command-string evaluation (`CmdExec::FeedCmd` / `parsecmd` must never process untrusted API strings).
   - Startup-locked capability policy (`ApiPolicy`) isolating host-execution capabilities (`!shell`, `edit`, `source`, `module`, `dlopen` paths, process-spawning settings, arbitrary local filesystem escapes) behind explicit privileged tiers that are **disabled by default** and **cannot be unlocked over the API**.
   - Strict transport defaults: API listener disabled by default; when enabled, defaults to a local `0600` Unix domain socket (`AF_UNIX`); TCP/remote/web access requires explicit configuration, TLS (via `lftp`'s `lftp_ssl` `SERVER` mode unless explicitly overridden on loopback `127.0.0.1`), constant-time Bearer token authentication, and strict `Origin`/CORS enforcement.
2. **Full `lftp` Feature Parity:**
   - Structured API coverage for every `lftp` subsystem:
     - **Settings (`ResMgr`):** list, inspect schema/defaults/validators, query effective values with domain/host closures, set, unset/reset.
     - **Sessions, Slots & Connection Cache (`FileAccess`, `SessionPool`, `ConnectionSlot`):** open, authenticate, clone/assign named slots, inspect cached sessions (`scache`), change/query remote & local working directories (`cd`, `pwd`, `lcd`, `lpwd`), close idle/active sessions.
     - **Structured Filesystem & Listings (`GetFileInfo`, `FileSet`, `FindJob`, `FindJobDu`, `FileGlob`, `CatJob`, `ChmodJob`, `mkdirJob`, `rmJob`, `mvJob`, `mmvJob`, `CopyJob`):** structured `cls`/`ls` directory listings (`FileInfo` metadata without text scraping), `find`, `du`, `glob`, streaming/bounded `cat`, `mkdir`, `rm`/`mrm`, `mv`/`mmv`, `ln`/`symlink`, `chmod`.
     - **Transfers & Recursive Sync (`CopyJob`, `GetJob`, `mgetJob`, `pgetJob`, `MirrorJob`):** single `get`/`put`, wildcard/batch `mget`/`mput`, segmented multi-connection `pget` (including `--priority-ends` and status chunk maps), FXP, and full `MirrorJob` sync (download/reverse upload, flags, exclude/include `PatternSet`, size/date filters, dry-run diff report, live statistics).
     - **BitTorrent & DHT (`Torrent`, `TorrentBuild`, `DHT`):** start torrent via `.torrent` file, info-hash, or `magnet:` URI; inspect peers, trackers, piece bitfields, ratios, DHT state; create torrents (`TorrentBuild`); control seeding/stop policies.
     - **Jobs, Queues & Scheduling (`Job`, `QueueFeeder`, `SleepJob`):** structured `jobs` tree inspection (state, bytes, transfer rate, ETA, errors), `kill`/cancel, `suspend`/`resume`, `wait`, typed daemon-lifetime in-memory `queue` management matching `QueueFeeder` (enqueue, list, move/reorder, delete, start/freeze across API calls while the `lftp` process is running, with zero on-disk credential persistence), and scheduled/recurring execution (`at`, `repeat`, `sleep`).
     - **Bookmarks, Aliases, Cache & Diagnostics (`Bookmark`, `Alias`, `LsCache`, `Log`, `ProtoLog`):** `bookmark` CRUD, `alias` CRUD, `cache` status/flush/config, version/build capabilities (`ver`), active `tasks` diagnostics, and bounded ring-buffer/SSE protocol & transfer log access (`debug`).
     - **Privileged Host Tier (Opt-in Startup Policy Only):** `!shell` (`SysCmdJob`), `edit`, `source`, `module` load, and privileged settings—available for 100% parity when explicitly unlocked in trusted local configuration, completely sealed off otherwise.
3. **Dual-Layer Architecture:**
   - **`liblftp-api`:** Clean C/C++ programmatic API usable directly by C++ unit tests and native embedders with zero sockets.
   - **HTTP/1.1 REST + JSON + SSE Transport (`cmd-api` / `--api`):** Thin transport adapter over `liblftp-api`, documented by an OpenAPI 3.1 contract and verified with Postman collections + C++ integration tests.
4. **Small, Modular, CI-Backed Delivery:**
   - Modern GitHub Actions CI (GCC & Clang, static & `--with-modules` builds, AddressSanitizer + UndefinedBehaviorSanitizer, SonarQube quality/security analysis, and Postman contract/API tests once HTTP lands).
   - Every milestone ships as a small, self-contained, reviewable unit that leaves existing CLI behavior 100% intact.

### Non-Goals
- Building a full graphical SPA/frontend web application inside this repository (we provide the clean REST + SSE + CORS/auth web-ready API contract so any web UI can consume it safely).
- Rewriting or breaking `lftp`'s existing interactive Readline CLI, scripting behavior, or `SMTask` cooperative scheduler.
- Supporting Windows native Winsock builds without POSIX/WSL/Cygwin (`lftp` targets POSIX/ELF/BSD/macOS environments; local builds and verification run via WSL Ubuntu / Linux CI).

### Anti-Goals (Failure Even If It "Works")
- Passing API user input into `CmdExec::FeedCmd()`, `parsecmd`, or `/bin/sh` (`system()`/`popen()`).
- Spawning background threads that touch `SMTask`, `Job`, `ResMgr`, `FileAccess`, or `xmalloc` objects concurrently.
- Introducing C++ exceptions or RTTI dependencies that break `lftp`'s `-fno-exceptions -fno-rtti` compilation model.
- Landing multi-thousand-line sweeping diffs without unit tests, sanitizer verification, and CI gates.
- Making any Git commit or push under any identity other than `userdocs` (must verify via `gh-swap userdocs` and Git `user.name`/`user.email`).

---

## 3. Codebase & Operational Constraints

1. **Single-Threaded Cooperative Event Loop (`SMTask`):**
   - All asynchronous I/O in `lftp` inherits from `SMTask` ([src/SMTask.h](../../src/SMTask.h)), advancing state non-blockingly in `virtual int Do()` (`STALL` vs `MOVED`) and registering file descriptors/timers on `PollVec` (`Block(fd, POLLIN|POLLOUT)`, `Timeout(ms)`).
   - Global static intrusive lists (`SMTask::all_tasks`, `Job::all_jobs`, `ResType::types_by_name`, `ResClient::list`) have **no mutexes**. Every `liblftp-api` call and every HTTP socket task must run on the `SMTask` thread.
2. **Compiler & Memory Model:**
   - `configure.ac` enables `-fno-exceptions -fno-rtti` whenever supported by `$CXX`.
   - `lftp` uses `xmalloc`/`xstring`/`xarray`/`xmap`, intrusive reference counting (`Ref<T>`, `SMTaskRef<T>`, `JobRef<T>`), and explicit `Error` objects ([src/Error.h](../../src/Error.h)). Any bundled C/C++ dependency must be pure C or exception/RTTI-free C++.
3. **Autotools & Modularity (`--with-modules`):**
   - `lftp` builds `liblftp-tasks.la`, `liblftp-jobs.la`, and protocol/command modules (`proto-*.la`, `cmd-*.la`) that link statically by default or load dynamically via `dlopen` when configured with `--with-modules`.
   - The new API must respect this architecture via a configure flag `--with-api` (default `yes`, disableable via `--without-api` for ultra-minimal embedded builds), producing `liblftp-api.la` and `cmd-api.la` (supporting both static linking and `--with-modules`, plus `lftp --api ...` daemon startup).
4. **Git & Authorship Discipline (`userdocs` Only):**
   - Before **any** `git commit`, `git push`, or `gh` CLI operation, the workflow **must** execute `. $PROFILE; gh-swap userdocs` (in PowerShell) and assert `git config user.name` equals `userdocs` and `gh auth status` reports `userdocs` as the active account.

---

## 4. Architectural Approaches Considered

Three concrete architectures were evaluated after eliminating `CmdExec::FeedCmd` wrappers (command-injection hazard) and multi-threaded direct-access HTTP servers (undefined behavior on `SMTask` globals):

### Approach 1: Native `SMTask` Layered Core (`liblftp-api`) + Audited ANSI C Parsers (`llhttp` + `yyjson`) — **[SELECTED]**
- **Summary:** Build a typed C/C++ `liblftp-api` service layer directly over `liblftp-jobs` and `liblftp-tasks` enforced by `ApiPolicy`. Build the HTTP/1.1 + REST + SSE transport (`cmd-api`) as non-blocking `SMTask` classes (`ApiServerTask`, `ApiConnTask`) backed by `lftp`'s existing `IOBuffer` / `IOBufferSSL` (`lftp_ssl::SERVER`), using vendored/system MIT-licensed ANSI C **`llhttp`** (HTTP/1.1 parser) and **`yyjson`** (strict RFC 8259 JSON with bounded pool allocators).
- **Pros:** Zero thread/data-race surface; deterministic in-process C++ unit testing; immune to `-fno-exceptions -fno-rtti` issues; hardened against HTTP request smuggling (`llhttp`) and JSON memory/nesting bombs (`yyjson` pool allocator + `YYJSON_READ_NOFLAG`); minimal footprint (~4 ANSI C files).
- **Cons:** Adds vendored `llhttp` and `yyjson` C sources under `third_party/` (with optional `--with-system-yyjson` / `--with-system-llhttp` detection in `configure.ac`) and thin `SMTask` connection state-machine glue.

### Approach 2: Zero-External-Dependency Custom HTTP Server Parser + Custom `JsonNode`
- **Summary:** Same `liblftp-api` + `SMTask` architecture, but hand-rolls an HTTP/1.1 request parser and a custom `JsonNode` (modeled on `Bencode.cc`).
- **Pros:** Zero third-party files in tree.
- **Cons:** Rejected because hand-rolling security-critical network parsers (`Content-Length` / `Transfer-Encoding` smuggling, malformed UTF-8 surrogates, float parsing, depth/allocation bombs) introduces unnecessary security risk against our #1 priority.

### Approach 3: System `libmicrohttpd` on a Dedicated Worker Thread + `socketpair()` Bridge to `SMTask`
- **Summary:** Runs GNU `libmicrohttpd` in a background thread and passes serialized RPC messages over a non-blocking `socketpair()` registered with `SMTask::Block()`.
- **Pros:** Reuses an external HTTP server library for socket lifecycle.
- **Cons:** Rejected because introducing `pthread` synchronization, cross-thread SSE backpressure, and cancellation races into a single-threaded codebase reduces simplicity and auditability while adding a mandatory external shared library dependency.

**Why Approach 1 Was Chosen:** It aligns completely with `lftp`'s cooperative state-machine design while delegating wire-level HTTP/1.1 and JSON parsing to small, industry-standard, fuzz-tested ANSI C state machines with hard memory caps.

---

## 5. System Architecture

```
+-----------------------------------------------------------------------+
|                       External Consumers                              |
|   CLI / Scripts / Automation  |  Postman & CI  |  Future Web UI       |
+-------------------------------+----------------+----------------------+
                                | HTTP/1.1 REST + JSON + SSE
                                | (Unix Socket 0600  OR  TLS + Bearer)
                                v
+-----------------------------------------------------------------------+
|  Transport Layer: cmd-api / --api  (Single-Threaded SMTask)           |
|  - ApiListenerTask (AF_UNIX / AF_INET / AF_INET6 + IOBufferSSL)       |
|  - ApiConnTask (llhttp strict parser, size/rate caps, Auth & CORS)    |
|  - ApiRouter & JsonCodec (yyjson strict RFC 8259 + bounded alc pool)  |
|  - ApiSseStreamTask (chunked text/event-stream with backpressure cap) |
+-----------------------------------------------------------------------+
                                | Pure C/C++ Structs & Handles (No HTTP)
                                v
+-----------------------------------------------------------------------+
|  Core API Layer: liblftp-api  (include/lftp/api.h + src/api/*)        |
|  - ApiContext & ApiPolicy (immutable startup security/path policy)    |
|  - ApiResult<T> / lftp_api_error_t (structured error taxonomy)        |
|  - ApiEventBus (typed job/transfer/session/log observer hooks)        |
|  - Domain Services:                                                   |
|    1. SettingsService      5. JobQueueService                         |
|    2. SessionSlotService   6. TorrentService                          |
|    3. FilesystemService    7. BookmarkAliasCacheService               |
|    4. TransferSyncService  8. SchedulePrivilegedService               |
+-----------------------------------------------------------------------+
                                | Direct C++ Calls (NEVER FeedCmd)
                                v
+-----------------------------------------------------------------------+
|  Existing lftp Core: liblftp-jobs & liblftp-tasks                     |
|  SMTask / PollVec | ResMgr | FileAccess / SessionPool / ConnectionSlot|
|  FileSet / GetFileInfo | CopyJob / pgetJob / MirrorJob | Torrent / DHT|
|  Job / Typed Queue Items | Bookmark / Alias / LsCache / SleepJob      |
+-----------------------------------------------------------------------+
```

### 5.1 Core Layer (`liblftp-api`)

#### Dual C++ & C ABI Surface *(Builder Call)*
- **Internal & C++ callers (`src/api/*.h`):** Idiomatic `lftp` C++ classes compiled with `-fno-exceptions -fno-rtti`, using `xstring_c`, `xarray`, `Ref<T>`, `SMTaskRef<T>`, and an explicit value-or-error return struct `ApiStatus` (`lftp_api_err_t code`, `xstring_c message`, `xstring_c field`, `int sys_errno`).
- **Public C ABI (`include/lftp/api.h`):** Clean opaque-handle C interface (`lftp_api_ctx_t*`) wrapping `ApiContext`, exposing `lftp_api_step()` / `lftp_api_poll_fds()` so embedders can either drive `SMTask::Schedule()`/`SMTask::Block()` or integrate `lftp` into an external poll loop, with explicit `lftp_api_*_free()` functions so memory ownership across shared-library boundaries is 100% deterministic.

#### Structured Error Taxonomy
Every `liblftp-api` operation returns a deterministic error code that maps 1-to-1 to HTTP status codes and RFC 9457 Problem Details JSON (`application/problem+json`):
- `LFTP_API_OK` (200 / 201 / 204)
- `LFTP_API_ERR_INVALID_ARGUMENT` (400 — bad parameter, failed `ResMgr` validator, invalid URL/mode)
- `LFTP_API_ERR_UNAUTHORIZED` (401 — missing/invalid Bearer token)
- `LFTP_API_ERR_POLICY_DENIED` (403 — blocked by `ApiPolicy`: privileged setting/command, disallowed URL scheme, or path outside allowed roots)
- `LFTP_API_ERR_NOT_FOUND` (404 — unknown setting, job ID, session/slot ID, bookmark, queue index, or remote path)
- `LFTP_API_ERR_CONFLICT` (409 — duplicate resource, invalid job state transition, queue locked)
- `LFTP_API_ERR_PAYLOAD_TOO_LARGE` (413 — HTTP body, `cat` output limit, or `.torrent` metadata exceeds configured cap)
- `LFTP_API_ERR_RATE_LIMITED` (429 — auth failure throttle or max concurrent connections/SSE streams exceeded)
- `LFTP_API_ERR_REMOTE_PROTOCOL` (502 — upstream FTP/HTTP/SFTP/FISH/tracker protocol error, preserving upstream status/message)
- `LFTP_API_ERR_TIMEOUT` (504 — remote operation timed out)
- `LFTP_API_ERR_INTERNAL` (500 — unexpected internal failure)

#### Event & Telemetry Observation (`ApiEventBus`)
- Rather than scraping `StatusLine` terminal escape codes or `Job::FormatStatus` text:
  - `ApiContext` maintains a lightweight `ApiEventBus` + periodic `SMTask` telemetry ticker (configurable interval, e.g., `250ms`–`1000ms`, zero cost when no subscribers are attached).
  - Minimal non-invasive observer hooks notify `ApiEventBus` on:
    - `job.created`, `job.state_changed`, `job.progress` (structured `job_id`, `type`, `bytes_done`, `bytes_total`, `rate_bps`, `eta_sec`, `files_done`/`files_total` for `MirrorJob`, piece progress for `pgetJob`/`Torrent`), `job.completed`, `job.failed`
    - `queue.updated`
    - `setting.changed`
    - `session.connected`, `session.disconnected`
    - `log.entry` (Milestone 7; bounded ring buffer of structured `ProtoLog` / transfer log events, redacting credentials/passwords!)

#### Replacing String-Based `QueueFeeder` Execution for API Jobs
- Existing `QueueFeeder` ([src/QueueFeeder.h](../../src/QueueFeeder.h)) stores raw `xstring_c cmd` strings in RAM for the lifetime of the `lftp` process and feeds them into `CmdExec`.
- **Integrity Design (changed by the user on 2026-12-22):** API queues are separate from `QueueFeeder`. An `ApiQueue` in `src/api/` holds **typed in-memory actions** (validated parameters plus a human-readable label that is never parsed) and starts them itself. `QueueFeeder` and `CmdExec` stay unchanged, because a `QueueFeeder` only works inside a `CmdExec`, which parses text and feeds the `cmd:at-queue-finish` hook to the parser. API queues therefore do not show in the CLI's `jobs`/`queue` output until a display hook is added.
- Like `lftp`'s native `QueueFeeder`, API queues live in memory for the lifetime of the running `lftp` / `lftp --api` daemon process (no on-disk queue serialization or stored session secrets at rest).
- Any item enqueued via `liblftp-api` creates a typed action—**never** invoking `parsecmd` or shell expansion when the queue pops and starts the job.

---

### 5.2 Security & Capability Policy Model (`ApiPolicy`)

`ApiPolicy` is constructed **before** the API starts accepting requests (from CLI flags and/or local `lftp.conf` / dedicated `api:*` startup settings) and is **sealed immutable** (`policy.Seal()`) once the API listener starts. Once sealed, even `ResMgr::Set("api:*", ...)` rejects mutations to `api:*` or privileged settings when originating from an API context (enforced via an active-API-call guard + immutable `ApiPolicy` copy). A context has no local folder until one is added. Logins that were saved go only to the protocol, host and port they were saved for.

#### Capability Tiers

| Tier | Default State | Covered Operations & Settings | How Enabled |
| :--- | :--- | :--- | :--- |
| **Tier 1: Core Safe Operations** | **Enabled** (when API is started) | Settings on a list of harmless ones, with upper bounds. A setting that is not listed is closed. Also sessions/slots/bookmarks/aliases/cache (`open`, `cd`, `cls`, `find`, `du`, `glob`, `cat` up to byte cap, `mkdir`, `rm`, `mv`, `chmod`, `get`, `put`, `pget`, `mirror` without `--on-change`/`--script`, `torrent`, `jobs`, typed `queue`, `sleep`/`at`/`repeat` of typed API actions). | Default on `ApiContext` creation, subject to `local_root_dirs` and `allowed_protocols`. |
| **Tier 2: Sensitive Local Filesystem & TLS Trust** | **Restricted to Confined Roots / Read-Only TLS Trust** | Local target/source paths for `lcd`, `get`, `put`, `pget`, `mirror`, `torrent`, `cat`; reading/changing `ssl:ca-file`, `ssl:cert-file`, `ssl:key-file`, `ssl:verify-certificate`, `ssl:check-hostname`, `log:file`, `MirrorJob::SetScriptFile`; changing proxies, `dns:*` name settings, FTP's TLS switches, `log:*` and `auto-confirm`; settings that hold regular expressions can be changed in lftp's configuration only. | Local transfer paths are confined to configured `api:allowed-local-dirs` (canonicalized via `realpath` + `O_NOFOLLOW`/symlink-escape validation; there is no default; `/`, a home directory, anything above it, `~/.ssh` and lftp's own directories are refused). Mutating TLS verification/key paths, `log:*` settings or `auto-confirm` requires `api:allow-tls-trust-mutation = yes` at startup; proxies, name settings and FTP's TLS switches require `api:allow-login-routing = yes`. |
| **Tier 3: Host Process & Code Execution** | **DISABLED (Hard-Blocked)** | `!shell` (`SysCmdJob`), `edit` (`EditJob`), `source` / `eval`, `module` (`dlopen`), `module:path`, `sftp:connect-program`, `sftp:server-program`, `fish:connect-program`, `fish:shell`, `xfer:verify`, `xfer:verify-command`, `cmd:at-*` hooks, `MirrorJob::SetOnChange`, pipe/filter targets (`\|cmd`). | Disabled by default. Can **only** be enabled at process startup via `--api-allow-host-exec` (or local root-owned config before `Seal()`), and **rejected automatically** if the HTTP listener binds a non-loopback TCP address unless explicitly overridden. |

#### Credential Redaction & Secret Hygiene
- URLs (`ftp://user:secret@host`), `FileAccess` passwords, `http:authorization`, `http:cookie`, `ftp:acct`, and `api:auth-token` values are **redacted** (`"***"`) in all API responses, `jobs` listings, `scache`/`slot`/`bookmark` read endpoints, error payloads, and `log.entry` streams unless the field is write-only on input.
- Constant-time byte comparison (`timingsafe_memcmp` / fixed-time XOR loop) is mandatory for Bearer token verification.

#### Transport & Web Security Controls (`cmd-api` / `--api`)
1. **Off by Default:** Normal `lftp` invocations open **zero** listening sockets. Listening starts only via `lftp --api` (daemon mode) or interactive `api start` command (when local user types it in Readline).
2. **Default Bind = Local Unix Domain Socket (`0600`):**
   - Default listen address: `$XDG_RUNTIME_DIR/lftp/api-<pid>.sock` (or `~/.local/share/lftp/api/api.sock` inside a `0700` parent directory, created with `umask(0177)` before `bind()` so there is zero `chmod` race window!).
   - Optional `SO_PEERCRED` / `getpeereid()` UID check verifying connecting local peer matches `geteuid()`.
3. **TCP / Remote / Web Interface Access:**
   - Binding `127.0.0.1:<port>` or `[::1]:<port>` requires a non-empty `Authorization: Bearer <token>` (loaded from `LFTP_API_TOKEN_FILE` or `api:token-file` with `0600` permission check—never passed on CLI `argv` where `ps` leaks it!).
   - Binding any non-loopback address (`0.0.0.0`, LAN IP, public IP) **refuses to start** unless **both** TLS (`api:tls-cert-file` + `api:tls-key-file` via `lftp_ssl::SERVER`) **and** `api:token-file` are configured.
   - **Browser / Web Interface Defenses (DNS Rebinding & Cross-Origin Forgery):**
     - Strict `Host` header allowlist validation (defeats DNS rebinding against `127.0.0.1`).
     - No cookie-based auth (eliminates ambient-credential CSRF); auth uses `Authorization: Bearer <token>` (for SSE `EventSource` in browsers that cannot set headers, short-lived single-use SSE stream tickets issued via `POST /api/v1/events/ticket` prevent long-lived token leakage in query strings!).
     - If an `Origin` header is present, requests are rejected with `403` unless `Origin` exactly matches an entry in `api:cors-allowed-origins` (empty by default).
4. **DoS & Resource Limits:**
   - Max concurrent API connections (default `16`) and SSE streams (default `4`).
   - Header read timeout (`5s`), max request line + headers (`16 KiB`), max JSON request body (`256 KiB` general; configurable cap e.g. `4 MiB` solely for `.torrent` upload endpoint).
   - Pre-allocated `yyjson_alc_pool_init` arena per request so malformed/adversarial JSON cannot trigger unbounded heap fragmentation or `malloc` amplification; max JSON nesting depth capped at `32`.

---

### 5.3 Full `lftp` Command & Feature Parity Matrix

Every command in [src/commands.cc](../../src/commands.cc) and [src/lftp.cc](../../src/lftp.cc) maps cleanly onto `liblftp-api` services and REST `/api/v1` endpoints:

| Domain Service | `lftp` CLI Commands Covered | Core `lftp` Classes Used | REST `/api/v1` Resource Prefix |
| :--- | :--- | :--- | :--- |
| **1. System & Diagnostics** | `ver`, `help`, `tasks`, `debug`, `exit`/`bye` | `SMTask`, `Log`, `ProtoLog`, `ApiPolicy` | `GET /system/info`, `GET /system/capabilities`, `GET /system/tasks`, `GET|PUT /system/debug`, `POST /system/shutdown` |
| **2. Settings (`ResMgr`)** | `set` (list, query, closures, defaults, validate, set, unset) | `ResMgr`, `ResType`, `Resource`, `ResClient` | `GET /settings`, `GET /settings/schema`, `GET|PUT|DELETE /settings/{name}` (with optional `?closure=...`), `POST /settings/batch` |
| **3. Sessions, Slots & Conn Cache** | `open`, `user`, `anon`, `close`, `cd`, `pwd`, `lcd`, `lpwd`, `slot`, `scache` | `FileAccess`, `SessionPool`, `ConnectionSlot`, `LocalDirectory` | `POST|GET /sessions`, `GET|DELETE /sessions/{id}`, `POST /sessions/{id}/cd`, `PUT /sessions/{id}/lcd`, `GET|PUT|DELETE /slots/{name}`, `GET|DELETE /scache` |
| **4. Remote & Local Filesystem** | `cls`, `recls`, `ls`, `rels`, `find`, `du`, `glob`, `cat`, `mkdir`, `rm`, `rmdir`, `mrm`, `mv`, `mmv`, `ln`, `chmod` | `GetFileInfo`, `FileSet`, `FileInfo`, `FindJob`, `FindJobDu`, `FileGlob`, `CatJob`, `mkdirJob`, `rmJob`, `mvJob`, `mmvJob`, `ChmodJob` | `GET /sessions/{id}/fs/list`, `POST /sessions/{id}/fs/find`, `POST /sessions/{id}/fs/du`, `POST /sessions/{id}/fs/glob`, `GET /sessions/{id}/fs/content` (bounded/streamed `cat`), `POST /sessions/{id}/fs/{mkdir,rm,mv,mmv,ln,chmod}` |
| **5. Transfers & Mirror Sync** | `get`, `get1`, `put`, `mget`, `mput`, `pget`, `mirror` | `CopyJob`, `GetJob`, `mgetJob`, `pgetJob`, `MirrorJob`, `FileCopy`, `PatternSet`, `Range` | `POST /transfers` (`mode`: `get`, `put`, `mget`, `mput`, `pget`), `POST /mirrors` (supports `dry_run` diff preview & full `MirrorJob` flags/filters) |
| **6. BitTorrent & DHT** | `torrent` (start, create, info, peers, trackers, pieces, DHT) | `Torrent`, `TorrentBuild`, `TorrentTracker`, `DHT`, `BeNode` | `POST|GET /torrents`, `POST /torrents/build`, `GET|PATCH|DELETE /torrents/{job_id}`, `GET /torrents/{job_id}/{peers,trackers,pieces,files}` |
| **7. Jobs, Queue & Scheduling** | `jobs`, `kill`, `wait`, `fg`/`bg`/`suspend`, `queue`, `at`, `repeat`, `sleep` | `Job`, `ApiQueue` (typed actions) | `GET /jobs`, `GET|DELETE /jobs/{job_id}`, `POST /jobs/{job_id}/{suspend,resume}`, `GET|POST /queues/{queue_id}/items`, `PATCH|DELETE /queues/{queue_id}/items/{item_id}`, `POST /queues/{queue_id}/{start,freeze}`, `POST|GET|DELETE /schedules` |
| **8. Bookmarks, Aliases & Cache** | `bookmark`, `alias`, `cache`, `local` | `Bookmark`, `Alias`, `LsCache` | `GET|POST /bookmarks`, `GET|PUT|DELETE /bookmarks/{name}`, `GET|PUT|DELETE /aliases/{name}`, `GET /cache`, `POST /cache/{flush,config}` |
| **9. Real-Time Events (SSE)** | Live status replacement for TTY `StatusLine` / `jobs -v` / `attach` | `ApiEventBus`, `ApiSseStreamTask` | `POST /events/ticket`, `GET /events` (`text/event-stream`) |
| **10. Privileged Host Tier** | `!` (`shell`), `edit`, `source`, `module`, interactive `attach` | `SysCmdJob`, `module_load` (Tier-3 startup-gated only; returns `403` in standard mode) | `POST /privileged/{shell,source,module}` (omitted/403 unless `--api-allow-host-exec` set at startup) |

*(Note: Purely interactive Readline/TTY commands like `history`, `lftp` sub-REPL, and `?",` `(`, `command`, `true`/`false`/`empty`/`notempty` scripting combinators are inherently superseded by structured programmatic control and conditional status checks in API clients, while `history` remains local to interactive Readline sessions.)*

---

## 6. CI, Verification, and Quality Architecture

Because security and integrity are #1 and the repository currently only has a legacy `.travis.yml`, **Milestone 1 establishes automated verification gates before feature expansion**:

1. **GitHub Actions CI (`.github/workflows/ci.yml`):**
   - **Self-Contained Core Gates *(Builder Call)*:** All primary CI jobs run 100% self-contained without requiring external cloud secrets, so PRs and commits verify cleanly out of the box:
     1. Default static build (`./configure --with-api`) on `gcc` and `clang`
     2. Dynamic modular build (`./configure --with-modules --with-api`)
     3. Minimal API-disabled build (`./configure --without-api`) to prove zero regression when compiled out
     4. **Sanitizer Gate (`asan-ubsan` job):** Compiles and runs `make check` under `-fsanitize=address,undefined -fno-omit-frame-pointer` with `ASAN_OPTIONS=detect_leaks=1:strict_string_checks=1` and `UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`
     5. **Static Analysis Gate (`clang-tidy`):** Runs `clang-tidy` security/bugprone checks on all `src/api/` and `tests/api-*.cc` translation units on every run.
   - **Compiler Hardening Warnings:** New `src/api/` files compile with `-Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow` (and fuzz targets for HTTP/JSON routing inputs when Clang `libFuzzer` is enabled).
2. **SonarQube Verification *(Builder Call)*:**
   - Local development uses the installed SonarQube plugin (`sonar-onboard` / `sonar-analyze` / `sonar-quality-gate`) once authenticated by the maintainer; in GitHub Actions, the SonarQube scan job triggers automatically whenever `SONAR_TOKEN` and `sonar-project.properties` are present (skipping cleanly rather than failing CI if `SONAR_TOKEN` is not yet configured in repository secrets).
3. **Contract-First API & Postman Suite *(Builder Call)*:**
   - Canonical OpenAPI 3.1 contract stored in `docs/api/openapi.yaml` alongside local filesystem Postman v3 collection & test assertions in `postman/`, runnable offline/headless in CI against an ephemeral `lftp --api` instance over both Unix socket and loopback TLS without requiring a cloud `POSTMAN_API_KEY` (with optional Postman Workspace sync available via the Postman plugin).
4. **Deterministic Offline Test Suite & Legacy Live-Network Test Gating *(Builder Call)*:**
   - Four existing upstream tests in `tests/` (`ftp-list`, `ftp-cls-l`, `http-get`, `lftp-https-get`) hit live external servers (`mirror.yandex.ru` and `lftp.yar.ru`), which would make offline WSL builds and GitHub Actions flaky.
   - Milestone 1 gates those 4 legacy live-internet tests behind `LFTP_RUN_LIVE_NET_TESTS=1` (returning Automake exit code `77` = `SKIP` when unset, preserving their logic intact for manual/scheduled live checks), while keeping existing offline tests (`ftp-mlsd`, `module1`, `lftp-queue-kill`) and all new loopback/in-process `tests/api-*.cc` tests active by default on every `make check`.
5. **Cross-Agent (Gemini & Claude) Repository Tooling Layout:**
   - **`AGENTS.md` (Canonical Single Source of Truth):** Loaded natively by Antigravity (Gemini) and other `AGENTS.md`-compatible harnesses; defines the `gh-swap userdocs` pre-commit gate, security/C++ invariants (`-fno-exceptions -fno-rtti`, single-threaded `SMTask`, zero `CmdExec::FeedCmd`), Ubuntu 26.04 Docker/WSL build & sanitizer commands, and the handoff workflow.
   - **`CLAUDE.md` (Claude Code Entrypoint):** Slim import file (`@AGENTS.md` and `@docs/superpowers/STATUS.md`) so Claude Code expands the canonical rules and live status without duplicating prose or relying on Windows-fragile Git symlinks.
   - **`.gemini/settings.json` (Gemini CLI Entrypoint):** Sets `"context": { "fileName": ["AGENTS.md", "GEMINI.md"] }` so standalone `gemini` CLI reads `AGENTS.md` directly without a redundant `GEMINI.md`.
   - **`.agents/skills/lftp-dev-workflow/SKILL.md` + `.claude/skills/lftp-dev-workflow/SKILL.md`:** Canonical project runbook skill in `.agents/skills/` paired with a symlink-free forwarding `SKILL.md` in `.claude/skills/` + `tools/dev/Dockerfile` (`ubuntu:26.04` builder image) for identical Windows/WSL/Linux verification across Gemini and Claude.
   - **`.mcp.json` (Claude Code Workspace MCP Parity):** Configures secret-free `context7` (`npx -y @upstash/context7-mcp`) for Claude Code without duplicating `.agents/mcp_config.json` in Antigravity.
   - **`docs/superpowers/STATUS.md` (Live Cross-Agent Handoff Ledger):** Checked into Git and updated with each task commit alongside plan checkboxes (`- [x]`), recording active milestone, branch, last verified commit, test/ASan health, and exact next task.
   - **`.gitattributes` & `.gitignore` Guardrails:** Enforces `eol=lf` on shell scripts, Autotools files, and C/C++ sources so Windows edits never break Linux `/bin/sh`, and ignores `.superpowers/`, `.claude/settings.local.json`, `compile_commands.json`, `.cache/`, and `.scannerwork/`.

---

## 7. Phased Milestone Roadmap (Small, Targeted Increments)

To avoid sweeping diffs, implementation is partitioned into **8 small, self-contained, CI-backed milestones**. Each milestone gets its own focused implementation plan (`superpowers:writing-plans`), full unit/sanitizer tests, SonarQube scan, and `userdocs`-verified commits:

- **Milestone 1 — CI Foundation, `liblftp-api` Skeleton, `ApiPolicy` & Settings API (`set`):**
  - Stand up `.github/workflows/ci.yml` (GCC/Clang matrix + ASan/UBSan).
  - Add `--with-api` Autotools plumbing (`liblftp-api.la`, `include/lftp/api.h`, `src/api/`).
  - Implement `ApiContext`, `ApiPolicy` (with `Seal()`, Tier 1/2/3 setting classification, credential redaction, and path confinement helpers), `ApiStatus`, and **full `SettingsService` (`ResMgr`)** + `SystemService` (`ver`, `capabilities`, `tasks`, `debug`).
  - Comprehensive C++ unit & security policy tests under `tests/api-*.cc` (verifying Tier 2/3 settings like `sftp:connect-program`, `xfer:verify-command`, `module:path`, and `cmd:at-*` cannot be mutated once `ApiPolicy` is sealed).
- **Milestone 2 — Sessions, Slots, Connection Cache & Bookmarks/Aliases/Cache:**
  - Implement `SessionSlotService` (`open`, `close`, `cd`, `pwd`, `lcd` with root confinement, `lpwd`, `slot`, `scache`, credential redaction) and `BookmarkAliasCacheService` (`bookmark`, `alias`, `cache`).
  - Unit & integration tests using local `file:` and mock loopback protocol fixtures.
- **Milestone 3 — Structured Filesystem & Directory Listings (`cls`, `find`, `du`, `glob`, `cat`, mutations):**
  - Implement `FilesystemService` extracting typed `FileInfo` records directly from `GetFileInfo` / `FileSet`, `FindJob`, `FindJobDu`, `FileGlob`, bounded/streamed `CatJob`, and `mkdir`/`rm`/`mrm`/`mv`/`mmv`/`ln`/`chmod` jobs.
  - Unit tests verifying structured metadata, symlink/path-confinement enforcement, and byte-cap safety on `cat`.
- **Milestone 4 — Jobs, Typed Queue Engine, Scheduling & `ApiEventBus`:**
  - Implement `ApiQueue` with typed actions, separate from `QueueFeeder` (zero string parsing).
  - Implement `JobQueueService` (`jobs` tree telemetry, `kill`, `suspend`/`resume`, `wait`, `queue` CRUD/reorder/freeze, `at`/`repeat`/`sleep`) and `ApiEventBus` progress/state notifications.
- **Milestone 5 — Transfers & Recursive Mirror Sync (`get`, `put`, `mget`, `mput`, `pget`, `mirror`):**
  - Implement `TransferSyncService` driving `CopyJob`, `mgetJob`, `pgetJob` (including chunk progress & `--priority-ends`), and `MirrorJob` (flags, `PatternSet` filters, dry-run diff mode, structured `MirrorJob::Statistics` extraction, blocking `--on-change` under Tier 1).
- **Milestone 6 — BitTorrent & DHT Parity (`torrent`):**
  - Implement `TorrentService` wrapping `Torrent`, `TorrentBuild`, peer/tracker/piece inspection, magnet/metainfo validation, and seeding controls (gracefully gated when `cmd-torrent` / BitTorrent support is compiled).
- **Milestone 7 — Hardened HTTP/1.1 + JSON + SSE Daemon Transport (`cmd-api` / `--api`) & Postman Suite:**
  - Vendor/detect `llhttp` and `yyjson` (bounded `yyjson_alc_pool_init` arenas, strict RFC 8259).
  - Implement `ApiListenerTask` (`AF_UNIX` `0600` default + `IOBufferSSL` TLS server mode), `ApiConnTask` (Bearer auth, `Host` & `Origin`/CORS guards, rate/size limits), REST `/api/v1/*` routes, `ApiSseStreamTask` (`/api/v1/events` + single-use tickets), and `docs/api/openapi.yaml` + `postman/` automated contract test suite in CI.
  - Add the `log.entry` event with a redaction filter that fails closed (moved here from Milestone 4).
- **Milestone 8 — Opt-In Privileged Host Tier, Fuzzing Targets & Documentation Polish:**
  - Implement startup-only `--api-allow-host-exec` Tier-3 endpoints (`SysCmdJob`, `source`, `module`), `libFuzzer` harnesses for `JsonCodec`/`ApiRouter`/`ApiPolicy`, manpage/docs updates, and final end-to-end Postman + SonarQube audit.

---

## 8. What Is Left to the Builder

Within the constraints and decisions above, the builder is free to decide:
- Exact internal C++ file/class decomposition under `src/api/` and internal helper naming conventions matching `lftp`'s style.
- Exact vendoring layout (`third_party/yyjson` and `third_party/llhttp` vs `lib/`) and Autotools `m4/` macro structure, provided `--with-api` / `--without-api` and `--with-modules` all pass `make distcheck` / `make check`.
- Exact JSON field naming details (`snake_case` consistently across OpenAPI 3.1 schemas) and internal pagination token format for large `FileSet` / `find` listings.
- Exact mock loopback server helpers in `tests/` so unit and integration tests run offline in milliseconds without external network dependencies.
