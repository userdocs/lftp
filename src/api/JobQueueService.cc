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

#include <config.h>
#include <string.h>
#include "api/JobQueueService.h"
#include "api/ApiText.h"
#include "api/JobRec.h"
#include "CmdExec.h"
#include "Job.h"

namespace lftp_api {

// How often a waiting job is tried again when nothing else wakes the caller.
static const long retry_ms = 100;
static const long default_jobs_per_call = 1000;
static const long max_jobs_per_call = 10000;
static const int max_taken_errors = 1000;      // an operation stores no more
static const int max_starts_per_tick = 64;     // items can end as fast as they start

ApiJobInfo::ApiJobInfo()
   : kind(), state(LFTP_API_JOB_WAITING), error_code(LFTP_API_OK),
     created_ms(-1), start_ms(-1), end_ms(-1), items_ok(-1), items_failed(-1), bytes_done(-1), bytes_total(-1),
     rate_bps(-1), eta_sec(-1), core(false)
{
}

ApiJobInfo::ApiJobInfo(const ApiJobInfo &other)
   : kind(), state(LFTP_API_JOB_WAITING), error_code(LFTP_API_OK),
     created_ms(-1), start_ms(-1), end_ms(-1), items_ok(-1), items_failed(-1), bytes_done(-1), bytes_total(-1),
     rate_bps(-1), eta_sec(-1), core(false)
{
   *this = other;
}

ApiJobInfo &ApiJobInfo::operator=(const ApiJobInfo &other)
{
   if(this == &other)
      return *this;
   id.set(api_nz(other.id.get()));
   parent_id.set(api_nz(other.parent_id.get()));
   type.set(api_nz(other.type.get()));
   label.set(api_nz(other.label.get()));
   session_id.set(api_nz(other.session_id.get()));
   queue_id.set(api_nz(other.queue_id.get()));
   schedule_id.set(api_nz(other.schedule_id.get()));
   op_id.set(api_nz(other.op_id.get()));
   kind = other.kind;
   state = other.state;
   error_code = other.error_code;
   error_message.set(api_nz(other.error_message.get()));
   created_ms = other.created_ms;
   start_ms = other.start_ms;
   end_ms = other.end_ms;
   items_ok = other.items_ok;
   items_failed = other.items_failed;
   bytes_done = other.bytes_done;
   bytes_total = other.bytes_total;
   rate_bps = other.rate_bps;
   eta_sec = other.eta_sec;
   core = other.core;
   return *this;
}

static void copy_error(const ApiFsItemError &src, ApiFsItemError &dst)
{
   dst.path.set(src.path);
   dst.code = src.code;
   dst.message.set(src.message);
   dst.sys_errno = src.sys_errno;
}

const char *api_action_type_name(lftp_api_action_kind_t kind)
{
   switch(kind) {
   case LFTP_API_ACTION_FS_MKDIR: return "fs.mkdir";
   case LFTP_API_ACTION_FS_RMDIR: return "fs.rmdir";
   case LFTP_API_ACTION_FS_RM: return "fs.rm";
   case LFTP_API_ACTION_FS_MV: return "fs.mv";
   case LFTP_API_ACTION_FS_MMV: return "fs.mmv";
   case LFTP_API_ACTION_FS_LN: return "fs.ln";
   case LFTP_API_ACTION_FS_CHMOD: return "fs.chmod";
   case LFTP_API_ACTION_SLEEP: return "sleep";
   }
   return "";
}

static const char *state_name(lftp_api_job_state_t state)
{
   switch(state) {
   case LFTP_API_JOB_WAITING: return "waiting";
   case LFTP_API_JOB_RUNNING: return "running";
   case LFTP_API_JOB_SUSPENDED: return "suspended";
   case LFTP_API_JOB_DONE: return "done";
   case LFTP_API_JOB_FAILED: return "failed";
   case LFTP_API_JOB_CANCELLED: return "cancelled";
   }
   return "";
}

// ---- Jobs of the command line: read only (nothing of them is kept) ----------
//
// Of such a job only its type, numbers and state are read: its command line,
// status text, URL and session can hold a password or a file name.

// The walk of Job::NextJob() without the shell itself, which `jobs` does not
// list either.
static Job *next_core_job(const Job *prev)
{
   Job *j = Job::NextJob(prev);
   if(j && j == CmdExec::top.get_non_const())
      j = Job::NextJob(j);
   return j;
}

// Empty for no job, for one without a number and for the shell.
static void core_id(const Job *j, xstring &id)
{
   id.set("");
   if(j && j->jobno >= 0 && j != CmdExec::top.get_non_const())
      id.setf("core-%d", j->jobno);
}

// The job with the id, or 0. Good only until the next scheduling.
static Job *find_core_job(const char *id)
{
   // the API's own ids, which are polled, do not walk the list
   if(!api_has(id) || strncmp(id, "core-", 5) != 0)
      return 0;
   xstring text;
   for(Job *j = next_core_job(0); j; j = next_core_job(j)) {
      core_id(j, text);
      if(!strcmp(text, id))
         return j;
   }
   return 0;
}

// The types whose GetBytesCount() and GetTransferRate() say something; the
// other classes only add up what they wait for.
static bool moves_data(const char *type)
{
   static const char *const types[] = { "cat", "copy", "get", "mget", "mirror", "pget" };
   for(size_t i = 0; i < sizeof(types) / sizeof(types[0]); i++) {
      if(!strcmp(type, types[i]))
         return true;
   }
   return false;
}

// Calls each function of the job at most once. Some of them change its state a
// little or ask to be woken, as they do for `jobs`.
static void core_info(Job *j, ApiJobInfo *out)
{
   *out = ApiJobInfo();
   out->core = true;
   const char *type = j->TypeName();
   xstring id;
   core_id(j, id);
   out->id.set(id);
   core_id(j->parent, id);
   out->parent_id.set(id);
   out->type.set(type);
   out->label.set(type);
   out->session_id.set("");
   out->queue_id.set("");
   out->schedule_id.set("");
   out->op_id.set("");
   out->error_message.set("");

   // CmdExec::Done() can open /dev/tty: a command list is never asked.
   const bool commands = !strcmp(type, "cmd") || !strcmp(type, "queue");
   if(!commands && j->Done()) {
      // a torrent that failed says 0 here
      const int code = j->ExitCode();
      out->state = code ? LFTP_API_JOB_FAILED : LFTP_API_JOB_DONE;
      if(code) {
         out->error_code = LFTP_API_ERR_INTERNAL;
         id.setf("exit code %d", code);
         out->error_message.set(id);
      }
   } else {
      out->state = j->IsSuspended() ? LFTP_API_JOB_SUSPENDED : LFTP_API_JOB_RUNNING;
   }

   if(moves_data(type)) {
      const long long bytes = j->GetBytesCount();
      const double rate = j->GetTransferRate();
      if(bytes >= 0)
         out->bytes_done = bytes;
      if(rate >= 0 && rate < 1e18)
         out->rate_bps = static_cast<long long>(rate);
   }
}

JobQueueService::JobQueueService(FilesystemService &filesystem, SessionSlotService &sess, ApiEventBus &bus,
                                 const ApiClock *time, const Limits &lim)
   : fs(filesystem), sessions(sess), events(bus), clock(time ? *time : real_clock), limits(lim), last_id(0),
     progress_ms(PROGRESS_DEFAULT_MS), live_jobs(0), finished_jobs(0), param_bytes(0), finished_bytes(0),
     last_queue_id(0), queued(0), more_to_start(false), last_schedule_id(0)
{
   turns.add_tail(direct.turn);
}

JobQueueService::~JobQueueService()
{
   xlist_for_each_safe(Rec, all, node, r, next) {
      if(!r->IsFinal() && api_has(r->info.op_id)) {
         (void)fs.CancelOwnedOperation(r->info.op_id);
         (void)fs.ReleaseOwnedOperation(r->info.op_id);
      }
      Delete(r);
   }
}

JobQueueService::Rec *JobQueueService::Find(const char *id, ApiStatus *st) const
{
   if(!api_has(id)) {
      *st = api_bad_arg("job id is required", "job_id");
      return 0;
   }
   Rec *r = by_id.lookup(id);
   if(!r && find_core_job(id))
      *st = ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "a job of the command line is read only", "job_id");
   else if(!r)
      *st = ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such job", "job_id");
   return r;
}

