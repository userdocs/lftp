# Native `lftp` API — Milestone 4 (Jobs, Typed Queues, Scheduling & Events) Implementation Plan

> **Reviewed once (opus/high), findings worked in, approved by the user on 2026-12-22.** Task steps are at brief level; exact test code is written per task.

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Deliver `JobQueueService` (job list and telemetry, kill, suspend, resume, wait, typed queues, `sleep`/`at`/`repeat`) and `ApiEventBus`, through the C++ services and the public C ABI.

**Architecture:** Every unit of API work is a typed *action*: validated parameters plus the session it belongs to. A queue, a schedule or a direct start turns an action into a *job* with an id that is never reused. Job records outlive the work, so a result can still be read after the job has ended. Events go into a bounded ring that callers read with a cursor; nothing calls back into the caller.

**Tech Stack:** C++ (`-fno-exceptions -fno-rtti`), C99 public ABI, GNU Autotools and CMake, `lftp-api-builder:ubuntu-26.04`.

**Spec:** `docs/superpowers/specs/2026-12-17-lftp-native-api-design.md` (sections 5.1, 5.2, 5.3 rows 7 and 9, 7 Milestone 4)

## Decisions Made by the User (2026-12-22)

1. **API queues are separate.** `ApiQueue` in `src/api/` holds typed actions; `QueueFeeder` and `CmdExec` are not changed (D1). The spec (5.1) is changed to match.
2. **Core jobs are read-only for API clients.** Jobs that the command line started in the same process are listed with type, state and progress, without their command line. Changing one is `POLICY_DENIED`.
3. **`log.entry` moves to Milestone 7.** It has the greatest risk of leaking a password, and nothing here needs it.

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

**Decision: `ApiQueue` in `src/api/` holds and starts typed actions itself. `QueueFeeder` and `CmdExec` are not changed.**

What reading the core showed:

- A `QueueFeeder` only works inside a `CmdExec`: `CmdExec::Do()` calls `NextCmd()` and gives the text to the command parser (`src/CmdExec.cc:540-700`).
- When a queue runs empty, `CmdExec::AtFinish()` feeds `cmd:at-queue-finish` to the parser (`src/CmdExec.cc:354-362`). An API queue inside a `CmdExec` would therefore run a command string, which rule 2 of `AGENTS.md` forbids.
- `CmdExec` calls `chdir()` for its local directory (`src/CmdExec.cc:93-112`), which would change the meaning of relative paths for the whole process.
- `QueueFeeder` matches items by command text and by position. Two clients that edit a queue at the same time could delete the wrong item.

Cost: API queues do not show in the command line's `jobs` and `queue` output until a small display hook is added.

### D2. Actions

An action is a tagged C struct at the ABI and a small class inside: `Validate()`, `Label()` and `Start()`.

| Kind | Available in | Work |
| :--- | :--- | :--- |
| `FS_MKDIR`, `FS_RMDIR`, `FS_RM`, `FS_MV`, `FS_MMV`, `FS_LN`, `FS_CHMOD` | Milestone 4 | Starts the `FilesystemService` operation of the same name |
| `SLEEP` | Milestone 4 | Ends after a time |
| transfers and mirrors, torrents | Milestones 5 and 6 | New kinds; the queue, schedule and event code does not change |

- `Validate()` runs every check that needs no connection when the action is accepted, so a bad path is refused at once and not when the queue reaches it. Those checks are part of `StartPathsOp`, `StartScanOp`, `StartMv` and `StartLn` today. Task 2A gives these functions a validate-only mode; the rules that protect files from deletion are never copied.
- `Label()` is text for people (`rm -r "old"`), with passwords masked. It is never parsed.
- The struct is copied when it is accepted. Nothing refers to the caller's memory afterwards.

### D3. Which session and directory an action uses

**Decision: an action remembers the directory that its session had when it was accepted.** The command line's queue does the same (`QueueJob::pwd`). Without this, a `cd` between queuing and starting would make `rm "*"` act somewhere else.

