/*
 * lftp - file transfer program
 *
 * Copyright (c) 2026 by lftp contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef API_JOB_QUEUE_SERVICE_H
#define API_JOB_QUEUE_SERVICE_H

#include "lftp/api.h"
#include "api/ApiAction.h"
#include "api/ApiClock.h"
#include "api/ApiEventBus.h"
#include "api/ApiQueue.h"
#include "api/ApiSchedule.h"
#include "api/ApiStatus.h"
#include "api/FilesystemService.h"
#include "api/SessionSlotService.h"
#include "Ref.h"
#include "xarray.h"
#include "xlist.h"
#include "xmap.h"
#include "xstring.h"

namespace lftp_api {

struct ApiJobRec;

// A copy of one job record. Unknown numbers and times are -1, never 0.
// Of a job of the command line (`core`) only the type, which is also its label,
// the ids, the state and, for a job that moves data, the bytes and the rate are
// known.
struct ApiJobInfo {
   xstring_c id, parent_id, type, label, session_id, queue_id, schedule_id, op_id;
   lftp_api_action_kind_t kind;
   lftp_api_job_state_t state;
   lftp_api_err_t error_code;
   xstring_c error_message;
   long long created_ms, start_ms, end_ms;       // wall clock
   long long items_ok, items_failed, bytes_done, bytes_total, rate_bps, eta_sec;
   bool core;                                    // a job of the command line, read only
   ApiJobInfo();
   ApiJobInfo(const ApiJobInfo &other);
   ApiJobInfo &operator=(const ApiJobInfo &other);
};

// Jobs (design D4, D5): an accepted action with an id, a state and a record.
// Tick() (once per step, after FilesystemService::TickOperations()) takes the
// results of ended operations, starts waiting jobs and samples progress.
// Nothing here blocks.
//
// A queue item is a job: it has its record, WAITING and with the queue's id,
// from AddItem() on. Only Tick() starts it: a queue that is not frozen starts its
// items in order while fewer than `parallel` of its jobs run or are suspended
// and Limits::live_jobs allows. A head whose session is being verified holds back
// its queue only; while there is no room for an operation, no file system job
// starts. The queues and the direct waiting jobs take turns, the one that started
// a job longest ago first.
//
// A schedule (design D7) keeps the action it was made with and makes a job from
// it for every run, so that every check runs again at each run. A run is a direct
// job. A due schedule makes it in a turn of the direct jobs, at most one run per
// turn, so that at Limits::live_jobs, where the schedule stays due, the schedules
// and the queues get the free places in turn. Runs never overlap. A CANCELLED run
// ends the schedule, but a run whose operation is over keeps its result when it
// is killed: only DeleteSchedule() stops a schedule reliably. A schedule that has
// ended stays until it is deleted or its place is needed. Of its finished records
// the newest ApiSchedule::KEPT_RUNS stay.
//
// The service never seals the policy; a caller that wants "starting a job
// seals" seals before StartJob().
//
// The jobs of the command line in the same process are listed read-only, after
// the API's own, with the id "core-<jobno>"; the shell itself is left out. A
// number can come back for another job. A job without one has an empty id, and a
// parent without one gives an empty parent_id. They have no events, and nothing
// of them is kept between calls. A failed torrent and a shell command ended by a
// signal have exit code 0 and are listed as done. A finished "cmd" or "queue" is
// listed as running until core removes it.
//
// Requests in flight: a suspended job holds no place among the running
// operations, though its last request may still be unanswered. Suspending in a
// loop does not raise their number without bound: every such job holds its
// operation, and there are at most 64 held ones per context (and at most
// Limits::live_jobs jobs that run or are suspended).
class JobQueueService {
public:
   // The interval of progress events in milliseconds.
   enum { PROGRESS_MIN_MS = 250, PROGRESS_DEFAULT_MS = 500, PROGRESS_MAX_MS = 10000 };
   struct Limits {
      int live_jobs;             // running, suspended and directly started waiting jobs
      long long param_bytes;     // the parameters of the actions of jobs and schedules not ended
      int finished_records;
      long long record_bytes;    // of the finished records with their item errors
      int queues;
      long queue_items;          // waiting, over all queues
      int schedules;             // the ended ones too
      Limits() : live_jobs(256), param_bytes(16LL * 1024 * 1024), finished_records(1000),
                 record_bytes(16LL * 1024 * 1024), queues(64), queue_items(10000), schedules(256) {}
   };

private:
   typedef ApiJobRec Rec;
   enum StartResult { START_TAKEN, START_NO_ROOM, START_VERIFYING };

   FilesystemService &fs;
   SessionSlotService &sessions;
   ApiEventBus &events;
   ApiClock real_clock;
   const ApiClock &clock;
   const Limits limits;

   unsigned long last_id;                 // ids are never reused
   long progress_ms;
   int live_jobs;                         // running, suspended and direct waiting jobs
   int finished_jobs;
   long long param_bytes, finished_bytes;
   xmap<Rec *> by_id;
   xlist_head<Rec> all;                   // every record, in order of creation
   // A record is in at most one of these. A suspended job stays in `active`; a
   // waiting job that is not in `pending` is held back and is not tried.
   xlist_head<Rec> pending;               // waiting, in order of creation
   xlist_head<Rec> active;                // running and suspended
   // Each in order of their end, and in this order the first to go: jobs
   // cancelled before they started, the other runs of schedules, the rest.
   xlist_head<Rec> unstarted;
   xlist_head<Rec> scheduled;
   xlist_head<Rec> finished;

   unsigned long last_queue_id;           // ids are never reused
   long queued;                           // waiting items over all queues
   bool more_to_start;                    // the last Tick() stopped at its bound
   RefArray<ApiQueue> queues;             // in order of creation
   ApiQueue direct;                       // the turn of the direct jobs
   xlist_head<ApiQueue> turns;

   unsigned long last_schedule_id;        // ids are never reused
   RefArray<ApiSchedule> schedules;       // in order of creation
   // A schedule without a run that goes on is in one of these.
   xlist_head<ApiSchedule> idle;          // the one that has been so longest is first
   xlist_head<ApiSchedule> ended;         // in order of their end

   JobQueueService(const JobQueueService &);
   JobQueueService &operator=(const JobQueueService &);

   Rec *Find(const char *id, ApiStatus *st) const;
   // A new WAITING record, not yet in `pending` or in the queue's items, with a
   // share of the action. queue 0: a direct job, which counts as active from now
   // on; so does a schedule's run.
   Rec *Add(const ApiActionRef &action, ApiQueue *queue, ApiSchedule *schedule);
   // Starts a waiting job if it can. START_TAKEN: it is running or has ended.
   StartResult Start(Rec *r);
   bool FsJobPending() const;
   void Running(Rec *r);
   // Takes the numbers and new item errors of the job's operation and returns it.
   ApiFsOperation Refresh(Rec *r);
   void TakeErrors(Rec *r);
   // Ends the job if its operation or time is over in a way not taken yet.
   bool Collect(Rec *r);
   void Cancel(Rec *r);
   // To a final state. It never calls Trim(): it runs inside walks over the record
   // lists, and its callers go on using records, so none may be deleted under them.
   // Every call that ends jobs trims once, when it is done with them.
   void End(Rec *r, lftp_api_job_state_t state, const ApiStatus &st);
   void Delete(Rec *r);
   // Drops finished records over the limits: in the order of the three lists, in
   // each the oldest first. The newest of `unstarted` and of `finished` stay, and
   // one record always does.
   void Trim();
   void SetState(Rec *r, lftp_api_job_state_t state);
   void Publish(ApiEventType type, const Rec *r, const char *text);
   void SampleProgress(long long now);

   int FindQueueAt(const char *queue_id, ApiStatus *st, const char *field) const;    // -1: none
   ApiQueue *FindQueue(const char *queue_id, ApiStatus *st, const char *field = "queue_id") const;
   Rec *FindItem(const char *job_id, ApiStatus *st) const;   // one that waits in a queue
   void PublishQueue(const ApiQueue &q, const char *text);
   // One turn of Tick(): the direct jobs make at most one run of a schedule and
   // start one job of theirs from *next on, a queue starts its head. false: the
   // turn was not used. *room turns false with the first refusal of an operation.
   bool StartDirect(xlist<Rec> **next, bool *room);
   bool StartHead(ApiQueue &q, bool *room);
   void StartWaiting();

   int FindScheduleAt(const char *id, ApiStatus *st) const;     // -1: none
   void GetScheduleInfo(const ApiSchedule &s, ApiScheduleInfo *out) const;
   // Takes a finished record from its schedule's list.
   void LeaveSchedule(Rec *r);
   // Deletes the schedule; its records and its run no longer belong to it.
   void RemoveSchedule(int at);
   void EndSchedule(ApiSchedule &s);
   void RunEnded(ApiSchedule &s, lftp_api_job_state_t state);
   // A job for the due schedule that has waited longest, in `pending`; 0: none is
   // due, or there is no place.
   Rec *MakeRun();

public:
   // All references are kept. clock 0: the real clock.
   JobQueueService(FilesystemService &filesystem, SessionSlotService &sess, ApiEventBus &bus,
                   const ApiClock *time = 0, const Limits &lim = Limits());
   // Cancels and drops the operations of the jobs; publishes nothing.
   ~JobQueueService();

   // Accepts `a` as a job and starts it at once where it can: the job is then
   // RUNNING or already final, else WAITING: there is no room, its session is being
   // verified, or older file system jobs are still waiting, which it does not
   // overtake (a SLEEP starts at once). A refusal (those of
   // ApiAction::Create(); RATE_LIMITED and PAYLOAD_TOO_LARGE for Limits) makes no
   // job. `a` may refer to *out. It does not look at queues or schedules: a place
   // that the client itself frees between two steps can go to this job although a
   // queue's head or a due schedule waits for one.
   ApiStatus StartJob(const lftp_api_action_t *a, ApiJobInfo *out);
   ApiStatus GetJob(const char *id, ApiJobInfo *out) const;
   // The API's jobs in order of creation, then the command line's in the core's
   // own order, which it changes; max_count 0: up to 1000, above 10 000: 10 000.
   ApiStatus ListJobs(long offset, long max_count, xarray_p<ApiJobInfo> &out) const;
   ApiStatus GetJobErrors(const char *id, xarray_p<ApiFsItemError> &out) const;
   // A job that has ended (also in a way not seen yet) is CONFLICT. A job of the
   // command line, in any state, is POLICY_DENIED, here and in the next three.
   ApiStatus KillJob(const char *id);
   ApiStatus SuspendJob(const char *id);        // RUNNING only
   ApiStatus ResumeJob(const char *id);         // SUSPENDED only; RATE_LIMITED: still suspended
   ApiStatus ReleaseJob(const char *id);        // final only

   // Queues. An unknown queue or item is NOT_FOUND. `name` (may be null) is at
   // most 256 bytes without control characters and need not be unique; parallel
   // is 1 to 16, 0 is 1. Limits::queues is RATE_LIMITED.
   ApiStatus CreateQueue(const char *name, int parallel, bool frozen, ApiQueueInfo *out);
   // Waiting items become CANCELLED; running and suspended ones go on and keep
   // the id as text.
   ApiStatus DeleteQueue(const char *queue_id);
   ApiStatus GetQueue(const char *queue_id, ApiQueueInfo *out) const;
   ApiStatus ListQueues(xarray_p<ApiQueueInfo> &out) const;     // in order of creation
   // The waiting items in order; max_count as in ListJobs().
   ApiStatus ListItems(const char *queue_id, long offset, long max_count, xarray_p<ApiJobInfo> &out) const;
   // As StartJob(), but the job only waits: `position` counts from 0, -1 or past
   // the end is the end. RATE_LIMITED: Limits::queue_items.
   ApiStatus AddItem(const char *queue_id, const lftp_api_action_t *a, long position, ApiJobInfo *out);
   // A job that does not wait in a queue is CONFLICT, here and in DeleteItem().
   // to_queue_id 0 or "": the same queue. `position` is the one it has afterwards.
   ApiStatus MoveItem(const char *job_id, const char *to_queue_id, long position);
   ApiStatus DeleteItem(const char *job_id);    // CANCELLED; the record stays
   ApiStatus FreezeQueue(const char *queue_id);     // running jobs go on
   ApiStatus StartQueue(const char *queue_id);      // undoes the freeze
   ApiStatus SetParallel(const char *queue_id, int n);      // stops nothing
   // Schedules, "sched-<n>". An unknown one is NOT_FOUND. The action is refused
   // as by StartJob() and the parameters by ApiSchedule::Check(); nothing starts
   // before the next Tick(). Limits::schedules is RATE_LIMITED when none has
   // ended, Limits::param_bytes PAYLOAD_TOO_LARGE. `a` and `p` may refer to *out.
   ApiStatus CreateSchedule(const lftp_api_action_t *a, const ApiScheduleParams &p, ApiScheduleInfo *out);
   // Starts nothing more; a waiting run is CANCELLED, one that has started goes
   // on and keeps the id as text. The only sure way to stop a schedule.
   ApiStatus DeleteSchedule(const char *id);
   ApiStatus GetSchedule(const char *id, ApiScheduleInfo *out) const;
   ApiStatus ListSchedules(xarray_p<ApiScheduleInfo> &out) const;    // in order of creation
   // 250 to 10 000, default 500; active jobs are sampled at most `ms` from now on.
   ApiStatus SetProgressInterval(long ms);
   void Tick();
   // The session logged in (again) or was closed: its jobs that have not ended
   // are CANCELLED; those whose operation is over keep that result. Its schedules
   // end. The only thing that keeps a job from running under a new identity.
   void ReleaseSession(const char *session_id);
   // Milliseconds until Tick() has something to do without any other event; -1: none.
   long NextWaitMs() const;
};

} // namespace lftp_api

#endif // API_JOB_QUEUE_SERVICE_H