static ApiStatus wrong_state(const char *why)
{
   return ApiStatus::Error(LFTP_API_ERR_CONFLICT, why, "job_id");
}

void JobQueueService::Publish(ApiEventType type, const Rec *r, const char *text)
{
   if(!events.Wants(type))
      return;
   ApiEvent e;
   e.type = type;
   e.subject_id.set(r->info.id);
   e.text.set(text);
   const ApiJobInfo &i = r->info;
   e.bytes_done = i.bytes_done;
   e.bytes_total = i.bytes_total;
   e.rate_bps = i.rate_bps;
   e.eta_sec = i.eta_sec;
   e.items_done = i.items_ok < 0 ? -1 : i.items_ok + i.items_failed;
   events.Publish(e);
}

void JobQueueService::SetState(Rec *r, lftp_api_job_state_t state)
{
   r->info.state = state;
   Publish(API_EVENT_JOB_STATE_CHANGED, r, state_name(state));
}

JobQueueService::Rec *JobQueueService::Add(const ApiActionRef &action, ApiQueue *queue, ApiSchedule *schedule)
{
   Rec *r = new Rec;
   r->action.Share(action);
   ApiJobInfo &i = r->info;
   xstring id;
   id.setf("job-%lu", ++last_id);
   i.id.set(id);
   i.parent_id.set("");
   i.kind = r->action->Kind();
   i.type.set(api_action_type_name(i.kind));
   i.label.set(r->action->Label());
   i.session_id.set(r->action->SessionId());
   i.queue_id.set(queue ? queue->id.get() : "");
   i.schedule_id.set(schedule ? schedule->id.get() : "");
   i.op_id.set("");
   i.error_message.set("");
   i.created_ms = clock.WallMs();
   r->queue = queue;
   r->schedule = schedule;
   r->live = !queue;
   if(r->live)
      live_jobs++;
   all.add_tail(r->all_node);
   by_id.add(id, r);
   Publish(API_EVENT_JOB_CREATED, r, i.label);
   return r;
}

