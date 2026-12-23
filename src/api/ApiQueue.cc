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
#include "api/ApiQueue.h"
#include "api/ApiText.h"
#include "api/JobRec.h"

namespace lftp_api {

static const size_t max_queue_name = 256;
static const int max_parallel = 16;
static const long default_items_per_call = 1000;
static const long max_items_per_call = 10000;

ApiQueueInfo::ApiQueueInfo()
   : frozen(false), parallel(0), waiting(0), active(0)
{
}

ApiQueueInfo::ApiQueueInfo(const ApiQueueInfo &other)
   : frozen(false), parallel(0), waiting(0), active(0)
{
   *this = other;
}

ApiQueueInfo &ApiQueueInfo::operator=(const ApiQueueInfo &other)
{
   if(this == &other)
      return *this;
   id.set(api_nz(other.id.get()));
   name.set(api_nz(other.name.get()));
   frozen = other.frozen;
   parallel = other.parallel;
   waiting = other.waiting;
   active = other.active;
   return *this;
}

ApiQueue::ApiQueue()
   : frozen(false), parallel(1), waiting(0), active(0), held(false), turn(this)
{
}

void ApiQueue::Insert(xlist<ApiJobRec> &node, long position)
{
   xlist<ApiJobRec> *at = &items;       // add_tail() puts the new one before it
   if(position >= 0 && position < waiting) {
      // from the nearer end
      if(position <= waiting / 2) {
         at = items.get_next();
         for(long i = 0; i < position; i++)
            at = at->get_next();
      } else {
         for(long i = waiting; i > position; i--)
            at = at->get_prev();
      }
   }
   at->add_tail(node);
   waiting++;
}

void ApiQueue::Remove(xlist<ApiJobRec> &node)
{
   node.remove();
   waiting--;
}

void ApiQueue::GetInfo(ApiQueueInfo *out) const
{
   out->id.set(id);
   out->name.set(name);
   out->frozen = frozen;
   out->parallel = parallel;
   out->waiting = waiting;
   out->active = active;
}

// ---- the queues of JobQueueService -------------------------------------------

int JobQueueService::FindQueueAt(const char *queue_id, ApiStatus *st, const char *field) const
{
   if(!api_has(queue_id)) {
      *st = api_bad_arg("queue id is required", field);
      return -1;
   }
   for(int i = 0; i < queues.count(); i++) {
      if(!strcmp(queues[i]->id, queue_id))
         return i;
   }
   *st = ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such queue", field);
   return -1;
}

ApiQueue *JobQueueService::FindQueue(const char *queue_id, ApiStatus *st, const char *field) const
{
   const int i = FindQueueAt(queue_id, st, field);
   return i < 0 ? 0 : queues[i].get_non_const();
}

JobQueueService::Rec *JobQueueService::FindItem(const char *job_id, ApiStatus *st) const
{
   Rec *r = Find(job_id, st);
   if(r && (!r->queue || r->info.state != LFTP_API_JOB_WAITING)) {
      *st = ApiStatus::Error(LFTP_API_ERR_CONFLICT, "the job does not wait in a queue", "job_id");
      return 0;
   }
   return r;
}

void JobQueueService::PublishQueue(const ApiQueue &q, const char *text)
{
   if(!events.Wants(API_EVENT_QUEUE_UPDATED))
      return;
   ApiEvent e;
   e.type = API_EVENT_QUEUE_UPDATED;
   e.subject_id.set(q.id);
   e.text.set(text);
   e.items_total = q.waiting;
   events.Publish(e);
}

ApiStatus JobQueueService::CreateQueue(const char *name, int parallel, bool frozen, ApiQueueInfo *out)
{
   if(!out)
      return api_bad_arg("output pointer is null", "out");
   xstring_c text;
   text.set(api_nz(name));       // may point into *out
   *out = ApiQueueInfo();
   if(strlen(text) > max_queue_name)
      return api_bad_arg("name is longer than 256 bytes", "name");
   if(!api_text_is_safe(text, false))
      return api_unsafe_text("name");
   if(parallel < 0 || parallel > max_parallel)
      return api_bad_arg("parallel is not 1 to 16", "parallel");
   if(queues.count() >= limits.queues)
      return ApiStatus::Error(LFTP_API_ERR_RATE_LIMITED, "too many queues", "name");
   xstring_c shown;
   api_redact_token(text, shown);
   ApiQueue *q = new ApiQueue;
   xstring id;
   id.setf("queue-%lu", ++last_queue_id);
   q->id.set(id);
   api_set_cut(q->name, shown, max_queue_name);   // "***" may have made it longer
   q->parallel = parallel ? parallel : 1;
   q->frozen = frozen;
   queues.append(q);
   turns.add_tail(q->turn);
   PublishQueue(*q, "created");
   q->GetInfo(out);
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::DeleteQueue(const char *queue_id)
{
   ApiStatus st;
   const int at = FindQueueAt(queue_id, &st, "queue_id");
   if(at < 0)
      return st;
   ApiQueue *q = queues[at].get_non_const();
   xlist_for_each(Rec, active, node, r) {
      if(r->queue == q)
         r->queue = 0;
   }
   while(q->waiting > 0) {
      Rec *item = q->items.first_obj();
      // taken out first: the queue is gone at once, without an event per item
      q->Remove(item->node);
      queued--;
      item->queue = 0;
      Cancel(item);
   }
   PublishQueue(*q, "deleted");
   q->turn.remove();
   queues.remove(at);
   Trim();
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::GetQueue(const char *queue_id, ApiQueueInfo *out) const
{
   if(!out)
      return api_bad_arg("output pointer is null", "out");
   ApiStatus st;
   // found before *out, which `queue_id` may point into, is touched
   const ApiQueue *q = FindQueue(queue_id, &st);
   if(!q)
      return st;
   q->GetInfo(out);
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::ListQueues(xarray_p<ApiQueueInfo> &out) const
{
   out.truncate();
   for(int i = 0; i < queues.count(); i++) {
      ApiQueueInfo *info = new ApiQueueInfo;
      queues[i]->GetInfo(info);
      out.append(info);
   }
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::ListItems(const char *queue_id, long offset, long max_count,
                                     xarray_p<ApiJobInfo> &out) const
{
   ApiStatus st;
   const ApiQueue *q = FindQueue(queue_id, &st);     // `queue_id` may point into `out`
   out.truncate();
   if(!q)
      return st;
   if(offset < 0)
      return api_bad_arg("offset is negative", "offset");
   if(max_count < 0)
      return api_bad_arg("max_count is negative", "max_count");
   if(max_count == 0)
      max_count = default_items_per_call;
   if(max_count > max_items_per_call)
      max_count = max_items_per_call;
   long at = 0;
   xlist_for_each(Rec, q->items, node, r) {
      if(out.count() >= max_count)
         break;
      if(at++ >= offset)
         out.append(new ApiJobInfo(r->info));
   }
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::AddItem(const char *queue_id, const lftp_api_action_t *a, long position,
                                   ApiJobInfo *out)
{
   if(!out)
      return api_bad_arg("output pointer is null", "out");
   // both arguments are read before *out, which they may refer to, is touched
   ApiStatus st = api_bad_arg("position is below -1", "position");
   ApiQueue *q = position < -1 ? 0 : FindQueue(queue_id, &st);
   Ref<ApiAction> action;
   if(q)
      st = ApiAction::Create(a, fs, sessions, &action);
   *out = ApiJobInfo();
   if(!q || !st.ok())
      return st;
   if(queued >= limits.queue_items)
      return ApiStatus::Error(LFTP_API_ERR_RATE_LIMITED, "too many items wait in queues", "queue_id");
   if(param_bytes + action->ParamBytes() > limits.param_bytes)
      return ApiStatus::Error(LFTP_API_ERR_PAYLOAD_TOO_LARGE,
                              "the parameters of the jobs that have not ended are too large", "params");
   ApiActionRef held;
   held.Own(action, param_bytes);
   Rec *r = Add(held, q, 0);
   q->Insert(r->node, position);
   queued++;
   PublishQueue(*q, "item_added");
   *out = r->info;
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::MoveItem(const char *job_id, const char *to_queue_id, long position)
{
   if(position < -1)
      return api_bad_arg("position is below -1", "position");
   ApiStatus st;
   Rec *r = FindItem(job_id, &st);
   if(!r)
      return st;
   ApiQueue *from = r->queue;
   ApiQueue *to = api_has(to_queue_id) ? FindQueue(to_queue_id, &st, "to_queue_id") : from;
   if(!to)
      return st;
   from->Remove(r->node);
   to->Insert(r->node, position);
   r->queue = to;
   r->info.queue_id.set(to->id);
   PublishQueue(*from, "item_moved");
   if(to != from)
      PublishQueue(*to, "item_moved");
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::DeleteItem(const char *job_id)
{
   ApiStatus st;
   Rec *r = FindItem(job_id, &st);
   if(!r)
      return st;
   Cancel(r);
   Trim();
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::FreezeQueue(const char *queue_id)
{
   ApiStatus st;
   ApiQueue *q = FindQueue(queue_id, &st);
   if(!q)
      return st;
   q->frozen = true;
   PublishQueue(*q, "frozen");
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::StartQueue(const char *queue_id)
{
   ApiStatus st;
   ApiQueue *q = FindQueue(queue_id, &st);
   if(!q)
      return st;
   q->frozen = false;
   PublishQueue(*q, "started");
   return ApiStatus::Ok();
}

ApiStatus JobQueueService::SetParallel(const char *queue_id, int n)
{
   ApiStatus st;
   ApiQueue *q = FindQueue(queue_id, &st);
   if(!q)
      return st;
   if(n < 1 || n > max_parallel)
      return api_bad_arg("parallel is not 1 to 16", "parallel");
   q->parallel = n;
   PublishQueue(*q, "parallel");
   return ApiStatus::Ok();
}

} // namespace lftp_api