**The directory is the whole `FileAccess::Path`, not its text.** `Path` also holds `is_file`, `url` and `device_prefix_len` (`src/FileAccess.h:76`). An HTTP session opened as `/pub/old` without the final `/` reads relative paths in `/pub` and guards `/pub/old` (`src/api/RemoteFsBackend.cc:128`). With the text alone, `rm x` would delete `/pub/old/x` instead of `/pub/x`, and the guard would be gone.

| Event before the action starts | Result |
| :--- | :--- |
| `cd` | The remembered directory is used. The session's current directory is protected as well |
| Session is verifying (`cd`, login) | The start waits and tries again. Accepting a new action meanwhile is `CONFLICT` |
| Login or anonymous login accepted | Waiting actions and schedules of the session become `CANCELLED`: nothing goes on under the old identity |
| Session closed | The same |
| Context destroyed | Everything is aborted before the services it uses (member order in `ApiContext`) |

What `FilesystemService` needs (Task 2A):

- A start with a given `Path`. `MakeBackend` calls `SetCwd()` on the clone *before* it constructs the backend. `SetCwd()` only assigns, so no protocol sends a request for it; `LocalFsBackend` takes the directory as an argument and checks the policy again in `Resolve`. The session itself is not changed.
- The control character check of `CloneForOperation` (`src/api/SessionSlotService.cc:976`) runs on the remembered path too.
- Targets are checked against both the remembered directory and the session's directory at the time of the start. Otherwise `rm -r b` queued in `/a`, followed by `cd b`, would delete the current directory, which a direct call refuses.

`ApiContext` calls `jobs.ReleaseSession()` wherever it calls `filesystem.ReleaseSession()` with `cancel_running`.

### D4. Jobs, ids and records

- API job ids are `job-<n>` and are never reused. `Job::jobno` cannot be used: `AllocJobno()` takes the highest number plus one (`src/Job.cc`), so a number comes back once its job is gone.
- States: `WAITING` (in a queue, or for a free operation), `RUNNING`, `SUSPENDED`, then exactly one of `DONE`, `FAILED`, `CANCELLED`. A final state never changes.
- A record holds: id, parent id, kind, label, session id, queue or schedule id, state, error, start and end time, `items_ok`, `items_failed`, `bytes_done`, `bytes_total`, `rate_bps`, `eta_sec`, and the operation id for file system actions. Unknown numbers are -1, never 0.
- Finished records stay until released. When the record limit is reached, the oldest finished ones go first; a waiting, running or suspended job is never dropped.
- A schedule keeps the records of its last 10 runs only, so a fast `repeat` cannot push out results that another caller has not read yet.
- Item errors move from the operation into the job record, count toward the record memory in D8, and are read with `lftp_api_job_errors()`.
- An operation that belongs to a job is owned by the job: `lftp_api_fs_op_cancel()` and `lftp_api_fs_op_release()` on it are `CONFLICT`.
- Core jobs of the same process are listed read-only as `core-<jobno>`, with their parent. `api.h` says that these ids can come back for another job, and child jobs without a number have an empty id. This needs a small core change: `Job::all_jobs` is private and `Job` has no type name, so `Job` gets a read-only iterator and a virtual `TypeName()` (Task 3C).

### D5. Kill, suspend, resume, wait

- **Kill** takes effect inside the call: `CANCELLED`. A request already sent may still be applied by the server, as with a cancelled operation.
- **Suspend** takes effect between requests. The service gets a pause flag that skips `Tick()`. `SMTask::Schedule()` still runs the operation's `FileAccess`, so a request in flight goes on, and core sends it again after a lost connection (`net:max-retries` is 1000). Therefore the timeout keeps running while a request is in flight, and its clock stops only when the backend is idle. The answer is still taken (`Settle()`), so a confirmed change is not lost.
- FTP, HTTP, SFTP and FISH close an idle connection after `net:idle` (3 minutes). The next request after a resume connects again, so the job normally goes on.
- Only a `RUNNING` job can be suspended; a `WAITING` one is `CONFLICT` (freeze its queue or remove it). A suspended job keeps its place in the queue's parallel count. It does not count toward the 16 running operations, but resume is `RATE_LIMITED` while 16 others run.
- **Wait** never blocks. The caller steps the context and polls the job or reads its event. `api.h` shows this as an example.
- Killing or suspending a job in its final state is `CONFLICT`; an unknown id is `NOT_FOUND`.