void JobQueueService::Running(Rec *r)
{
   // a queue's item starts here: from now on it is one of the active jobs
   ApiQueue *q = r->queue;
   if(q) {
      q->Remove(r->node);
      queued--;
      q->active++;
      r->live = true;
      live_jobs++;
   } else {
      r->node.remove();
   }
   active.add_tail(r->node);
   r->info.start_ms = clock.WallMs();
   r->sent.Take(r->info);
   r->sample_ms = clock.MonotonicMs() + progress_ms;
   SetState(r, LFTP_API_JOB_RUNNING);
   if(q)
      PublishQueue(*q, "item_removed");
}

JobQueueService::StartResult JobQueueService::Start(Rec *r)
{
   if(r->IsSleep()) {
      r->sleep_end_ms = clock.MonotonicMs() + r->action->SleepMs();
      Running(r);
      (void)Collect(r);      // a sleep of 0 ms is over at once
      return START_TAKEN;
   }
   // Asked first: without room a start would still clone the session and look at
   // the operands, at every Tick().
   if(!fs.HasRoom())
      return START_NO_ROOM;
   // Its operation would be refused now, and for good: it waits instead.
   ApiSessionInfo session;
   if(sessions.GetSession(r->info.session_id, &session).ok() && session.state == LFTP_API_SESSION_VERIFYING)
      return START_VERIFYING;
   ApiFsOperation op;
   const ApiStatus st = r->action->StartFs(fs, &op);
   if(st.code == LFTP_API_ERR_RATE_LIMITED)
      return START_NO_ROOM;
   if(!st.ok()) {
      End(r, LFTP_API_JOB_FAILED, st);
      return START_TAKEN;
   }
   r->info.op_id.set(op.op_id);
   r->info.items_ok = op.items_ok;
   r->info.items_failed = op.items_failed;
   Running(r);
   return START_TAKEN;
}

