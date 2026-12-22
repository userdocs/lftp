# Native `lftp` API — Milestone 4 (Jobs, Typed Queues, Scheduling & Events) Implementation Plan

> **DRAFT. Do not implement yet.** The questions in "Decisions for the User" are open, and the plan has had no review. Task steps are at brief level; exact test code is written per task.

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Deliver `JobQueueService` (job list and telemetry, kill, suspend, resume, wait, typed queues, `sleep`/`at`/`repeat`) and `ApiEventBus`, through the C++ services and the public C ABI.

**Architecture:** Every unit of API work is a typed *action*: validated parameters plus the session it belongs to. A queue, a schedule or a direct start turns an action into a *job* with an id that is never reused. Job records outlive the work, so a result can still be read after the job has ended. Events go into a bounded ring that callers read with a cursor; nothing calls back into the caller.

**Tech Stack:** C++ (`-fno-exceptions -fno-rtti`), C99 public ABI, GNU Autotools and CMake, `lftp-api-builder:ubuntu-26.04`.

**Spec:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md` (sections 5.1, 5.2, 5.3 rows 7 and 9, 7 Milestone 4)

## Decisions for the User

1. **Leave `QueueFeeder` alone?** The spec (5.1) says to extend `QueueFeeder` with typed `QueueAction` items. This draft proposes a separate `ApiQueue` in `src/api/` instead, because of what D1 lists. It is a departure from the spec, so it needs a yes. If the answer is no, only Task 4 and D1 change.
2. **May API clients see and kill jobs that the lftp command line started?** This only matters when both run in one process (Milestone 7, `api start`). This draft: they are listed with their type, state and progress, without their command line, and cannot be changed (`POLICY_DENIED`).
3. **Is the `log.entry` event wanted in this milestone?** It carries the greatest risk of leaking a password (D6). Task 6B can move to Milestone 7 without affecting the rest.

---

## Global Constraints

- **Git authorship (`userdocs` only):** before every `git commit`, run `. $PROFILE; gh-swap userdocs`, then check `(git config user.name) -eq "userdocs"` and `(git config user.email) -eq "16525024+userdocs@users.noreply.github.com"`.
- **Every task commit** ticks its checkboxes here and updates `docs/superpowers/STATUS.md`.
- **LF line endings only.** GPLv3+ header on every new `.h` and `.cc`, copied from `src/api/ApiPolicy.h`.
- **No exceptions, no RTTI, no threads.** API code passes `-Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow`.
- **No raw command strings:** no `FeedCmd`, `parsecmd`, `system()`, `popen()`, and no `CmdExec` or `SleepJob` object made by `src/api/`.
- **No blocking:** no `SMTask::Block()`, `SMTask::Roll()`, `Job::WaitDone()` or nested loop, and no `chdir()`.
- **`ApiPolicy` first**, both when an action is accepted and again when it starts. Every state-changing call seals the policy; reads do not.
- **Redaction:** labels, errors and events hold no password. Text goes through `api_redact_error_text`; setting values through `ApiPolicy::RedactSettingValue`.
- **Core changes:** none beyond the task's brief without naming the change and every caller checked.
- **New files** go in both `src/Makefile.am` and `src/sources.cmake`; a new test program in `tests/Makefile.am` and `tests/CMakeLists.txt`.
- **Tests:** no network, no skips, no dependence on file permissions (the gates run as root). Timers are tested with an injected clock, not with long sleeps.

### Test totals

One test program, `api-jobs`, is added in Task 1, which also changes the totals in `tools/dev/cmake-gate.sh`. The skip lists do not change.

| Build | Now | After Task 1 |
| :--- | :--- | :--- |
| static | 14 / 5 skips | 15 / 5 |
| modules | 14 / 4 | 15 / 4 |
| no-API | 7 / 5 | 7 / 5 |
| asan | 14 / 5 | 15 / 5 |

---

## Design Decisions

### D1. The queue does not run through `CmdExec`

**Proposed: `ApiQueue` in `src/api/` holds and starts typed actions itself. `QueueFeeder` and `CmdExec` are not changed.** (User decision 1.)

What reading the core showed:

- A `QueueFeeder` only works inside a `CmdExec`: `CmdExec::Do()` calls `NextCmd()` and gives the text to the command parser (`src/CmdExec.cc:540-700`).
- When a queue runs empty, `CmdExec::AtFinish()` feeds `cmd:at-queue-finish` to the parser (`src/CmdExec.cc:354-362`). An API queue inside a `CmdExec` would therefore run a command string, which rule 2 of `AGENTS.md` forbids.
- `CmdExec` calls `chdir()` for its local directory (`src/CmdExec.cc:93-112`), which would change the meaning of relative paths for the whole process.
- `QueueFeeder` matches items by command text and by position. Two clients that edit a queue at the same time could delete the wrong item.

Cost if this is wrong: API queues do not show in the command line's `jobs` and `queue` output until a small display hook is added.

### D2. Actions

An action is a tagged C struct at the ABI and a small class inside: `Validate()`, `Label()` and `Start()`.

| Kind | Available in | Work |
| :--- | :--- | :--- |
| `FS_MKDIR`, `FS_RMDIR`, `FS_RM`, `FS_MV`, `FS_MMV`, `FS_LN`, `FS_CHMOD` | Milestone 4 | Starts the `FilesystemService` operation of the same name |
| `SLEEP` | Milestone 4 | Ends after a time |
| transfers and mirrors, torrents | Milestones 5 and 6 | New kinds; the queue, schedule and event code does not change |

- `Validate()` runs every check that needs no connection when the action is accepted, so a bad path is refused at once and not when the queue reaches it.
- `Label()` is text for people (`rm -r "old"`), with passwords masked. It is never parsed.
- The struct is copied when it is accepted. Nothing refers to the caller's memory afterwards.

### D3. Which session and directory an action uses

**Decision: an action remembers the directory that its session had when it was accepted.** The command line's queue does the same (`QueueJob::pwd`). Without this, a `cd` between queuing and starting would make `rm "*"` act somewhere else.

| Event before the action starts | Result |
| :--- | :--- |
| `cd` | No effect; the remembered directory is used |
| Login or anonymous login accepted | Waiting actions and schedules of the session become `CANCELLED`: nothing goes on under the old identity |
| Session closed | The same |
| Context destroyed | Everything is aborted before the services it uses (member order in `ApiContext`) |

`FilesystemService` needs one addition: a start with a given directory instead of the session's current one. The directory is applied to the operation's clone, never to the session, and every check on targets (cwd, home, ancestors) uses it.

### D4. Jobs, ids and records

- API job ids are `job-<n>` and are never reused. `Job::jobno` cannot be used: `AllocJobno()` takes the highest number plus one (`src/Job.cc`), so a number comes back once its job is gone.
- States: `WAITING` (in a queue), `RUNNING`, `SUSPENDED`, then exactly one of `DONE`, `FAILED`, `CANCELLED`. A final state never changes.
- A record holds: id, kind, label, session id, queue or schedule id, state, error, start and end time, `items_ok`, `items_failed`, `bytes_done`, `bytes_total`, `rate_bps`, `eta_sec`, and the operation id for file system actions. Unknown numbers are -1, never 0.
- Finished records stay until released. When the record limit is reached, the oldest finished ones go first; a waiting or running job is never dropped.
- Core jobs of the same process (`Job::all_jobs`) are listed as `core-<jobno>`, read-only (user decision 2).

### D5. Kill, suspend, resume, wait

- **Kill** takes effect inside the call: `CANCELLED`. A request already sent may still be applied by the server, as with a cancelled operation.
- **Suspend** stops new requests. `FsOperation` is not an `SMTask`, so `SMTask::Suspend()` does not reach it: the service gets a pause flag that skips `Tick()` and stops the timeout clock. The answer to a request in flight is still taken (`Settle()`), so a confirmed change is not lost. A long pause can lose the connection; the job then fails with the protocol's error.
- **Wait** never blocks. The caller steps the context and polls the job or reads its event. `api.h` shows this as an example.
- Killing or suspending a job in its final state is `CONFLICT`; an unknown id is `NOT_FOUND`.

### D6. Events

**Decision: a ring that the caller reads, no callbacks.** A callback could call back into the API in the middle of `SMTask::Schedule()`.

- `lftp_api_events_read(ctx, after_seq, mask, max, ...)` returns copies in order. Sequence numbers start at 1 and are never reused. When events after `after_seq` have already been overwritten, `lost` says how many.
- Recording is off until `lftp_api_events_enable()` is called with a mask. While it is off, no hook does any work and no ticker runs.
- `job.progress` is sampled at an interval (default 500 ms, 250 to 10 000) and only written when a number changed. At most one progress event per job is kept in the ring: a newer one replaces it, so progress cannot push out state changes.

| Event | Source | Core change |
| :--- | :--- | :--- |
| `job.created`, `job.state_changed`, `job.progress`, `job.completed`, `job.failed` | `JobQueueService` | none |
| `queue.updated` | `ApiQueue` | none |
| `setting.changed` | a `ResClient` whose `Reconfig(name)` stores the name; the value is not in the event | none |
| `session.connected`, `session.disconnected` | the ticker compares `FileAccess::IsConnected()` of each session | none |
| `log.entry` | an observer in `Log` | one hook |

**`log.entry` fails closed.** Core masks `PASS` (`src/ftpclass.cc:3406`), but HTTP writes its request headers to the log as they are sent (`src/Http.cc:329`), and by reading `ACCT` is not masked either. So:
- lines that a protocol sends are reduced to their first word unless they match a list of harmless commands;
- everything else goes through `api_redact_error_text` with the passwords of all open sessions;
- lines are cut at 1024 bytes, and control characters are escaped.

### D7. Schedules

- `at` takes seconds since the epoch and follows the wall clock. A time in the past starts at once. `repeat` takes a delay in milliseconds and uses the monotonic clock, so a clock change cannot cause a burst of runs.
- `repeat` takes a maximum count (0: no limit) and a stop rule: never, on success (`--until-ok`) or on failure (`--while-ok`).
- Runs of one schedule never overlap: the delay counts from the end of the last run, as in `SleepJob`.
- The smallest delay is 100 ms, so a schedule cannot fill the event loop.
- `SleepJob` is not used. It runs command text through a `CmdExec` (`src/SleepJob.cc:75-90`), and in modular builds it is in a separate module.

### D8. Limits (per context)

| Limit | Default | Error |
| :--- | :--- | :--- |
| Queues | 64 | `CONFLICT` |
| Waiting items over all queues | 10 000 | `CONFLICT` |
| Jobs of one queue at the same time | 1 (1 to 16) | `INVALID_ARGUMENT` |
| Schedules | 256 | `CONFLICT` |
| Finished job records | 1 000 | the oldest go |
| Memory for accepted action parameters | 16 MiB | `PAYLOAD_TOO_LARGE` |
| Event ring | 4 096 events and 4 MiB | the oldest go, counted in `lost` |

The limits on running operations and result memory from Milestone 3 still apply. A queue that meets the operation limit waits and tries again; it does not fail the item. An action's operation is released by its job, not by the caller; its item errors move into the job record first.

---

## Review Focus

- An action must never act on another directory, session or identity than the one it was accepted for (D3).
- No password in labels, events or records, on any protocol, with a sentinel password in every test.
- Use after free: a job, queue or schedule removed while its own tick runs; the service destroyed while operations run.
- A queue item that is moved, deleted or killed at the moment it starts must run once or not at all.

---

## File Structure

| File | Holds |
| :--- | :--- |
| `src/api/ApiEventBus.{h,cc}` | Ring, sequence numbers, mask, progress coalescing |
| `src/api/ApiAction.{h,cc}` | Action classes, copying, validation, labels |
| `src/api/ApiQueue.{h,cc}` | One queue: order, freeze, parallel count |
| `src/api/ApiSchedule.{h,cc}` | `at` and `repeat`, clock interface |
| `src/api/JobQueueService.{h,cc}` | Job records, queues, schedules, tick, core job listing |
| `src/api/ApiObservers.{h,cc}` | Setting, session and log sources for events |
| `tests/api-jobs.cc` | All service tests of this milestone |
| `tests/api-c-abi.cc` | C ABI tests |

`ApiContext::Step()` order: `SMTask::Schedule()`, `sessions.TickVerifications()`, `filesystem.TickOperations()`, `jobs.Tick()`, `events.Tick()`, `CollectGarbage()`. In `ApiContext`, `events` is declared before every service that writes to it and `jobs` after `filesystem`, so that jobs are destroyed first.

---

## Tasks

### Task 1: `ApiEventBus` and the `api-jobs` test program

**Files:** create `ApiEventBus.{h,cc}`, `tests/api-jobs.cc`; change the build lists and `tools/dev/cmake-gate.sh` (totals).

- [ ] Tests first: order and sequence numbers; overwriting with the right `lost`; a cursor from the future; mask; memory limit with long texts; progress replacement; nothing stored while disabled.
- [ ] Implement `Enable`, `Disable`, `Publish`, `Read`.
- [ ] Gates: all. Commit.

### Task 2: Pause and a given directory in `FilesystemService`

**Files:** change `FilesystemService.{h,cc}`, `FsOperation.{h,cc}`; tests in `tests/api-fs-local.cc` and `tests/api-fs-remote.cc`.

- [ ] Tests first: a paused `rm -r` deletes nothing more and goes on after resume; the timeout stands still; a change confirmed during the pause is counted; cancel while paused.
- [ ] Tests first: a start with a remembered directory after `cd`, on `file:`, FTP, SFTP, FISH and HTTP; the target checks use the remembered directory; the session's own directory is not changed.
- [ ] Implement `PauseOperation`, `ResumeOperation` and the directory parameter of the start methods.
- [ ] Gates: all. Review with opus/high: this decides what is deleted. Commit.

### Task 3: Actions and job records

**Files:** create `ApiAction.{h,cc}`, `JobQueueService.{h,cc}`; change `ApiContext.{h,cc}`.

- [ ] Tests first: each action kind from start to `DONE`, `FAILED` and `CANCELLED`; the parameters are copied; labels hold no password and no raw control characters; ids are not reused; the record limit; kill, suspend and resume in every state; login and close cancel; core jobs are listed read-only.
- [ ] Implement `StartJob`, `GetJob`, `ListJobs`, `KillJob`, `SuspendJob`, `ResumeJob`, `ReleaseJob`, `Tick`, `ReleaseSession`.
- [ ] Publish the `job.*` events.
- [ ] Gates: all. Commit.

### Task 4: Queues

**Files:** create `ApiQueue.{h,cc}`; change `JobQueueService.{h,cc}`.

- [ ] Tests first: order; insert at a position; move and delete by item id, also for the item that starts in the same step; freeze lets running jobs finish; parallel count; a failed item does not stop the queue; `cd` after queuing; the operation limit makes a queue wait.
- [ ] Implement `CreateQueue`, `DeleteQueue`, `ListQueues`, `ListItems`, `AddItem`, `MoveItem`, `DeleteItem`, `FreezeQueue`, `StartQueue`, `SetParallel`.
- [ ] Publish `queue.updated`.
- [ ] Gates: all. Commit.

### Task 5: `sleep`, `at` and `repeat`

**Files:** create `ApiSchedule.{h,cc}`; change `JobQueueService.{h,cc}`.

- [ ] Tests first, with an injected clock: past and future times; the wall clock set forward and back; repeat count and both stop rules; no overlap; the smallest delay; delete while a run is going on; login and close cancel; policy checked again at each run.
- [ ] Implement `CreateSchedule`, `DeleteSchedule`, `ListSchedules`.
- [ ] Gates: all. Commit.

### Task 6A: Setting and session events

**Files:** create `ApiObservers.{h,cc}`.

- [ ] Tests first: a change through the API and through `ResMgr::Set`; a secret setting shows its name only; `Reconfig` with a null name; connect and disconnect on the FTP and HTTP mocks; nothing runs while events are off.
- [ ] Implement the two observers.
- [ ] Gates: all. Commit.

### Task 6B: `log.entry` (user decision 3)

**Files:** change `src/log.{h,cc}` (one observer hook), `ApiObservers.{h,cc}`.

- [ ] Tests first: a sentinel password through FTP (`PASS`, `ACCT`, proxy login), HTTP (`Authorization`, `Proxy-Authorization`, `Cookie`), SFTP and FISH at every debug level: it is in no event, in no encoding that the API can recognise (plain, percent-encoded, base64 of `user:password`).
- [ ] Tests first: a log call from inside the observer does not recurse; `debug` output of the command line is byte for byte the same.
- [ ] Implement the hook and the filter.
- [ ] Gates: all. Review with opus/high (redaction). Commit.

### Task 7A: C ABI — jobs and actions

**Files:** change `include/lftp/api.h`, `ApiContext.{h,cc}`, `tests/api-c-abi.cc`.

- [ ] Functions: `lftp_api_job_start`, `_get`, `_list`, `_kill`, `_suspend`, `_resume`, `_release`, and the `_free` functions.
- [ ] Tests first: null arguments, zeroed outputs, sealing, ownership, an unknown action kind, the C99 build of `api.h`.
- [ ] Gates: all. Commit.

### Task 7B: C ABI — queues, schedules and events

**Files:** as in Task 7A.

- [ ] Functions: `lftp_api_queue_*` (create, delete, list, items, add, move, remove, freeze, start, set_parallel), `lftp_api_schedule_*` (create, delete, list), `lftp_api_events_*` (enable, disable, read).
- [ ] Split into two dispatches (queues; schedules and events), as `CLAUDE.md` asks for more than ten functions. One review covers both.
- [ ] Gates: all. Commit.

### Task 8: Milestone verification

- [ ] All gates in one run by the controller.
- [ ] Milestone review (opus/high) with the points under "Review Focus"; fix rounds until no Critical or Important finding is left.
- [ ] Update `STATUS.md`; note new minor findings under "Carry Forward".

---

## To Check Before Approval

- [ ] D6: how `ACCT` and the HTTP `Authorization` header look in the log at each debug level. The statement above comes from reading, not from a run.
- [ ] D3: whether a directory can be set on a clone without a request to the server on every protocol, most of all HTTP, where Milestone 3 found special rules for a session opened without the final `/`.
- [ ] D5: how long each protocol keeps a paused connection before its own timeout ends it.
- [ ] The spec's `lftp_api_poll_fds()` (5.1) is still in no plan. Without it a caller must step on a timer, which matters more once schedules and events exist.