### D6. Events

**Decision: a ring that the caller reads, no callbacks.** A callback could call back into the API in the middle of `SMTask::Schedule()`.

- `lftp_api_events_read(ctx, after_seq, mask, max, ...)` returns copies in order. Sequence numbers start at 1 and are never reused. When events after `after_seq` have already been overwritten, `lost` says how many; progress events that a newer one replaced are not counted. The call also returns the next cursor, so a reader whose mask matches nothing still moves on.
- Recording is off until `lftp_api_events_enable()` is called with a mask. That mask belongs to the context: several readers must enable the union of what they need and filter with the mask of `read`. While it is off, no hook does any work and no ticker runs.
- `job.progress` is sampled at an interval (default 500 ms, 250 to 10 000) and only written when a number changed. At most one progress event per job is kept in the ring: a newer one replaces it, so progress cannot push out state changes.

| Event | Source | Core change |
| :--- | :--- | :--- |
| `job.created`, `job.state_changed`, `job.progress`, `job.completed`, `job.failed` | `JobQueueService` | none |
| `queue.updated` | `ApiQueue` | none |
| `setting.changed` | a `ResClient` whose `Reconfig(name)` stores the name; value and closure are not in the event. A settings batch that fails also reports the changes it takes back | none |
| `session.connected`, `session.disconnected` | the ticker, see below | none |

**Session events** cannot look at the session's own `FileAccess` only. Operations run on clones that take over its idle connection, so the first job would report a false disconnect. A session counts as connected when it, its idle worker or one of its running operations is connected *and logged in*; `IsConnected()` is already non-zero while a connection is being made, so Task 6 determines the level per protocol. Connections shorter than one tick can be missed, and `api.h` says so.

`log.entry` is not part of this milestone. Notes for Milestone 7: core masks `PASS` (`src/ftpclass.cc:3406`), but HTTP writes its request headers to the log as they are sent (`src/Http.cc:329`), and by reading `ACCT` is not masked either. The filter must fail closed: lines that a protocol sends are reduced to their first word unless they match a list of harmless commands.

### D7. Schedules

- `at` takes seconds since the epoch and follows the wall clock. A time in the past starts at once. `repeat` takes a delay in milliseconds and uses the monotonic clock, so a clock change cannot cause a burst of runs.
- `repeat` takes a maximum count (0: no limit) and a stop rule: never, on success (`--until-ok`) or on failure (`--while-ok`).
- Runs of one schedule never overlap: the delay counts from the end of the last run, as in `SleepJob`.
- The smallest delay is 100 ms, so a schedule cannot fill the event loop.
- A run that was killed ends the schedule. A run that meets the operation limit waits and counts as one run.
- Deleting a queue or schedule cancels what is waiting; a job that is already running goes on.
- **Waking up:** `jobs.Tick()` is not a task, so a caller that sleeps in `SMTask::Block()` would miss a deadline. After `Schedule()`, `Step()` passes the time to the next deadline (schedule, `SLEEP`, retry, operation timeout, progress sample) to `SMTask::Timeout()`.
- `SleepJob` is not used. It runs command text through a `CmdExec` (`src/SleepJob.cc:75-90`), and in modular builds it is in a separate module.

### D8. Limits (per context)

| Limit | Default | Error |
| :--- | :--- | :--- |
| Queues | 64 | `RATE_LIMITED` |
| Waiting items over all queues | 10 000 | `RATE_LIMITED` |
| Running and suspended jobs, `SLEEP` included | 256 | `RATE_LIMITED`; queues and schedules wait |
| Jobs of one queue at the same time | 1 (1 to 16) | `INVALID_ARGUMENT` |
| Schedules | 256 | `RATE_LIMITED` |
| Finished job records | 1 000, and 16 MiB with their item errors | the oldest go |
| Memory for accepted action parameters | 16 MiB | `PAYLOAD_TOO_LARGE` |
| Event ring | 4 096 events and 4 MiB | the oldest go, counted in `lost` |

The limits on running operations and result memory from Milestone 3 still apply. A queue that meets the operation limit waits and tries again; it does not fail the item. The job releases its operation after moving the item errors into its record.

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
| `src/api/ApiObservers.{h,cc}` | Setting and session sources for events |
| `tests/api-jobs.cc` | All service tests of this milestone |
| `tests/api-c-abi.cc` | C ABI tests |

