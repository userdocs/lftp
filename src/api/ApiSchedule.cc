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
#include <limits.h>
#include <string.h>
#include "api/ApiSchedule.h"
#include "api/ApiText.h"
#include "api/JobRec.h"

namespace lftp_api {

static const long long min_delay_ms = 100;
static const long long max_delay_ms = 365LL * 24 * 60 * 60 * 1000;
static const long long max_at_sec = LLONG_MAX / 1000;       // counted in milliseconds
static const long long wall_wake_ms = 60000;

ApiScheduleInfo::ApiScheduleInfo()
   : runs(0), last_state(-1), next_run_ms(-1), ended(false)
{
}

ApiScheduleInfo::ApiScheduleInfo(const ApiScheduleInfo &other)
   : runs(0), last_state(-1), next_run_ms(-1), ended(false)
{
   *this = other;
}

ApiScheduleInfo &ApiScheduleInfo::operator=(const ApiScheduleInfo &other)
{
   if(this == &other)
      return *this;
   id.set(api_nz(other.id.get()));
   type.set(api_nz(other.type.get()));
   label.set(api_nz(other.label.get()));
   session_id.set(api_nz(other.session_id.get()));
   params = other.params;
   runs = other.runs;
   last_job_id.set(api_nz(other.last_job_id.get()));
   last_state = other.last_state;
   next_run_ms = other.next_run_ms;
   ended = other.ended;
   return *this;
}

ApiSchedule::ApiSchedule()
   : runs(0), last_state(-1), run(0), ended(false), by_wall(false), due_ms(0), kept(0), node(this)
{
}

ApiStatus ApiSchedule::Check(const ApiScheduleParams &p)
{
   if(p.at_sec < 0 || p.at_sec > max_at_sec)
      return api_bad_arg("at_sec is negative or too large", "at_sec");
   // read as a number: a C caller can put any value there
   int stop = 0;
   memcpy(&stop, &p.stop, sizeof(p.stop));
   if(!p.repeat) {
      if(p.delay_ms)
         return api_bad_arg("`at` takes no delay", "delay_ms");
      if(p.max_count)
         return api_bad_arg("`at` takes no count", "max_count");
      if(stop != API_REPEAT_ALWAYS)
         return api_bad_arg("`at` takes no stop rule", "stop");
      return ApiStatus::Ok();
   }
   if(p.delay_ms < min_delay_ms || p.delay_ms > max_delay_ms)
      return api_bad_arg("delay_ms is not 100 ms to 365 days", "delay_ms");
   if(p.max_count < 0)
      return api_bad_arg("max_count is negative", "max_count");
   if(stop != API_REPEAT_ALWAYS && stop != API_REPEAT_UNTIL_OK && stop != API_REPEAT_WHILE_OK)
      return api_bad_arg("unknown stop rule", "stop");
   return ApiStatus::Ok();
}

long long ApiSchedule::LeftMs(long long mono, long long wall) const
{
   if(!by_wall)
      return due_ms > mono ? due_ms - mono : 0;
   const long long at = params.at_sec * 1000;
   if(wall >= at)
      return 0;
   return wall < at - wall_wake_ms ? wall_wake_ms : at - wall;
}

bool ApiSchedule::RunsAgain(lftp_api_job_state_t state) const
{
   if(!params.repeat || state == LFTP_API_JOB_CANCELLED)
      return false;
   if(params.max_count > 0 && runs >= params.max_count)
      return false;
   if(params.stop == API_REPEAT_UNTIL_OK)
      return state != LFTP_API_JOB_DONE;
   if(params.stop == API_REPEAT_WHILE_OK)
      return state != LFTP_API_JOB_FAILED;
   return true;
}

void ApiSchedule::GetInfo(ApiScheduleInfo *out, long long mono, long long wall, bool room) const
{
   out->id.set(id);
   out->type.set(type);
   out->label.set(label);
   out->session_id.set(session_id);
   out->params = params;
   out->runs = runs;
   out->last_job_id.set(api_nz(last_job_id.get()));
   out->last_state = run ? static_cast<int>(run->info.state) : last_state;
   out->ended = ended;
   out->next_run_ms = -1;
   if(ended || run)
      return;
   const long long left = LeftMs(mono, wall);
   if(left == 0 && !room)
      return;                    // due: it waits for a place
   out->next_run_ms = by_wall ? params.at_sec * 1000 : wall + left;
}

// ---- the schedules of JobQueueService ------------------------------------------

int JobQueueService::FindScheduleAt(const char *id, ApiStatus *st) const
{
   if(!api_has(id)) {
      *st = api_bad_arg("schedule id is required", "schedule_id");
      return -1;
   }
   for(int i = 0; i < schedules.count(); i++) {
      if(!strcmp(schedules[i]->id, id))
         return i;
   }
   *st = ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such schedule", "schedule_id");
   return -1;
}

void JobQueueService::GetScheduleInfo(const ApiSchedule &s, ApiScheduleInfo *out) const
{
   s.GetInfo(out, clock.MonotonicMs(), clock.WallMs(), live_jobs < limits.live_jobs);
}

ApiStatus JobQueueService::CreateSchedule(const lftp_api_action_t *a, const ApiScheduleParams &p,
                                          ApiScheduleInfo *out)
{
   if(!out)
      return api_bad_arg("output pointer is null", "out");
   // both arguments are read before *out, which they may refer to, is touched
   const ApiScheduleParams params = p;
   Ref<ApiAction> action;
   ApiStatus st = ApiSchedule::Check(params);
   if(st.ok())
      st = ApiAction::Create(a, fs, sessions, &action);
   *out = ApiScheduleInfo();
   if(!st.ok())
      return st;
   if(param_bytes + action->ParamBytes() > limits.param_bytes)
      return ApiStatus::Error(LFTP_API_ERR_PAYLOAD_TOO_LARGE,
                              "the parameters of the jobs that have not ended are too large", "params");
   if(schedules.count() >= limits.schedules) {
      if(ended.get_next() == &ended)
         return ApiStatus::Error(LFTP_API_ERR_RATE_LIMITED, "too many schedules", "action");
      // the one that ended longest ago gives up its place
      int at = 0;
      while(schedules[at].get_non_const() != ended.first_obj())
         at++;
      RemoveSchedule(at);
   }
   ApiSchedule *s = new ApiSchedule;
   xstring id;
   id.setf("sched-%lu", ++last_schedule_id);
   s->id.set(id);
   s->type.set(api_action_type_name(action->Kind()));
   s->label.set(action->Label());
   s->session_id.set(action->SessionId());
   s->params = params;
   s->action.Own(action, param_bytes);
   // without a time the first run of a `repeat` is due at once
   s->by_wall = !params.repeat || params.at_sec > 0;
   s->due_ms = clock.MonotonicMs();
   schedules.append(s);
   idle.add_tail(s->node);
   GetScheduleInfo(*s, out);
   return ApiStatus::Ok();
}

void JobQueueService::LeaveSchedule(Rec *r)
{
   r->sched_node.remove();
   r->schedule->kept--;
   r->schedule = 0;
}

void JobQueueService::RemoveSchedule(int at)
{
   ApiSchedule &s = *schedules[at].get_non_const();
   if(s.run)
      s.run->schedule = 0;
   xlist_for_each_safe(Rec, s.finished, node, r, next)
      LeaveSchedule(r);
   if(s.node.listed())
      s.node.remove();
   schedules.remove(at);
}

ApiStatus JobQueueService::DeleteSchedule(const char *id)
{
   ApiStatus st;
   const int at = FindScheduleAt(id, &st);
   if(at < 0)
      return st;
   Rec *run = schedules[at]->run;
   RemoveSchedule(at);
   // a run that has started goes on
   if(run && run->info.state == LFTP_API_JOB_WAITING)
      Cancel(run);
   Trim();
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::GetSchedule(const char *id, ApiScheduleInfo *out) const
{
   if(!out)
      return api_bad_arg("output pointer is null", "out");
   ApiStatus st;
   // found before *out, which `id` may point into, is touched
   const int at = FindScheduleAt(id, &st);
   if(at < 0)
      return st;
   GetScheduleInfo(*schedules[at], out);
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::ListSchedules(xarray_p<ApiScheduleInfo> &out) const
{
   out.truncate();
   for(int i = 0; i < schedules.count(); i++) {
      ApiScheduleInfo *info = new ApiScheduleInfo;
      GetScheduleInfo(*schedules[i], info);
      out.append(info);
   }
   return ApiStatus::Ok();
}

void JobQueueService::EndSchedule(ApiSchedule &s)
{
   if(s.node.listed())
      s.node.remove();
   s.ended = true;
   s.action.unset();
   ended.add_tail(s.node);
}

void JobQueueService::RunEnded(ApiSchedule &s, lftp_api_job_state_t state)
{
   s.run = 0;
   s.last_state = state;
   if(s.ended)
      return;
   if(!s.RunsAgain(state)) {
      EndSchedule(s);
      return;
   }
   s.by_wall = false;
   s.due_ms = clock.MonotonicMs() + s.params.delay_ms;
   idle.add_tail(s.node);
}

// The job then waits and starts like a direct one. At the limit on jobs the
// schedule stays due; who has waited longest is asked first.
JobQueueService::Rec *JobQueueService::MakeRun()
{
   if(live_jobs >= limits.live_jobs)
      return 0;
   const long long mono = clock.MonotonicMs(), wall = clock.WallMs();
   xlist_for_each(ApiSchedule, idle, node, s) {
      if(s->LeftMs(mono, wall) > 0)
         continue;
      s->node.remove();
      Rec *r = Add(s->action, 0, s);
      s->run = r;
      if(s->runs < LONG_MAX)
         s->runs++;
      s->last_job_id.set(r->info.id);
      pending.add_tail(r->node);
      return r;            // `s` has left the walked list
   }
   return 0;
}

} // namespace lftp_api