// The errors are taken as they appear, their paths masked by the operation's
// service: when the session logs in again or is closed, its password can no
// longer be looked for.
void JobQueueService::TakeErrors(Rec *r)
{
   if(r->errors.count() >= max_taken_errors)
      return;
   // static: clang-analyzer reports a false VirtualCall when a populated local
   // xarray_p is destroyed
   static xarray_p<ApiFsItemError> found;
   // only the new ones: each masking costs, and the operation may have stopped
   // storing them while its count of failures goes on
   if(!fs.GetItemErrors(r->info.op_id, found, r->errors.count()).ok())
      return;
   for(int i = 0; i < found.count(); i++) {
      ApiFsItemError *e = new ApiFsItemError;
      copy_error(*found[i], *e);
      r->errors.append(e);
   }
   found.truncate();
}

ApiFsOperation JobQueueService::Refresh(Rec *r)
{
   ApiFsOperation op;
   const ApiStatus st = fs.GetOperation(r->info.op_id, &op);
   if(!st.ok()) {
      // only the owner can drop it, so this does not happen
      op.state = LFTP_API_FS_FAILED;
      op.error_code = LFTP_API_ERR_INTERNAL;
      op.error_message.set("the operation of the job is gone");
      return op;
   }
   r->info.items_ok = op.items_ok;
   r->info.items_failed = op.items_failed;
   if(op.items_failed != r->failed_seen) {
      r->failed_seen = op.items_failed;
      TakeErrors(r);
   }
   return op;
}

bool JobQueueService::Collect(Rec *r)
{
   if(r->IsSleep()) {
      if(r->info.state != LFTP_API_JOB_RUNNING || clock.MonotonicMs() < r->sleep_end_ms)
         return false;
      End(r, LFTP_API_JOB_DONE, ApiStatus::Ok());
      return true;
   }
   if(!api_has(r->info.op_id))
      return false;           // waiting
   const ApiFsOperation op = Refresh(r);
   if(op.state == LFTP_API_FS_RUNNING)
      return false;
   (void)fs.ReleaseOwnedOperation(r->info.op_id);
   if(op.state == LFTP_API_FS_DONE)
      End(r, LFTP_API_JOB_DONE, ApiStatus::Ok());
   else if(op.state == LFTP_API_FS_CANCELLED)
      End(r, LFTP_API_JOB_CANCELLED, ApiStatus::Ok());
   else
      End(r, LFTP_API_JOB_FAILED, ApiStatus::Error(op.error_code, op.error_message));
   return true;
}

void JobQueueService::Cancel(Rec *r)
{
   if(api_has(r->info.op_id)) {
      // the counts and errors so far were taken by Collect(), which comes first
      (void)fs.CancelOwnedOperation(r->info.op_id);
      (void)fs.ReleaseOwnedOperation(r->info.op_id);
   }
   End(r, LFTP_API_JOB_CANCELLED, ApiStatus::Ok());
}

void JobQueueService::End(Rec *r, lftp_api_job_state_t state, const ApiStatus &st)
{
   // No Trim() here (see the declaration): the callers do it after their walk.
   ApiJobInfo &i = r->info;
   ApiQueue *q = r->queue;
   const bool item = q && i.state == LFTP_API_JOB_WAITING;     // it never started
   if(item) {
      q->Remove(r->node);
      queued--;
   } else {
      if(r->node.listed())
         r->node.remove();
      if(q)
         q->active--;
   }
   r->queue = 0;
   i.end_ms = clock.WallMs();
   i.error_code = st.code;
   if(!st.ok()) {
      xstring_c text;
      api_redact_error_text(st.message.get() ? st.message.get() : lftp_api_err_name(st.code), 0, text);
      i.error_message.set(text);
   }
   r->action.unset();         // a record needs only its label
   if(r->live) {
      r->live = false;
      live_jobs--;
   }

   r->bytes = static_cast<long long>(sizeof(Rec));
   r->bytes += static_cast<long long>(strlen(i.label));
   r->bytes += static_cast<long long>(strlen(i.error_message));
   long long error_bytes = 0;
   for(int k = 0; k < r->errors.count(); k++) {
      const ApiFsItemError &e = *r->errors[k];
      error_bytes += static_cast<long long>(sizeof(ApiFsItemError) + 2);
      error_bytes += static_cast<long long>(strlen(e.path));
      error_bytes += static_cast<long long>(strlen(e.message));
   }
   if(r->bytes + error_bytes > limits.record_bytes)
      r->errors.truncate();   // the counts stay
   else
      r->bytes += error_bytes;
   if(state == LFTP_API_JOB_CANCELLED && i.start_ms < 0)
      unstarted.add_tail(r->node);
   else if(api_has(i.schedule_id))
      scheduled.add_tail(r->node);
   else
      finished.add_tail(r->node);
   finished_jobs++;
   finished_bytes += r->bytes;
   if(ApiSchedule *s = r->schedule) {
      s->finished.add_tail(r->sched_node);
      s->kept++;
      RunEnded(*s, state);
   }

   SetState(r, state);
   if(state == LFTP_API_JOB_DONE)
      Publish(API_EVENT_JOB_COMPLETED, r, "");
   else if(state == LFTP_API_JOB_FAILED)
      Publish(API_EVENT_JOB_FAILED, r, i.error_message);
   if(item)
      PublishQueue(*q, "item_removed");
}