`ApiContext::Step()` order: `SMTask::Schedule()`, `sessions.TickVerifications()`, `filesystem.TickOperations()`, `jobs.Tick()`, `events.Tick()`, `CollectGarbage()`. In `ApiContext`, `events` is declared before every service that writes to it and `jobs` after `filesystem`, so that jobs are destroyed first.

---

## Tasks

### Task 1: `ApiEventBus` and the `api-jobs` test program

**Files:** create `ApiEventBus.{h,cc}`, `tests/api-jobs.cc`; change the build lists and `tools/dev/cmake-gate.sh` (totals).

- [x] Tests first: order and sequence numbers; overwriting with the right `lost`; a cursor from the future; mask; memory limit with long texts; progress replacement; nothing stored while disabled.
- [x] Implement `Enable`, `Disable`, `Publish`, `Read`.
- [x] Gates: all. Commit.

### Task 2A: A given directory and validate-only in `FilesystemService`

**Files:** change `FilesystemService.{h,cc}`, `SessionSlotService.{h,cc}`; tests in `tests/api-fs-local.cc` and `tests/api-fs-remote.cc`.

- [x] Tests first: a start with a remembered directory after `cd`, on `file:`, FTP, SFTP, FISH and HTTP; the session's own directory is not changed.
- [x] Tests first: an HTTP session opened as `/pub/old` without the final `/`, then `cd`: `rm x` acts on `/pub/x`, and `/pub/old` is still refused.
- [x] Tests first: `rm -r b` accepted in `/a`, then `cd b`: refused. A control character in the remembered path: refused.
- [x] Tests first: validate-only gives the same answer as a real start for every bad operand in the existing tables, and creates no operation, clone or connection.
- [x] Implement both. Gates: all. Review with opus/high: this decides what is deleted. Commit.

### Task 2B: Pause and owned operations

**Files:** change `FilesystemService.{h,cc}`, `FsOperation.{h,cc}`; tests as in Task 2A.

- [x] Tests first: a paused `rm -r` deletes nothing more and goes on after resume; a change confirmed during the pause is counted; cancel while paused.
- [x] Tests first: the connection drops while a paused change is in flight: the timeout still ends it. The clock stands still once the backend is idle.
- [x] Tests first: 16 paused operations do not block a new one; resume with 16 running is `RATE_LIMITED`; cancel and release of an owned operation from outside are `CONFLICT`.
- [x] Implement `PauseOperation`, `ResumeOperation` and the owner mark. Gates: all. Review with opus/high. Commit.

### Task 3A: Actions

**Files:** create `ApiAction.{h,cc}`.

- [x] Tests first: each kind is validated, copied and started; labels hold no password and no raw control characters; parameter memory is counted and given back.
- [x] Implement the action classes. Gates: all. Commit.

### Task 3B: Jobs and their events

**Files:** create `JobQueueService.{h,cc}`; change `ApiContext.{h,cc}`.

- [x] Tests first: each kind from start to `DONE`, `FAILED` and `CANCELLED`; ids are not reused; record count and record memory; the limit on active jobs; kill, suspend and resume in every state; login and close cancel; a start waits for a verifying session.
- [x] Implement `StartJob`, `GetJob`, `ListJobs`, `GetJobErrors`, `KillJob`, `SuspendJob`, `ResumeJob`, `ReleaseJob`, `Tick`, `ReleaseSession`.
- [x] Publish the `job.*` events; pass the next deadline to `SMTask::Timeout()`.
- [x] Gates: all. Commit.

### Task 3C: Listing core jobs

**Files:** change `src/Job.h`, `src/Job.cc` and the job classes that get a type name; `JobQueueService.{h,cc}`.

- [x] Tests first: a core job and its child are listed with type, parent and progress and without their command line; every change is `POLICY_DENIED`; the output of the command line's `jobs` is unchanged.
- [x] Implement the iterator and `TypeName()`. Name every class touched in the report.
- [x] Gates: all. Commit.

### Task 4: Queues

**Files:** create `ApiQueue.{h,cc}`; change `JobQueueService.{h,cc}`.

