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
#include "api/ApiStatus.h"
#include "api/FilesystemService.h"
#include "api/SessionSlotService.h"
#include "Ref.h"
#include "xarray.h"
#include "xlist.h"
#include "xmap.h"
#include "xstring.h"

namespace lftp_api {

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
// The service never seals the policy; a caller that wants "starting a job
// seals" seals before StartJob().
//
// The jobs of the command line in the same process are listed read-only, after
// the API's own, with the id "core-<jobno>"; the shell itself is left out. A
// number can come back for another job. A job without one has an empty id, and a
// parent without one gives an empty parent_id. They have no events, and nothing
// of them is kept between calls. A failed torrent has exit code 0 and is listed
// as done.
//
// Requests in flight: a suspended job holds no place among the running
// operations, though its last request may still be unanswered. Suspending in a
// loop does not raise their number without bound: every such job holds its
// operation, and there are at most 64 held ones per context (and at most
// Limits::live_jobs jobs that have not ended).
class JobQueueService {
public:
   struct Limits {
      int live_jobs;             // running, suspended and directly started waiting jobs
      long long param_bytes;     // the parameters of the actions of jobs that have not ended
      int finished_records;
      long long record_bytes;    // of the finished records with their item errors
      Limits() : live_jobs(256), param_bytes(16LL * 1024 * 1024), finished_records(1000),
                 record_bytes(16LL * 1024 * 1024) {}
   };

private:
   struct Rec;

   FilesystemService &fs;
   SessionSlotService &sessions;
   ApiEventBus &events;
   ApiClock real_clock;
   const ApiClock &clock;
   const Limits limits;

   unsigned long last_id;                 // ids are never reused
   long progress_ms;
   int live_jobs;                         // records that have not ended
   int finished_jobs;
   long long param_bytes, finished_bytes;
   xmap<Rec *> by_id;
   xlist_head<Rec> all;                   // every record, in order of creation
   // A record is in at most one of these. A suspended job stays in `active`; a
   // waiting job that is not in `pending` is held back and is not tried.
   xlist_head<Rec> pending;               // waiting, in order of creation
   xlist_head<Rec> active;                // running and suspended
   xlist_head<Rec> finished;              // in order of their end

   JobQueueService(const JobQueueService &);
   JobQueueService &operator=(const JobQueueService &);

   Rec *Find(const char *id, ApiStatus *st) const;
   // A new WAITING record, not yet in `pending`; takes the action.
   Rec *Add(Ref<ApiAction> &action, const char *queue_id, const char *schedule_id);
   // Starts a pending job if it can. False: no room for its operation now.
   bool Start(Rec *r);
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
   // Drops the oldest finished records over the limits.
   void Trim();
   void SetState(Rec *r, lftp_api_job_state_t state);
   void Publish(ApiEventType type, const Rec *r, const char *text);
   void SampleProgress(long long now);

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
   // job. `a` may refer to *out.
   ApiStatus StartJob(const lftp_api_action_t *a, ApiJobInfo *out);
   ApiStatus GetJob(const char *id, ApiJobInfo *out) const;
   // The API's jobs in order of creation, then the command line's, newest first;
   // max_count 0: up to 1000, at most 10 000.
   ApiStatus ListJobs(long offset, long max_count, xarray_p<ApiJobInfo> &out) const;
   ApiStatus GetJobErrors(const char *id, xarray_p<ApiFsItemError> &out) const;
   // A job that has ended (also in a way not seen yet) is CONFLICT. A job of the
   // command line, in any state, is POLICY_DENIED, here and in the next three.
   ApiStatus KillJob(const char *id);
   ApiStatus SuspendJob(const char *id);        // RUNNING only
   ApiStatus ResumeJob(const char *id);         // SUSPENDED only; RATE_LIMITED: still suspended
   ApiStatus ReleaseJob(const char *id);        // final only
   // 250 to 10 000, default 500; active jobs are sampled at most `ms` from now on.
   ApiStatus SetProgressInterval(long ms);
   void Tick();
   // The session logged in (again) or was closed: its jobs that have not ended
   // are CANCELLED; those whose operation is over keep that result. The only
   // thing that keeps a job from running under a new identity.
   void ReleaseSession(const char *session_id);
   // Milliseconds until Tick() has something to do without any other event; -1: none.
   long NextWaitMs() const;
};

} // namespace lftp_api

#endif // API_JOB_QUEUE_SERVICE_H