void JobQueueService::Delete(Rec *r)
{
   if(r->IsFinal()) {
      finished_jobs--;
      finished_bytes -= r->bytes;
   }
   if(r->node.listed())
      r->node.remove();
   if(r->sched_node.listed())
      LeaveSchedule(r);
   r->all_node.remove();
   by_id.remove(xstring::get_tmp(r->info.id));
   delete r;
}

static bool has_two(const xlist_head<ApiJobRec> &list)
{
   return list.get_next() != &list && list.get_next()->get_next() != &list;
}

void JobQueueService::Trim()
{
   // first those of the schedules, so that these push out nothing else
   for(int i = 0; i < schedules.count(); i++) {
      ApiSchedule *s = schedules[i].get_non_const();
      int over = s->kept - ApiSchedule::KEPT_RUNS;
      xlist_for_each_safe(Rec, s->finished, node, r, next) {
         if(over-- <= 0)
            break;
         LeaveSchedule(r);
         Delete(r);
      }
   }
   // one record stays, also when it alone is over the memory
   while(finished_jobs > 1 && (finished_jobs > limits.finished_records || finished_bytes > limits.record_bytes)) {
      // the newest of a list of which only the oldest can go is what stays of it
      Rec *r = 0;
      if(has_two(unstarted))
         r = unstarted.first_obj();
      else if(scheduled.get_next() != &scheduled)
         r = scheduled.first_obj();
      else if(has_two(finished))
         r = finished.first_obj();
      if(!r)
         break;
      Delete(r);
   }
}

bool JobQueueService::FsJobPending() const
{
   xlist_for_each(Rec, pending, node, r) {
      if(!r->IsSleep())
         return true;
   }
   return false;
}