- [x] Tests first: order; insert at a position; move and delete by item id, also for the item that starts in the same step; freeze lets running jobs finish; parallel count; a failed item does not stop the queue; `cd` after queuing; the operation limit makes a queue wait.
- [x] Implement `CreateQueue`, `DeleteQueue`, `ListQueues`, `ListItems`, `AddItem`, `MoveItem`, `DeleteItem`, `FreezeQueue`, `StartQueue`, `SetParallel`.
- [x] Publish `queue.updated`.
- [x] Gates: all. Commit.

### Task 5: `sleep`, `at` and `repeat`

**Files:** create `ApiSchedule.{h,cc}`; change `JobQueueService.{h,cc}`.

- [x] Tests first, with an injected clock: past and future times; the wall clock set forward and back; repeat count and both stop rules; no overlap; the smallest delay; delete while a run is going on; login and close cancel; policy checked again at each run; a killed run ends the schedule; only the last 10 records are kept; a loop that blocks in `SMTask::Block()` wakes up in time.
- [x] Implement `CreateSchedule`, `DeleteSchedule`, `ListSchedules`.
- [x] Gates: all. Commit.

### Task 6: Setting and session events

**Files:** create `ApiObservers.{h,cc}`.

- [x] Tests first: a change through the API and through `ResMgr::Set`; a secret setting shows its name only; `Reconfig` with a null name; connect, a failed login and disconnect on the FTP and HTTP mocks; no false disconnect when an operation takes over the connection; nothing runs while events are off.
- [x] Implement the two observers.
- [x] Gates: all. Commit.

### Task 7A: C ABI — jobs and actions

**Files:** change `include/lftp/api.h`, `ApiContext.{h,cc}`, `tests/api-c-abi.cc`.

- [x] Functions: `lftp_api_job_start`, `_get`, `_list`, `_errors`, `_kill`, `_suspend`, `_resume`, `_release`, and the `_free` functions.
- [x] Tests first: null arguments, zeroed outputs, sealing, ownership, an unknown action kind, the C99 build of `api.h`.
- [x] Gates: all. Commit.

### Task 7B: C ABI — queues, schedules and events

**Files:** as in Task 7A.

- [x] Functions: `lftp_api_queue_*` (create, delete, list, items, add, move, remove, freeze, start, set_parallel), `lftp_api_schedule_*` (create, delete, list), `lftp_api_events_*` (enable, disable, read).
- [x] Split into two dispatches (queues; schedules and events), as `CLAUDE.md` asks for more than ten functions. One review covers both.
- [x] Gates: all. Commit.

### Task 8: Milestone verification

- [ ] All gates in one run by the controller.
- [ ] Milestone review (opus/high) with the points under "Review Focus"; fix rounds until no Critical or Important finding is left.
- [ ] Update `STATUS.md`; note new minor findings under "Carry Forward".

---

## Changes Made During the Work

Where these differ from the design decisions above, these and the comments in `api.h` hold. The rulings with their reasons are in the ledger of this plan.

- **D4, D8 (records):** at the global limits, ended records go in this order: jobs cancelled before they started, runs of schedules, the rest; oldest first in each group. The newest never-started record and the newest run always stay.
- **D6 (events):** besides `job.progress`, only the last `setting.changed` of each setting stays in the ring. An hftp session with a user name may never be reported as connected.
- **D8 (limits):** at 256 schedules a new one replaces the schedule that ended first; `RATE_LIMITED` only while none has ended. The 256 jobs that have not ended include direct jobs that wait, but not queue items that wait.
- **D8 (turns):** at the limit of jobs a due schedule makes at most one run per turn, taking turns with the queues.
- **Task 2A:** validate-only creates no operation, id or connection, but makes a temporary clone object.

## Carry Forward

- The spec's `lftp_api_poll_fds()` (5.1) is not in this milestone. It needs access to core's private poll sets (`SMTask::block`, `PollVec`). Plan it with Milestone 7; until then a caller steps the context on a timer.
- Not determined by the review: how each server behaves when core sends a change a second time after a lost connection, and the takeover of an FTP connection between a paused operation and another session (`src/ftpclass.cc:1187`). Task 2B looks at the second one.