ApiStatus JobQueueService::StartJob(const lftp_api_action_t *a, ApiJobInfo *out)
{
   if(!out)
      return api_bad_arg("output pointer is null", "out");
   // copies everything before *out, which `a` may refer to, is touched
   Ref<ApiAction> action;
   ApiStatus st = ApiAction::Create(a, fs, sessions, &action);
   *out = ApiJobInfo();
   if(!st.ok())
      return st;
   if(live_jobs >= limits.live_jobs)
      return ApiStatus::Error(LFTP_API_ERR_RATE_LIMITED, "too many jobs that have not ended", "action");
   if(param_bytes + action->ParamBytes() > limits.param_bytes)
      return ApiStatus::Error(LFTP_API_ERR_PAYLOAD_TOO_LARGE,
                              "the parameters of the jobs that have not ended are too large", "params");
   ApiActionRef held;
   held.Own(action, param_bytes);
   Rec *r = Add(held, 0, 0);
   // Older direct jobs that wait go first, also when a place got free just now:
   // Tick() starts them in order. A sleep takes no place. Queue heads and due
   // schedules are not looked at, so a job can pass them when the client itself
   // frees a place between two steps.
   const bool behind = !r->IsSleep() && FsJobPending();
   pending.add_tail(r->node);
   if(!behind)
      (void)Start(r);
   *out = r->info;
   Trim();
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::GetJob(const char *id, ApiJobInfo *out) const
{
   if(!out)
      return api_bad_arg("output pointer is null", "out");
   // found before *out, which `id` may point into, is touched
   if(Job *j = find_core_job(id)) {
      core_info(j, out);
      return ApiStatus::Ok();
   }
   ApiStatus st;
   const Rec *r = Find(id, &st);
   if(!r)
      return st;
   *out = r->info;
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::ListJobs(long offset, long max_count, xarray_p<ApiJobInfo> &out) const
{
   out.truncate();
   if(offset < 0)
      return api_bad_arg("offset is negative", "offset");
   if(max_count < 0)
      return api_bad_arg("max_count is negative", "max_count");
   if(max_count == 0)
      max_count = default_jobs_per_call;
   if(max_count > max_jobs_per_call)
      max_count = max_jobs_per_call;
   long at = 0;
   xlist_for_each(Rec, all, node, r) {
      if(out.count() >= max_count)
         break;
      if(at++ >= offset)
         out.append(new ApiJobInfo(r->info));
   }
   // a job outside the page is not asked anything
   for(Job *j = next_core_job(0); j && out.count() < max_count; j = next_core_job(j)) {
      if(at++ >= offset) {
         ApiJobInfo *info = new ApiJobInfo;
         core_info(j, info);
         out.append(info);
      }
   }
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::GetJobErrors(const char *id, xarray_p<ApiFsItemError> &out) const
{
   out.truncate();
   if(find_core_job(id))
      return ApiStatus::Ok();   // none are recorded
   ApiStatus st;
   const Rec *r = Find(id, &st);
   if(!r)
      return st;
   for(int i = 0; i < r->errors.count(); i++) {
      ApiFsItemError *copy = new ApiFsItemError;
      copy_error(*r->errors[i], *copy);
      out.append(copy);
   }
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::KillJob(const char *id)
{
   ApiStatus st;
   Rec *r = Find(id, &st);
   if(!r)
      return st;
   if(r->IsFinal() || Collect(r)) {
      Trim();
      return wrong_state("the job has ended");
   }
   Cancel(r);
   Trim();
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::SuspendJob(const char *id)
{
   ApiStatus st;
   Rec *r = Find(id, &st);
   if(!r)
      return st;
   if(r->info.state != LFTP_API_JOB_RUNNING)
      return wrong_state("the job is not running");
   if(Collect(r)) {
      Trim();
      return wrong_state("the job has ended");
   }
   if(r->IsSleep()) {
      r->sleep_left_ms = r->sleep_end_ms - clock.MonotonicMs();
   } else {
      st = fs.PauseOperation(r->info.op_id);
      if(!st.ok())
         return st;
   }
   SetState(r, LFTP_API_JOB_SUSPENDED);
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::ResumeJob(const char *id)
{
   ApiStatus st;
   Rec *r = Find(id, &st);
   if(!r)
      return st;
   if(r->info.state != LFTP_API_JOB_SUSPENDED)
      return wrong_state("the job is not suspended");
   if(Collect(r)) {
      Trim();
      return wrong_state("the job has ended");
   }
   if(r->IsSleep()) {
      r->sleep_end_ms = clock.MonotonicMs() + r->sleep_left_ms;
   } else {
      st = fs.ResumeOperation(r->info.op_id);
      if(!st.ok())
         return st;
   }
   SetState(r, LFTP_API_JOB_RUNNING);
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::ReleaseJob(const char *id)
{
   ApiStatus st;
   Rec *r = Find(id, &st);
   if(!r)
      return st;
   if(!r->IsFinal())
      return wrong_state("the job has not ended: kill it first");
   Delete(r);
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::SetProgressInterval(long ms)
{
   if(ms < PROGRESS_MIN_MS || ms > PROGRESS_MAX_MS)
      return api_bad_arg("the interval is not 250 to 10000 ms", "ms");
   progress_ms = ms;
   const long long latest = clock.MonotonicMs() + ms;
   xlist_for_each(Rec, active, node, r) {
      if(r->sample_ms > latest)
         r->sample_ms = latest;
   }
   return ApiStatus::Ok();
}

void JobQueueService::SampleProgress(long long now)
{
   if(!events.Wants(API_EVENT_JOB_PROGRESS))
      return;
   xlist_for_each(Rec, active, node, r) {
      if(now < r->sample_ms || !r->sent.Differs(r->info))
         continue;
      r->sent.Take(r->info);
      r->sample_ms = now + progress_ms;
      Publish(API_EVENT_JOB_PROGRESS, r, "");
   }
}

bool JobQueueService::StartDirect(xlist<Rec> **next, bool *room)
{
   // one run per turn: a queue's head gets the next free place
   Rec *made = MakeRun();
   if(made && *next == &pending)
      *next = &made->node;
   while(*next != &pending) {
      Rec *r = (*next)->get_obj();
      *next = (*next)->get_next();
      if(!*room && !r->IsSleep())
         continue;
      const StartResult res = Start(r);
      if(res == START_TAKEN)
         return true;
      if(res == START_NO_ROOM)
         *room = false;
   }
   return made != 0;       // its place is taken although it waits
}

bool JobQueueService::StartHead(ApiQueue &q, bool *room)
{
   if(!q.CanStart() || q.held || live_jobs >= limits.live_jobs)
      return false;
   Rec *r = q.items.first_obj();
   if(!*room && !r->IsSleep())
      return false;
   const StartResult res = Start(r);
   if(res == START_NO_ROOM)
      *room = false;
   else if(res == START_VERIFYING)
      q.held = true;
   return res == START_TAKEN;
}

// One start per turn, and at most one run of a schedule. Who started goes to the
// end, so whoever finds no room moves to the front: every queue and the direct
// jobs, with the schedules, get their place.
void JobQueueService::StartWaiting()
{
   for(int i = 0; i < queues.count(); i++)
      queues[i]->held = false;
   bool room = true;       // once an operation is refused, no other is tried
   xlist<Rec> *next_direct = pending.get_next();
   more_to_start = false;
   for(int starts = 0; !more_to_start;) {
      ApiQueue *served = 0;
      xlist_for_each(ApiQueue, turns, node, q) {
         if(q == &direct ? StartDirect(&next_direct, &room) : StartHead(*q, &room)) {
            served = q;
            break;
         }
      }
      if(!served)
         break;
      served->turn.remove();
      turns.add_tail(served->turn);
      more_to_start = ++starts >= max_starts_per_tick;
   }
}

void JobQueueService::Tick()
{
   {
      xlist_for_each_safe(Rec, active, node, r, next)
         (void)Collect(r);
   }
   StartWaiting();
   SampleProgress(clock.MonotonicMs());
   Trim();
}

void JobQueueService::ReleaseSession(const char *session_id)
{
   if(!api_has(session_id))
      return;
   // first, so that no run that ends now is followed by another
   for(int i = 0; i < schedules.count(); i++) {
      ApiSchedule *s = schedules[i].get_non_const();
      if(!s->ended && !strcmp(s->session_id, session_id))
         EndSchedule(*s);
   }
   xlist_for_each(Rec, all, node, r) {
      if(!r->IsFinal() && !strcmp(r->info.session_id, session_id) && !Collect(r))
         Cancel(r);
   }
   Trim();                    // not inside the loop: it drops records
}

long JobQueueService::NextWaitMs() const
{
   const long long now = clock.MonotonicMs();
   const bool progress = events.Wants(API_EVENT_JOB_PROGRESS);
   long long wait = -1;
   xlist_for_each(Rec, active, node, r) {
      long long at = -1;
      if(r->IsSleep() && r->info.state == LFTP_API_JOB_RUNNING)
         at = r->sleep_end_ms;
      else if(progress && r->sent.Differs(r->info))
         at = r->sample_ms;
      if(at < 0)
         continue;
      const long long left = at > now ? at - now : 0;
      if(wait < 0 || left < wait)
         wait = left;
   }
   const long long wall = clock.WallMs();
   xlist_for_each(ApiSchedule, idle, node, s) {
      long long left = s->LeftMs(now, wall);
      if(left == 0 && live_jobs >= limits.live_jobs)
         left = retry_ms;
      if(wait < 0 || left < wait)
         wait = left;
   }
   bool can_start = false;
   for(int i = 0; i < queues.count(); i++) {
      if(queues[i]->CanStart())
         can_start = true;
   }
   const bool waiting = can_start || pending.get_next() != &pending;
   if(waiting && more_to_start)
      wait = 0;
   else if(waiting && (wait < 0 || wait > retry_ms))
      wait = retry_ms;
   // a sleep of a year does not fit a 32-bit long
   return static_cast<long>(wait > 3600000 ? 3600000 : wait);
}

} // namespace lftp_api
