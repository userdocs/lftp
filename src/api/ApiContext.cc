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
#include "api/ApiContext.h"
#include "api/ApiText.h"
#include "api/FsOperation.h"
#include "FileAccess.h"
#include "Job.h"
#include "ResMgr.h"
#include "SMTask.h"
#include "log.h"
#include "xmalloc.h"

namespace lftp_api {

namespace {

template<typename T>
class ScopedArray {
   T *data;
   ScopedArray(const ScopedArray &);
   ScopedArray &operator=(const ScopedArray &);
public:
   explicit ScopedArray(size_t n) : data(n > 0 ? new T[n] : 0) {}
   ~ScopedArray() { delete[] data; }
   T *get() { return data; }
   T &operator[](size_t idx) { return data[idx]; }
};

void populate_c_setting_entry(const ApiSettingEntry &src, lftp_api_setting_entry_t *dst)
{
   dst->name = xstrdup(src.name.get());
   dst->closure = xstrdup(src.closure.get());
   dst->effective_value = xstrdup(src.effective_value.get());
   dst->default_value = xstrdup(src.default_value.get());
   dst->tier = src.tier;
   dst->is_overridden = src.is_overridden ? 1 : 0;
   dst->writable = src.writable ? 1 : 0;
}

void clear_c_setting_entry(lftp_api_setting_entry_t *entry)
{
   if(!entry)
      return;
   xfree(const_cast<char *>(entry->name));
   xfree(const_cast<char *>(entry->closure));
   xfree(const_cast<char *>(entry->effective_value));
   xfree(const_cast<char *>(entry->default_value));
   entry->name = 0;
   entry->closure = 0;
   entry->effective_value = 0;
   entry->default_value = 0;
}

void populate_c_setting_schema(const ApiSettingSchema &src, lftp_api_setting_schema_t *dst)
{
   dst->name = xstrdup(src.name.get());
   dst->default_value = xstrdup(src.default_value.get());
   dst->value_type = xstrdup(src.value_type.get());
   dst->tier = src.tier;
   dst->writable = src.writable ? 1 : 0;
   dst->accepts_closure = src.accepts_closure ? 1 : 0;
   dst->requires_closure = src.requires_closure ? 1 : 0;
}

void clear_c_setting_schema(lftp_api_setting_schema_t *item)
{
   if(!item)
      return;
   xfree(const_cast<char *>(item->name));
   xfree(const_cast<char *>(item->default_value));
   xfree(const_cast<char *>(item->value_type));
   item->name = 0;
   item->default_value = 0;
   item->value_type = 0;
}

// Text in returned structs is never NULL: absent text is "".
char *dup_text(const xstring_c &s)
{
   const char *t = s.get();
   return xstrdup(t ? t : "");
}

void free_text(const char *&p)
{
   xfree(const_cast<char *>(p));
   p = 0;
}

void fill_c(const ApiSessionInfo &src, lftp_api_session_info_t *dst)
{
   dst->session_id = dup_text(src.session_id);
   dst->proto = dup_text(src.proto);
   dst->host = dup_text(src.host);
   dst->port = dup_text(src.port);
   dst->user = dup_text(src.user);
   dst->has_password = src.has_password ? 1 : 0;
   dst->connect_url = dup_text(src.connect_url);
   dst->remote_cwd = dup_text(src.remote_cwd);
   dst->local_cwd = dup_text(src.local_cwd);
   dst->slot_name = dup_text(src.slot_name);
   dst->is_connected = src.is_connected ? 1 : 0;
   dst->state = src.state;
   dst->last_error_code = src.last_error_code;
   dst->last_error = dup_text(src.last_error);
}

void clear_c(lftp_api_session_info_t *item)
{
   free_text(item->session_id);
   free_text(item->proto);
   free_text(item->host);
   free_text(item->port);
   free_text(item->user);
   free_text(item->connect_url);
   free_text(item->remote_cwd);
   free_text(item->local_cwd);
   free_text(item->slot_name);
   free_text(item->last_error);
}

void fill_c(const ApiSlotEntry &src, lftp_api_slot_entry_t *dst)
{
   dst->name = dup_text(src.name);
   dst->proto = dup_text(src.proto);
   dst->host = dup_text(src.host);
   dst->port = dup_text(src.port);
   dst->user = dup_text(src.user);
   dst->has_password = src.has_password ? 1 : 0;
   dst->connect_url = dup_text(src.connect_url);
   dst->remote_cwd = dup_text(src.remote_cwd);
   dst->is_connected = src.is_connected ? 1 : 0;
}

void clear_c(lftp_api_slot_entry_t *item)
{
   free_text(item->name);
   free_text(item->proto);
   free_text(item->host);
   free_text(item->port);
   free_text(item->user);
   free_text(item->connect_url);
   free_text(item->remote_cwd);
}

void fill_c(const ApiCachedSessionEntry &src, lftp_api_scache_entry_t *dst)
{
   dst->pool_index = src.pool_index;
   dst->proto = dup_text(src.proto);
   dst->host = dup_text(src.host);
   dst->port = dup_text(src.port);
   dst->user = dup_text(src.user);
   dst->has_password = src.has_password ? 1 : 0;
   dst->connect_url = dup_text(src.connect_url);
   dst->remote_cwd = dup_text(src.remote_cwd);
   dst->is_connected = src.is_connected ? 1 : 0;
}

void clear_c(lftp_api_scache_entry_t *item)
{
   free_text(item->proto);
   free_text(item->host);
   free_text(item->port);
   free_text(item->user);
   free_text(item->connect_url);
   free_text(item->remote_cwd);
}

void fill_c(const ApiBookmarkEntry &src, lftp_api_bookmark_entry_t *dst)
{
   dst->name = dup_text(src.name);
   dst->url = dup_text(src.url);
}

void clear_c(lftp_api_bookmark_entry_t *item)
{
   free_text(item->name);
   free_text(item->url);
}

void fill_c(const ApiAliasEntry &src, lftp_api_alias_entry_t *dst)
{
   dst->name = dup_text(src.name);
   dst->value = dup_text(src.value);
}

void clear_c(lftp_api_alias_entry_t *item)
{
   free_text(item->name);
   free_text(item->value);
}

void fill_c(const ApiCacheStatus &src, lftp_api_cache_status_t *dst)
{
   dst->enabled = src.enabled ? 1 : 0;
   dst->bytes_used = src.bytes_used;
   dst->entry_count = src.entry_count;
   dst->max_bytes = src.max_bytes;
   dst->expire = dup_text(src.expire);
   dst->expire_negative = dup_text(src.expire_negative);
   dst->cache_empty_listings = src.cache_empty_listings ? 1 : 0;
}

void clear_c(lftp_api_cache_status_t *item)
{
   free_text(item->expire);
   free_text(item->expire_negative);
}

void fill_c(const ApiFsOperation &src, lftp_api_fs_op_t *dst)
{
   dst->op_id = dup_text(src.op_id);
   dst->session_id = dup_text(src.session_id);
   dst->kind = src.kind;
   dst->state = src.state;
   dst->error_code = src.error_code;
   dst->error_message = dup_text(src.error_message);
   dst->entry_count = src.entry_count;
   dst->byte_count = src.byte_count;
   dst->items_ok = src.items_ok;
   dst->items_failed = src.items_failed;
   dst->truncated = src.truncated;
}

void clear_c(lftp_api_fs_op_t *item)
{
   free_text(item->op_id);
   free_text(item->session_id);
   free_text(item->error_message);
}

void fill_c(const ApiFsEntry &src, lftp_api_fs_entry_t *dst)
{
   dst->name = dup_text(src.name);
   dst->path = dup_text(src.path);
   dst->operable = src.operable ? 1 : 0;
   dst->type = src.type;
   dst->depth = src.depth;
   dst->has_size = src.has_size ? 1 : 0;
   dst->size = src.size;
   dst->has_mtime = src.has_mtime ? 1 : 0;
   dst->mtime = src.mtime;
   dst->mtime_precision = src.mtime_precision;
   dst->has_mode = src.has_mode ? 1 : 0;
   dst->mode = src.mode;
   dst->user = dup_text(src.user);
   dst->group = dup_text(src.group);
   dst->nlinks = src.nlinks;
   dst->link_target = dup_text(src.link_target);
   dst->du_files = src.du_files;
}

void clear_c(lftp_api_fs_entry_t *item)
{
   free_text(item->name);
   free_text(item->path);
   free_text(item->user);
   free_text(item->group);
   free_text(item->link_target);
}

void fill_c(const ApiFsItemError &src, lftp_api_fs_item_error_t *dst)
{
   dst->path = dup_text(src.path);
   dst->code = src.code;
   dst->message = dup_text(src.message);
   dst->sys_errno = src.sys_errno;
}

void clear_c(lftp_api_fs_item_error_t *item)
{
   free_text(item->path);
   free_text(item->message);
}

void fill_c(const ApiJobInfo &src, lftp_api_job_t *dst)
{
   dst->job_id = dup_text(src.id);
   dst->parent_id = dup_text(src.parent_id);
   dst->type = dup_text(src.type);
   dst->label = dup_text(src.label);
   dst->session_id = dup_text(src.session_id);
   dst->queue_id = dup_text(src.queue_id);
   dst->schedule_id = dup_text(src.schedule_id);
   dst->op_id = dup_text(src.op_id);
   dst->kind = src.kind;
   dst->state = src.state;
   dst->error_code = src.error_code;
   dst->error_message = dup_text(src.error_message);
   dst->created_ms = src.created_ms;
   dst->start_ms = src.start_ms;
   dst->end_ms = src.end_ms;
   dst->items_ok = src.items_ok;
   dst->items_failed = src.items_failed;
   dst->bytes_done = src.bytes_done;
   dst->bytes_total = src.bytes_total;
   dst->rate_bps = src.rate_bps;
   dst->eta_sec = src.eta_sec;
   dst->core = src.core ? 1 : 0;
}

void clear_c(lftp_api_job_t *item)
{
   free_text(item->job_id);
   free_text(item->parent_id);
   free_text(item->type);
   free_text(item->label);
   free_text(item->session_id);
   free_text(item->queue_id);
   free_text(item->schedule_id);
   free_text(item->op_id);
   free_text(item->error_message);
}

void fill_c(const ApiQueueInfo &src, lftp_api_queue_t *dst)
{
   dst->queue_id = dup_text(src.id);
   dst->name = dup_text(src.name);
   dst->frozen = src.frozen ? 1 : 0;
   dst->parallel = src.parallel;
   dst->waiting = src.waiting;
   dst->active = src.active;
}

void clear_c(lftp_api_queue_t *item)
{
   free_text(item->queue_id);
   free_text(item->name);
}

void fill_c(const ApiScheduleInfo &src, lftp_api_schedule_t *dst)
{
   dst->schedule_id = dup_text(src.id);
   dst->type = dup_text(src.type);
   dst->label = dup_text(src.label);
   dst->session_id = dup_text(src.session_id);
   dst->params.repeat = src.params.repeat ? 1 : 0;
   dst->params.at_sec = src.params.at_sec;
   dst->params.delay_ms = src.params.delay_ms;
   dst->params.max_count = src.params.max_count;
   dst->params.stop = static_cast<lftp_api_repeat_stop_t>(src.params.stop);
   dst->runs = src.runs;
   dst->last_job_id = dup_text(src.last_job_id);
   dst->last_state = src.last_state;
   dst->next_run_ms = src.next_run_ms;
   dst->ended = src.ended ? 1 : 0;
}

void clear_c(lftp_api_schedule_t *item)
{
   free_text(item->schedule_id);
   free_text(item->type);
   free_text(item->label);
   free_text(item->session_id);
   free_text(item->last_job_id);
}

void fill_c(const ApiEvent &src, lftp_api_event_t *dst)
{
   dst->seq = src.seq;
   dst->type = static_cast<lftp_api_event_type_t>(src.type);
   dst->time_ms = src.time_ms;
   dst->subject_id = dup_text(src.subject_id);
   dst->text = dup_text(src.text);
   dst->job_type = dup_text(src.job_type);
   dst->bytes_done = src.bytes_done;
   dst->bytes_total = src.bytes_total;
   dst->rate_bps = src.rate_bps;
   dst->eta_sec = src.eta_sec;
   dst->items_done = src.items_done;
   dst->items_total = src.items_total;
}

void clear_c(lftp_api_event_t *item)
{
   free_text(item->subject_id);
   free_text(item->text);
   free_text(item->job_type);
}

// Shared marshalling of one object or one array into a caller-owned C copy.
template<typename C, typename Cpp>
void export_one(const Cpp &src, C **out)
{
   C *c = static_cast<C *>(xmalloc(sizeof(C)));
   fill_c(src, c);
   *out = c;
}

template<typename C, typename Cpp>
ApiStatus export_array(xarray_p<Cpp> &items, C **out_items, size_t *out_count)
{
   int n = items.count();
   if(n <= 0) {
      items.truncate();
      return ApiStatus::Ok();
   }
   size_t count = static_cast<size_t>(n);
   if(count > (~static_cast<size_t>(0)) / sizeof(C)) {
      items.truncate();
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "list allocation overflow");
   }
   C *arr = static_cast<C *>(xmalloc(count * sizeof(C)));
   for(int i = 0; i < n; i++)
      fill_c(*items[i], &arr[i]);
   items.truncate();
   *out_items = arr;
   *out_count = count;
   return ApiStatus::Ok();
}

template<typename C>
void free_one(C *item)
{
   if(!item)
      return;
   clear_c(item);
   xfree(item);
}

template<typename C>
void free_array(C *items, size_t count)
{
   if(!items)
      return;
   for(size_t i = 0; i < count; i++)
      clear_c(&items[i]);
   xfree(items);
}

} // namespace

ApiContext::ApiContext()
   : policy(),
     events(),
     setting_watch(events),
     session_watch(events),
     settings(policy),
     bookmarks_cache(policy),
     sessions(policy, bookmarks_cache),
     filesystem(policy, sessions),
     jobs(filesystem, sessions, events),
     last_status(ApiStatus::Ok()),
     debug_level(0)
{
   FileAccess::ClassInit();
}

ApiContext::~ApiContext()
{
}

const char *ApiContext::LastErrorMessage() const
{
   if(last_status.ok())
      return "";
   const char *msg = last_status.message.get();
   return msg ? msg : "";
}

lftp_api_err_t ApiContext::RecordStatus(const ApiStatus &st)
{
   last_status = st;
   return st.code;
}

ApiStatus ApiContext::AllowTlsTrustMutation(bool allow)
{
   return policy.SetAllowTlsTrustMutation(allow);
}

ApiStatus ApiContext::AllowHostExec(bool allow)
{
   return policy.SetAllowHostExec(allow);
}

ApiStatus ApiContext::AllowLoginRouting(bool allow)
{
   return policy.SetAllowLoginRouting(allow);
}

ApiStatus ApiContext::ClearAllowedLocalDirs()
{
   return policy.ClearAllowedLocalDirs();
}

ApiStatus ApiContext::AddAllowedLocalDir(const char *dir_path)
{
   return policy.AddAllowedLocalDir(dir_path);
}

ApiStatus ApiContext::ClearAllowedProtocols()
{
   return policy.ClearAllowedProtocols();
}

ApiStatus ApiContext::AddAllowedProtocol(const char *proto)
{
   return policy.AddAllowedProtocol(proto);
}

void ApiContext::Seal()
{
   policy.Seal();
}

int ApiContext::Step()
{
   SMTask::Schedule();
   sessions.TickVerifications();
   filesystem.TickOperations();
   // Right after TickOperations(), with no call in between: item errors are masked
   // with the password that their session has when the job takes them.
   jobs.Tick();
   LookAtSessions();   // after everything that moves a connection from one object to another
   SMTask::CollectGarbage();
   PlanWakeUp();      // last: Schedule() empties what Block() waits for
   return SMTask::TaskCount();
}

ApiStatus ApiContext::EnableEvents(unsigned mask, long progress_ms)
{
   long ms = progress_ms;
   if(!ms)
      ms = JobQueueService::PROGRESS_DEFAULT_MS;
   if(ms < JobQueueService::PROGRESS_MIN_MS || ms > JobQueueService::PROGRESS_MAX_MS)
      return api_bad_arg("the progress interval is not 0 or 250 to 10000 ms", "progress_ms");
   ApiStatus st = events.Enable(mask);   // changes nothing when it refuses the mask
   if(!st.ok())
      return st;
   return jobs.SetProgressInterval(ms);
}

void ApiContext::DisableEvents()
{
   events.Disable();
   // the observer cannot see a disable that is undone before its next look
   session_watch.Restart();
}

void ApiContext::LookAtSessions()
{
   if(!session_watch.Begin())
      return;
   for(int i = 0; i < sessions.SessionCount(); i++) {
      const char *id = sessions.SessionIdAt(i);
      session_watch.See(id, api_connection_level(sessions.SessionAccessAt(i)));
      // only for sessions that exist: a closed one is gone, whatever still runs for it
      for(int j = 0; j < filesystem.AccessCount(); j++) {
         const char *owner = 0;
         const FileAccess *fa = filesystem.AccessAt(j, &owner);
         if(fa && !strcmp(owner, id))
            session_watch.See(id, api_connection_level(fa));
      }
   }
   session_watch.End();
}

void ApiContext::PlanWakeUp() const
{
   long long wait = jobs.NextWaitMs();
   const long long deadline = filesystem.NextDeadlineMs();
   if(deadline >= 0) {
      const long long now = fs_monotonic_ms();
      const long long left = deadline > now ? deadline - now : 0;
      if(wait < 0 || left < wait)
         wait = left;
   }
   const int step = filesystem.StepWaitMs();
   if(step >= 0 && (wait < 0 || step < wait))
      wait = step;
   // Timeout() takes microseconds in an int; a later step plans again.
   if(wait >= 0)
      SMTask::Timeout(static_cast<int>(wait > 60000 ? 60000 : wait));
}

ApiStatus ApiContext::GetSystemInfo(lftp_api_system_info_t *out_info) const
{
   if(!out_info) {
      return ApiStatus::Error(
         LFTP_API_ERR_INVALID_ARGUMENT,
         "output system info pointer is null",
         "out_info");
   }
   out_info->version = VERSION;
#ifdef WITH_MODULES
   out_info->with_modules = 1;
#else
   out_info->with_modules = 0;
#endif
#ifdef USE_SSL
   out_info->with_ssl = 1;
#else
   out_info->with_ssl = 0;
#endif
   out_info->policy_sealed = policy.IsSealed() ? 1 : 0;
   out_info->allow_tls_trust_mutation = policy.AllowsTlsTrustMutation() ? 1 : 0;
   out_info->allow_host_exec = policy.AllowsHostExec() ? 1 : 0;
   out_info->active_sm_tasks = SMTask::TaskCount();
   out_info->active_jobs = Job::NumberOfJobs();
   out_info->debug_level = debug_level;
   out_info->allowed_local_dir_count = policy.AllowedLocalDirCount();
   return ApiStatus::Ok();
}

ApiStatus ApiContext::SetDebugLevel(int new_level)
{
   if(!policy.IsSealed())
      policy.Seal();
   if(new_level < 0 || new_level > 10) {
      return ApiStatus::Error(
         LFTP_API_ERR_INVALID_ARGUMENT,
         "debug level must be between 0 and 10",
         "level");
   }
   // It writes log:enabled and log:level: the same question as for a client's
   // own write of them.
   ApiStatus access = policy.CheckSettingAccess("log:enabled");
   if(!access.ok())
      return access;
   if(new_level == 0) {
      ResMgr::Set("log:enabled", "debug", "no");
   } else {
      if(!Log::global)
         Log::global = new Log("debug");
      ResMgr::Set("log:level", "debug", xstring::format("%d", new_level));
      ResMgr::Set("log:enabled", "debug", "yes");
   }
   debug_level = new_level;
   return ApiStatus::Ok();
}

ApiStatus ApiContext::GetSetting(const char *name, const char *closure, ApiSettingEntry *out) const
{
   return settings.Get(name, closure, out);
}

ApiStatus ApiContext::ListSettings(bool include_defaults, xarray_p<ApiSettingEntry> &out) const
{
   return settings.List(include_defaults, out);
}

ApiStatus ApiContext::ListSettingsSchema(xarray_p<ApiSettingSchema> &out) const
{
   return settings.ListSchema(out);
}

ApiStatus ApiContext::SetSetting(const char *name, const char *closure, const char *value)
{
   if(!policy.IsSealed())
      policy.Seal();
   return settings.Set(name, closure, value);
}

ApiStatus ApiContext::UnsetSetting(const char *name, const char *closure)
{
   if(!policy.IsSealed())
      policy.Seal();
   return settings.Unset(name, closure);
}

ApiStatus ApiContext::ApplySettingsBatch(const ApiSettingMutation *items, int count)
{
   if(!policy.IsSealed())
      policy.Seal();
   return settings.ApplyBatch(items, count);
}

#define API_SEAL_FIRST() do { if(!policy.IsSealed()) policy.Seal(); } while(0)

ApiStatus ApiContext::OpenSession(const ApiSessionOpenParams &params, ApiSessionInfo *out)
{
   API_SEAL_FIRST();
   return sessions.OpenSession(params, out);
}

// A session call may rewrite or free the text `session_id` points to (it can be
// a field of `out`), so the calls below that use it afterwards work on a copy.
ApiStatus ApiContext::LoginSession(const char *session_id, const char *user, const char *password,
                                   bool verify, ApiSessionInfo *out)
{
   API_SEAL_FIRST();
   xstring_c id;
   id.set(session_id);
   ApiStatus st = sessions.LoginSession(id, user, password, verify, out);
   if(st.ok()) {
      jobs.ReleaseSession(id);      // first: it takes what its operations have
      filesystem.ReleaseSession(id, true);
   }
   return st;
}

ApiStatus ApiContext::AnonymousLoginSession(const char *session_id, bool verify, ApiSessionInfo *out)
{
   API_SEAL_FIRST();
   xstring_c id;
   id.set(session_id);
   ApiStatus st = sessions.AnonymousLoginSession(id, verify, out);
   if(st.ok()) {
      jobs.ReleaseSession(id);      // first: it takes what its operations have
      filesystem.ReleaseSession(id, true);
   }
   return st;
}

ApiStatus ApiContext::ChangeRemoteDir(const char *session_id, const char *remote_path, bool verify,
                                      ApiSessionInfo *out)
{
   API_SEAL_FIRST();
   return sessions.ChangeRemoteDir(session_id, remote_path, verify, out);
}

ApiStatus ApiContext::SetLocalDir(const char *session_id, const char *local_path, ApiSessionInfo *out)
{
   API_SEAL_FIRST();
   return sessions.SetLocalDir(session_id, local_path, out);
}

ApiStatus ApiContext::DisconnectIdleSession(const char *session_id, bool all_sessions)
{
   API_SEAL_FIRST();
   xstring_c id;
   id.set(session_id);
   ApiStatus st = sessions.DisconnectIdleSession(id, all_sessions);
   if(!st.ok())
      return st;
   if(!all_sessions) {
      filesystem.ReleaseSession(id, false);
      return st;
   }
   for(int i = 0; i < sessions.SessionCount(); i++)
      filesystem.ReleaseSession(sessions.SessionIdAt(i), false);
   return st;
}

ApiStatus ApiContext::CloseSession(const char *session_id, bool disconnect)
{
   API_SEAL_FIRST();
   xstring_c id;
   id.set(session_id);
   ApiStatus st = sessions.CloseSession(id, disconnect);
   if(st.ok()) {
      jobs.ReleaseSession(id);      // first: it takes what its operations have
      filesystem.ReleaseSession(id, true);
   }
   return st;
}

ApiStatus ApiContext::AssignSlotFromSession(const char *slot_name, const char *session_id, ApiSlotEntry *out)
{
   API_SEAL_FIRST();
   return sessions.AssignSlotFromSession(slot_name, session_id, out);
}

ApiStatus ApiContext::SetSlotUrl(const char *slot_name, const char *url, ApiSlotEntry *out)
{
   API_SEAL_FIRST();
   return sessions.SetSlotUrl(slot_name, url, out);
}

ApiStatus ApiContext::OpenSessionFromSlot(const char *slot_name, ApiSessionInfo *out)
{
   API_SEAL_FIRST();
   return sessions.OpenSessionFromSlot(slot_name, out);
}

ApiStatus ApiContext::DeleteSlot(const char *slot_name)
{
   API_SEAL_FIRST();
   return sessions.DeleteSlot(slot_name);
}

ApiStatus ApiContext::AdoptCachedSession(int pool_index, ApiSessionInfo *out)
{
   API_SEAL_FIRST();
   return sessions.AdoptCachedSession(pool_index, out);
}

ApiStatus ApiContext::CloseCachedSession(int pool_index)
{
   API_SEAL_FIRST();
   return sessions.CloseCachedSession(pool_index);
}

ApiStatus ApiContext::ClearCachedSessions(int *out_closed_count)
{
   API_SEAL_FIRST();
   return sessions.ClearCachedSessions(out_closed_count);
}

ApiStatus ApiContext::SetBookmark(const char *name, const char *url, bool save_password)
{
   API_SEAL_FIRST();
   return bookmarks_cache.SetBookmark(name, url, save_password);
}

ApiStatus ApiContext::DeleteBookmark(const char *name)
{
   API_SEAL_FIRST();
   return bookmarks_cache.DeleteBookmark(name);
}

ApiStatus ApiContext::SetAlias(const char *name, const char *value)
{
   API_SEAL_FIRST();
   return bookmarks_cache.SetAlias(name, value);
}

ApiStatus ApiContext::DeleteAlias(const char *name)
{
   API_SEAL_FIRST();
   return bookmarks_cache.DeleteAlias(name);
}

ApiStatus ApiContext::FlushCache()
{
   API_SEAL_FIRST();
   return bookmarks_cache.FlushCache();
}

ApiStatus ApiContext::ConfigureCache(int enable_tri, long max_bytes, const char *expire,
                                     const char *expire_negative, int cache_empty_tri)
{
   API_SEAL_FIRST();
   return bookmarks_cache.ConfigureCache(enable_tri, max_bytes, expire, expire_negative, cache_empty_tri);
}

ApiStatus ApiContext::StartJob(const lftp_api_action_t *action, ApiJobInfo *out)
{
   API_SEAL_FIRST();
   return jobs.StartJob(action, out);
}

ApiStatus ApiContext::KillJob(const char *job_id)
{
   API_SEAL_FIRST();
   return jobs.KillJob(job_id);
}

ApiStatus ApiContext::SuspendJob(const char *job_id)
{
   API_SEAL_FIRST();
   return jobs.SuspendJob(job_id);
}

ApiStatus ApiContext::ResumeJob(const char *job_id)
{
   API_SEAL_FIRST();
   return jobs.ResumeJob(job_id);
}

ApiStatus ApiContext::CreateQueue(const char *name, int parallel, bool frozen, ApiQueueInfo *out)
{
   API_SEAL_FIRST();
   return jobs.CreateQueue(name, parallel, frozen, out);
}

ApiStatus ApiContext::DeleteQueue(const char *queue_id)
{
   API_SEAL_FIRST();
   return jobs.DeleteQueue(queue_id);
}

ApiStatus ApiContext::AddItem(const char *queue_id, const lftp_api_action_t *action, long position,
                              ApiJobInfo *out)
{
   API_SEAL_FIRST();
   return jobs.AddItem(queue_id, action, position, out);
}

ApiStatus ApiContext::MoveItem(const char *job_id, const char *to_queue_id, long position)
{
   API_SEAL_FIRST();
   return jobs.MoveItem(job_id, to_queue_id, position);
}

ApiStatus ApiContext::DeleteItem(const char *job_id)
{
   API_SEAL_FIRST();
   return jobs.DeleteItem(job_id);
}

ApiStatus ApiContext::FreezeQueue(const char *queue_id)
{
   API_SEAL_FIRST();
   return jobs.FreezeQueue(queue_id);
}

ApiStatus ApiContext::StartQueue(const char *queue_id)
{
   API_SEAL_FIRST();
   return jobs.StartQueue(queue_id);
}

ApiStatus ApiContext::SetParallel(const char *queue_id, int n)
{
   API_SEAL_FIRST();
   return jobs.SetParallel(queue_id, n);
}

ApiStatus ApiContext::CreateSchedule(const lftp_api_action_t *action, const ApiScheduleParams &params,
                                     ApiScheduleInfo *out)
{
   API_SEAL_FIRST();
   return jobs.CreateSchedule(action, params, out);
}

ApiStatus ApiContext::DeleteSchedule(const char *schedule_id)
{
   API_SEAL_FIRST();
   return jobs.DeleteSchedule(schedule_id);
}

#undef API_SEAL_FIRST

} // namespace lftp_api

struct lftp_api_ctx {
   lftp_api::ApiContext impl;
};

namespace {

lftp_api_err_t reject_null_out(lftp_api_ctx_t *ctx, const char *field)
{
   return ctx->impl.RecordStatus(
      lftp_api::ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "output pointer must not be null", field));
}

// Prologue of a C function with one output: zero it first (even for a NULL ctx,
// as api.h promises), then refuse a NULL ctx or NULL output.
template<typename T>
lftp_api_err_t begin_one(lftp_api_ctx_t *ctx, T *out, const char *field)
{
   if(out)
      *out = 0;
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   if(!out)
      return reject_null_out(ctx, field);
   return LFTP_API_OK;
}

// The same for a function returning a list: every non-NULL output is zeroed.
template<typename T>
lftp_api_err_t begin_list(lftp_api_ctx_t *ctx, T **out_items, size_t *out_count)
{
   if(out_items)
      *out_items = 0;
   if(out_count)
      *out_count = 0;
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   if(!out_items || !out_count)
      return reject_null_out(ctx, !out_items ? "out_items" : "out_count");
   return LFTP_API_OK;
}

template<typename C, typename Cpp>
lftp_api_err_t return_one(lftp_api_ctx_t *ctx, const lftp_api::ApiStatus &st, const Cpp &src, C **out)
{
   if(st.ok())
      lftp_api::export_one(src, out);
   return ctx->impl.RecordStatus(st);
}

template<typename C, typename Cpp>
lftp_api_err_t return_array(lftp_api_ctx_t *ctx, lftp_api::ApiStatus st, xarray_p<Cpp> &items,
                            C **out_items, size_t *out_count)
{
   if(st.ok())
      st = lftp_api::export_array(items, out_items, out_count);
   else
      items.truncate();
   return ctx->impl.RecordStatus(st);
}

// Every filesystem start: zero the output, refuse a NULL ctx, output, params or
// session id (none of which seals), then seal. What the values mean is the
// service's business.
lftp_api_err_t begin_start(lftp_api_ctx_t *ctx, const char *session_id, const void *params,
                           lftp_api_fs_op_t **out_op)
{
   lftp_api_err_t rc = begin_one(ctx, out_op, "out_op");
   if(rc != LFTP_API_OK)
      return rc;
   if(!params) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "params pointer is null", "params"));
   }
   if(!session_id) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "session id is required", "session_id"));
   }
   ctx->impl.Seal();
   return LFTP_API_OK;
}

template<typename P>
lftp_api_err_t start_fs(lftp_api_ctx_t *ctx, const char *session_id, const P *params, lftp_api_fs_op_t **out_op,
                        lftp_api::ApiStatus (lftp_api::FilesystemService::*start)(const char *, const P &,
                                                                                  lftp_api::ApiFsOperation *))
{
   lftp_api_err_t rc = begin_start(ctx, session_id, params, out_op);
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiFsOperation op;
   lftp_api::ApiStatus st = (ctx->impl.Filesystem().*start)(session_id, *params, &op);
   return return_one(ctx, st, op, out_op);
}

// The changes also take FsStartOptions, which the C functions do not offer.
template<typename P>
lftp_api_err_t start_fs(lftp_api_ctx_t *ctx, const char *session_id, const P *params, lftp_api_fs_op_t **out_op,
                        lftp_api::ApiStatus (lftp_api::FilesystemService::*start)(const char *, const P &,
                                                                                  lftp_api::ApiFsOperation *,
                                                                                  const lftp_api::FsStartOptions *))
{
   lftp_api_err_t rc = begin_start(ctx, session_id, params, out_op);
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiFsOperation op;
   lftp_api::ApiStatus st = (ctx->impl.Filesystem().*start)(session_id, *params, &op, 0);
   return return_one(ctx, st, op, out_op);
}

// A call that changes the job or queue that one id names: a NULL ctx or id is
// refused without sealing.
lftp_api_err_t control_by_id(lftp_api_ctx_t *ctx, const char *id,
                             lftp_api::ApiStatus (lftp_api::ApiContext::*control)(const char *),
                             const char *what, const char *field)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   if(!id)
      return ctx->impl.RecordStatus(lftp_api::ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, what, field));
   return ctx->impl.RecordStatus((ctx->impl.*control)(id));
}

lftp_api_err_t control_job(lftp_api_ctx_t *ctx, const char *job_id,
                           lftp_api::ApiStatus (lftp_api::ApiContext::*control)(const char *))
{
   return control_by_id(ctx, job_id, control, "job id is required", "job_id");
}

lftp_api_err_t control_queue(lftp_api_ctx_t *ctx, const char *queue_id,
                             lftp_api::ApiStatus (lftp_api::ApiContext::*control)(const char *))
{
   return control_by_id(ctx, queue_id, control, "queue id is required", "queue_id");
}

// The public values are those of the services.
#define SAME_VALUE(c_name, cpp_name) \
   static_assert(static_cast<int>(c_name) == static_cast<int>(lftp_api::cpp_name), "public value of " #cpp_name)
SAME_VALUE(LFTP_API_REPEAT_ALWAYS, API_REPEAT_ALWAYS);
SAME_VALUE(LFTP_API_REPEAT_UNTIL_OK, API_REPEAT_UNTIL_OK);
SAME_VALUE(LFTP_API_REPEAT_WHILE_OK, API_REPEAT_WHILE_OK);
SAME_VALUE(LFTP_API_EVENT_JOB_CREATED, API_EVENT_JOB_CREATED);
SAME_VALUE(LFTP_API_EVENT_JOB_STATE_CHANGED, API_EVENT_JOB_STATE_CHANGED);
SAME_VALUE(LFTP_API_EVENT_JOB_PROGRESS, API_EVENT_JOB_PROGRESS);
SAME_VALUE(LFTP_API_EVENT_JOB_COMPLETED, API_EVENT_JOB_COMPLETED);
SAME_VALUE(LFTP_API_EVENT_JOB_FAILED, API_EVENT_JOB_FAILED);
SAME_VALUE(LFTP_API_EVENT_QUEUE_UPDATED, API_EVENT_QUEUE_UPDATED);
SAME_VALUE(LFTP_API_EVENT_SETTING_CHANGED, API_EVENT_SETTING_CHANGED);
SAME_VALUE(LFTP_API_EVENT_SESSION_CONNECTED, API_EVENT_SESSION_CONNECTED);
SAME_VALUE(LFTP_API_EVENT_SESSION_DISCONNECTED, API_EVENT_SESSION_DISCONNECTED);
SAME_VALUE(LFTP_API_EVENT_ALL, API_EVENT_ALL);
#undef SAME_VALUE

} // namespace

extern "C" {

lftp_api_ctx_t *lftp_api_ctx_create(void)
{
   return new lftp_api_ctx();
}

void lftp_api_ctx_destroy(lftp_api_ctx_t *ctx)
{
   if(!ctx)
      return;
   delete ctx;
   // Release the deleted sessions' sockets and children now, not on the next Step. Freeing a
   // connected FTP session (ftp:use-quit) happens inside the pass, and ~Connection then queues
   // its send/receive buffers (they may hold PASS bytes) behind the pass's saved list position,
   // so one pass misses them. Collect until a pass deletes nothing; running or referenced tasks
   // are skipped, so this ends.
   while(SMTask::CollectGarbage() > 0) {}
}

const char *lftp_api_last_error_message(const lftp_api_ctx_t *ctx)
{
   if(!ctx)
      return "";
   return ctx->impl.LastErrorMessage();
}

lftp_api_err_t lftp_api_policy_allow_tls_trust_mutation(lftp_api_ctx_t *ctx, int allow)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.AllowTlsTrustMutation(allow != 0));
}

lftp_api_err_t lftp_api_policy_allow_host_exec(lftp_api_ctx_t *ctx, int allow)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.AllowHostExec(allow != 0));
}

lftp_api_err_t lftp_api_policy_allow_login_routing(lftp_api_ctx_t *ctx, int allow)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.AllowLoginRouting(allow != 0));
}

lftp_api_err_t lftp_api_policy_clear_allowed_local_dirs(lftp_api_ctx_t *ctx)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.ClearAllowedLocalDirs());
}

lftp_api_err_t lftp_api_policy_add_allowed_local_dir(lftp_api_ctx_t *ctx, const char *dir_path)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.AddAllowedLocalDir(dir_path));
}

void lftp_api_ctx_seal(lftp_api_ctx_t *ctx)
{
   if(!ctx)
      return;
   ctx->impl.Seal();
}

int lftp_api_ctx_step(lftp_api_ctx_t *ctx)
{
   if(!ctx)
      return -1;
   return ctx->impl.Step();
}

lftp_api_err_t lftp_api_system_get_info(lftp_api_ctx_t *ctx, lftp_api_system_info_t *out_info)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.GetSystemInfo(out_info));
}

lftp_api_err_t lftp_api_system_set_debug_level(lftp_api_ctx_t *ctx, int level)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.SetDebugLevel(level));
}

lftp_api_err_t lftp_api_settings_get(
   lftp_api_ctx_t *ctx, const char *name, const char *closure,
   lftp_api_setting_entry_t **out_entry)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   if(!out_entry) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(
            LFTP_API_ERR_INVALID_ARGUMENT,
            "out_entry pointer is null",
            "out_entry"));
   }
   *out_entry = 0;

   lftp_api::ApiSettingEntry cpp_entry;
   lftp_api::ApiStatus st = ctx->impl.GetSetting(name, closure, &cpp_entry);
   if(!st.ok())
      return ctx->impl.RecordStatus(st);

   lftp_api_setting_entry_t *c_entry = static_cast<lftp_api_setting_entry_t *>(
      xmalloc(sizeof(lftp_api_setting_entry_t)));
   lftp_api::populate_c_setting_entry(cpp_entry, c_entry);
   *out_entry = c_entry;
   return ctx->impl.RecordStatus(lftp_api::ApiStatus::Ok());
}

void lftp_api_setting_entry_free(lftp_api_setting_entry_t *entry)
{
   if(!entry)
      return;
   lftp_api::clear_c_setting_entry(entry);
   xfree(entry);
}

lftp_api_err_t lftp_api_settings_list(
   lftp_api_ctx_t *ctx, int include_defaults,
   lftp_api_setting_entry_t **out_items, size_t *out_count)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   if(out_items)
      *out_items = 0;
   if(out_count)
      *out_count = 0;
   if(!out_items || !out_count) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(
            LFTP_API_ERR_INVALID_ARGUMENT,
            "output list pointers must not be null",
            !out_items ? "out_items" : "out_count"));
   }

   xarray_p<lftp_api::ApiSettingEntry> cpp_items;
   lftp_api::ApiStatus st = ctx->impl.ListSettings(include_defaults != 0, cpp_items);
   if(!st.ok()) {
      cpp_items.truncate();
      return ctx->impl.RecordStatus(st);
   }

   int n = cpp_items.count();
   if(n <= 0) {
      cpp_items.truncate();
      *out_items = 0;
      *out_count = 0;
      return ctx->impl.RecordStatus(lftp_api::ApiStatus::Ok());
   }

   size_t count = static_cast<size_t>(n);
   if(count > (~static_cast<size_t>(0)) / sizeof(lftp_api_setting_entry_t)) {
      cpp_items.truncate();
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(LFTP_API_ERR_INTERNAL, "setting list allocation overflow"));
   }

   lftp_api_setting_entry_t *arr = static_cast<lftp_api_setting_entry_t *>(
      xmalloc(count * sizeof(lftp_api_setting_entry_t)));
   for(int i = 0; i < n; i++)
      lftp_api::populate_c_setting_entry(*cpp_items[i], &arr[i]);
   cpp_items.truncate();

   *out_items = arr;
   *out_count = count;
   return ctx->impl.RecordStatus(lftp_api::ApiStatus::Ok());
}

void lftp_api_setting_entry_array_free(lftp_api_setting_entry_t *items, size_t count)
{
   if(!items)
      return;
   for(size_t i = 0; i < count; i++)
      lftp_api::clear_c_setting_entry(&items[i]);
   xfree(items);
}

lftp_api_err_t lftp_api_settings_list_schema(
   lftp_api_ctx_t *ctx,
   lftp_api_setting_schema_t **out_items, size_t *out_count)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   if(out_items)
      *out_items = 0;
   if(out_count)
      *out_count = 0;
   if(!out_items || !out_count) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(
            LFTP_API_ERR_INVALID_ARGUMENT,
            "output schema pointers must not be null",
            !out_items ? "out_items" : "out_count"));
   }

   xarray_p<lftp_api::ApiSettingSchema> cpp_items;
   lftp_api::ApiStatus st = ctx->impl.ListSettingsSchema(cpp_items);
   if(!st.ok()) {
      cpp_items.truncate();
      return ctx->impl.RecordStatus(st);
   }

   int n = cpp_items.count();
   if(n <= 0) {
      cpp_items.truncate();
      *out_items = 0;
      *out_count = 0;
      return ctx->impl.RecordStatus(lftp_api::ApiStatus::Ok());
   }

   size_t count = static_cast<size_t>(n);
   if(count > (~static_cast<size_t>(0)) / sizeof(lftp_api_setting_schema_t)) {
      cpp_items.truncate();
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(LFTP_API_ERR_INTERNAL, "setting schema allocation overflow"));
   }

   lftp_api_setting_schema_t *arr = static_cast<lftp_api_setting_schema_t *>(
      xmalloc(count * sizeof(lftp_api_setting_schema_t)));
   for(int i = 0; i < n; i++)
      lftp_api::populate_c_setting_schema(*cpp_items[i], &arr[i]);
   cpp_items.truncate();

   *out_items = arr;
   *out_count = count;
   return ctx->impl.RecordStatus(lftp_api::ApiStatus::Ok());
}

void lftp_api_setting_schema_array_free(lftp_api_setting_schema_t *items, size_t count)
{
   if(!items)
      return;
   for(size_t i = 0; i < count; i++)
      lftp_api::clear_c_setting_schema(&items[i]);
   xfree(items);
}

lftp_api_err_t lftp_api_settings_set(
   lftp_api_ctx_t *ctx, const char *name, const char *closure, const char *value)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.SetSetting(name, closure, value));
}

lftp_api_err_t lftp_api_settings_unset(
   lftp_api_ctx_t *ctx, const char *name, const char *closure)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.UnsetSetting(name, closure));
}

lftp_api_err_t lftp_api_settings_apply_batch(
   lftp_api_ctx_t *ctx, const lftp_api_setting_mutation_t *items, size_t count)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   ctx->impl.Seal();
   if(count > static_cast<size_t>(INT_MAX)) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(
            LFTP_API_ERR_INVALID_ARGUMENT,
            "batch item count exceeds maximum",
            "count"));
   }
   if(count == 0)
      return ctx->impl.RecordStatus(ctx->impl.ApplySettingsBatch(0, 0));
   if(!items) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(
            LFTP_API_ERR_INVALID_ARGUMENT,
            "batch items pointer is null",
            "items"));
   }

   lftp_api::ScopedArray<lftp_api::ApiSettingMutation> mutations(count);
   for(size_t i = 0; i < count; i++) {
      mutations[i].name.set(items[i].name);
      mutations[i].closure.set(items[i].closure);
      mutations[i].value.set(items[i].value);
      mutations[i].unset = (items[i].unset != 0);
   }
   return ctx->impl.RecordStatus(
      ctx->impl.ApplySettingsBatch(mutations.get(), static_cast<int>(count)));
}

lftp_api_err_t lftp_api_policy_clear_allowed_protocols(lftp_api_ctx_t *ctx)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.ClearAllowedProtocols());
}

lftp_api_err_t lftp_api_policy_add_allowed_protocol(lftp_api_ctx_t *ctx, const char *proto)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.AddAllowedProtocol(proto));
}

lftp_api_err_t lftp_api_session_open(
   lftp_api_ctx_t *ctx, const lftp_api_session_open_params_t *params,
   lftp_api_session_info_t **out_info)
{
   lftp_api_err_t rc = begin_one(ctx, out_info, "out_info");
   if(rc != LFTP_API_OK)
      return rc;
   if(!params) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "params pointer is null", "params"));
   }
   lftp_api::ApiSessionOpenParams p;
   p.url_or_host.set(params->url_or_host);
   p.proto.set(params->proto);
   p.port.set(params->port);
   p.user.set(params->user);
   p.password.set(params->password);
   p.has_password = (params->password != 0);
   p.anonymous = (params->anonymous != 0);
   p.no_bookmark = (params->no_bookmark != 0);
   p.slot_name.set(params->slot_name);
   p.verify = (params->verify != 0);

   lftp_api::ApiSessionInfo info;
   lftp_api::ApiStatus st = ctx->impl.OpenSession(p, &info);
   return return_one(ctx, st, info, out_info);
}

lftp_api_err_t lftp_api_session_get(
   lftp_api_ctx_t *ctx, const char *session_id, lftp_api_session_info_t **out_info)
{
   lftp_api_err_t rc = begin_one(ctx, out_info, "out_info");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiSessionInfo info;
   lftp_api::ApiStatus st = ctx->impl.Sessions().GetSession(session_id, &info);
   return return_one(ctx, st, info, out_info);
}

lftp_api_err_t lftp_api_session_list(
   lftp_api_ctx_t *ctx, lftp_api_session_info_t **out_items, size_t *out_count)
{
   lftp_api_err_t rc = begin_list(ctx, out_items, out_count);
   if(rc != LFTP_API_OK)
      return rc;
   xarray_p<lftp_api::ApiSessionInfo> items;
   lftp_api::ApiStatus st = ctx->impl.Sessions().ListSessions(items);
   return return_array(ctx, st, items, out_items, out_count);
}

lftp_api_err_t lftp_api_session_login(
   lftp_api_ctx_t *ctx, const char *session_id,
   const char *user, const char *password, int verify,
   lftp_api_session_info_t **out_info)
{
   lftp_api_err_t rc = begin_one(ctx, out_info, "out_info");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiSessionInfo info;
   lftp_api::ApiStatus st = ctx->impl.LoginSession(session_id, user, password, verify != 0, &info);
   return return_one(ctx, st, info, out_info);
}

lftp_api_err_t lftp_api_session_anon(
   lftp_api_ctx_t *ctx, const char *session_id, int verify,
   lftp_api_session_info_t **out_info)
{
   lftp_api_err_t rc = begin_one(ctx, out_info, "out_info");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiSessionInfo info;
   lftp_api::ApiStatus st = ctx->impl.AnonymousLoginSession(session_id, verify != 0, &info);
   return return_one(ctx, st, info, out_info);
}

lftp_api_err_t lftp_api_session_cd(
   lftp_api_ctx_t *ctx, const char *session_id,
   const char *remote_path, int verify,
   lftp_api_session_info_t **out_info)
{
   lftp_api_err_t rc = begin_one(ctx, out_info, "out_info");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiSessionInfo info;
   lftp_api::ApiStatus st = ctx->impl.ChangeRemoteDir(session_id, remote_path, verify != 0, &info);
   return return_one(ctx, st, info, out_info);
}

lftp_api_err_t lftp_api_session_lcd(
   lftp_api_ctx_t *ctx, const char *session_id,
   const char *local_path,
   lftp_api_session_info_t **out_info)
{
   lftp_api_err_t rc = begin_one(ctx, out_info, "out_info");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiSessionInfo info;
   lftp_api::ApiStatus st = ctx->impl.SetLocalDir(session_id, local_path, &info);
   return return_one(ctx, st, info, out_info);
}

lftp_api_err_t lftp_api_session_disconnect_idle(
   lftp_api_ctx_t *ctx, const char *session_id, int all_sessions)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.DisconnectIdleSession(session_id, all_sessions != 0));
}

lftp_api_err_t lftp_api_session_close(
   lftp_api_ctx_t *ctx, const char *session_id, int disconnect)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.CloseSession(session_id, disconnect != 0));
}

void lftp_api_session_info_free(lftp_api_session_info_t *info)
{
   lftp_api::free_one(info);
}

void lftp_api_session_info_array_free(lftp_api_session_info_t *items, size_t count)
{
   lftp_api::free_array(items, count);
}

lftp_api_err_t lftp_api_slot_list(
   lftp_api_ctx_t *ctx, lftp_api_slot_entry_t **out_items, size_t *out_count)
{
   lftp_api_err_t rc = begin_list(ctx, out_items, out_count);
   if(rc != LFTP_API_OK)
      return rc;
   xarray_p<lftp_api::ApiSlotEntry> items;
   lftp_api::ApiStatus st = ctx->impl.Sessions().ListSlots(items);
   return return_array(ctx, st, items, out_items, out_count);
}

lftp_api_err_t lftp_api_slot_get(
   lftp_api_ctx_t *ctx, const char *slot_name, lftp_api_slot_entry_t **out_entry)
{
   lftp_api_err_t rc = begin_one(ctx, out_entry, "out_entry");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiSlotEntry entry;
   lftp_api::ApiStatus st = ctx->impl.Sessions().GetSlot(slot_name, &entry);
   return return_one(ctx, st, entry, out_entry);
}

lftp_api_err_t lftp_api_slot_assign_session(
   lftp_api_ctx_t *ctx, const char *slot_name, const char *session_id,
   lftp_api_slot_entry_t **out_entry)
{
   lftp_api_err_t rc = begin_one(ctx, out_entry, "out_entry");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiSlotEntry entry;
   lftp_api::ApiStatus st = ctx->impl.AssignSlotFromSession(slot_name, session_id, &entry);
   return return_one(ctx, st, entry, out_entry);
}

lftp_api_err_t lftp_api_slot_set_url(
   lftp_api_ctx_t *ctx, const char *slot_name, const char *url,
   lftp_api_slot_entry_t **out_entry)
{
   lftp_api_err_t rc = begin_one(ctx, out_entry, "out_entry");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiSlotEntry entry;
   lftp_api::ApiStatus st = ctx->impl.SetSlotUrl(slot_name, url, &entry);
   return return_one(ctx, st, entry, out_entry);
}

lftp_api_err_t lftp_api_slot_open_session(
   lftp_api_ctx_t *ctx, const char *slot_name, lftp_api_session_info_t **out_info)
{
   lftp_api_err_t rc = begin_one(ctx, out_info, "out_info");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiSessionInfo info;
   lftp_api::ApiStatus st = ctx->impl.OpenSessionFromSlot(slot_name, &info);
   return return_one(ctx, st, info, out_info);
}

lftp_api_err_t lftp_api_slot_delete(lftp_api_ctx_t *ctx, const char *slot_name)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.DeleteSlot(slot_name));
}

void lftp_api_slot_entry_free(lftp_api_slot_entry_t *entry)
{
   lftp_api::free_one(entry);
}

void lftp_api_slot_entry_array_free(lftp_api_slot_entry_t *items, size_t count)
{
   lftp_api::free_array(items, count);
}

lftp_api_err_t lftp_api_scache_list(
   lftp_api_ctx_t *ctx, lftp_api_scache_entry_t **out_items, size_t *out_count)
{
   lftp_api_err_t rc = begin_list(ctx, out_items, out_count);
   if(rc != LFTP_API_OK)
      return rc;
   xarray_p<lftp_api::ApiCachedSessionEntry> items;
   lftp_api::ApiStatus st = ctx->impl.Sessions().ListCachedSessions(items);
   return return_array(ctx, st, items, out_items, out_count);
}

lftp_api_err_t lftp_api_scache_adopt(
   lftp_api_ctx_t *ctx, int pool_index, lftp_api_session_info_t **out_info)
{
   lftp_api_err_t rc = begin_one(ctx, out_info, "out_info");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiSessionInfo info;
   lftp_api::ApiStatus st = ctx->impl.AdoptCachedSession(pool_index, &info);
   return return_one(ctx, st, info, out_info);
}

lftp_api_err_t lftp_api_scache_close(lftp_api_ctx_t *ctx, int pool_index)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.CloseCachedSession(pool_index));
}

lftp_api_err_t lftp_api_scache_clear(lftp_api_ctx_t *ctx, int *out_closed_count)
{
   lftp_api_err_t rc = begin_one(ctx, out_closed_count, "out_closed_count");
   if(rc != LFTP_API_OK)
      return rc;
   return ctx->impl.RecordStatus(ctx->impl.ClearCachedSessions(out_closed_count));
}

void lftp_api_scache_entry_array_free(lftp_api_scache_entry_t *items, size_t count)
{
   lftp_api::free_array(items, count);
}

lftp_api_err_t lftp_api_bookmark_list(
   lftp_api_ctx_t *ctx, lftp_api_bookmark_entry_t **out_items, size_t *out_count)
{
   lftp_api_err_t rc = begin_list(ctx, out_items, out_count);
   if(rc != LFTP_API_OK)
      return rc;
   xarray_p<lftp_api::ApiBookmarkEntry> items;
   lftp_api::ApiStatus st = ctx->impl.BookmarksAliasesCache().ListBookmarks(items);
   return return_array(ctx, st, items, out_items, out_count);
}

lftp_api_err_t lftp_api_bookmark_get(
   lftp_api_ctx_t *ctx, const char *name, lftp_api_bookmark_entry_t **out_entry)
{
   lftp_api_err_t rc = begin_one(ctx, out_entry, "out_entry");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiBookmarkEntry entry;
   lftp_api::ApiStatus st = ctx->impl.BookmarksAliasesCache().GetBookmark(name, &entry);
   return return_one(ctx, st, entry, out_entry);
}

lftp_api_err_t lftp_api_bookmark_set(
   lftp_api_ctx_t *ctx, const char *name, const char *url, int save_password)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.SetBookmark(name, url, save_password != 0));
}

lftp_api_err_t lftp_api_bookmark_delete(lftp_api_ctx_t *ctx, const char *name)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.DeleteBookmark(name));
}

void lftp_api_bookmark_entry_free(lftp_api_bookmark_entry_t *entry)
{
   lftp_api::free_one(entry);
}

void lftp_api_bookmark_entry_array_free(lftp_api_bookmark_entry_t *items, size_t count)
{
   lftp_api::free_array(items, count);
}

lftp_api_err_t lftp_api_alias_list(
   lftp_api_ctx_t *ctx, lftp_api_alias_entry_t **out_items, size_t *out_count)
{
   lftp_api_err_t rc = begin_list(ctx, out_items, out_count);
   if(rc != LFTP_API_OK)
      return rc;
   xarray_p<lftp_api::ApiAliasEntry> items;
   lftp_api::ApiStatus st = ctx->impl.BookmarksAliasesCache().ListAliases(items);
   return return_array(ctx, st, items, out_items, out_count);
}

lftp_api_err_t lftp_api_alias_get(
   lftp_api_ctx_t *ctx, const char *name, lftp_api_alias_entry_t **out_entry)
{
   lftp_api_err_t rc = begin_one(ctx, out_entry, "out_entry");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiAliasEntry entry;
   lftp_api::ApiStatus st = ctx->impl.BookmarksAliasesCache().GetAlias(name, &entry);
   return return_one(ctx, st, entry, out_entry);
}

lftp_api_err_t lftp_api_alias_set(
   lftp_api_ctx_t *ctx, const char *name, const char *value)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.SetAlias(name, value));
}

lftp_api_err_t lftp_api_alias_delete(lftp_api_ctx_t *ctx, const char *name)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.DeleteAlias(name));
}

void lftp_api_alias_entry_free(lftp_api_alias_entry_t *entry)
{
   lftp_api::free_one(entry);
}

void lftp_api_alias_entry_array_free(lftp_api_alias_entry_t *items, size_t count)
{
   lftp_api::free_array(items, count);
}

lftp_api_err_t lftp_api_cache_get_status(
   lftp_api_ctx_t *ctx, lftp_api_cache_status_t **out_status)
{
   lftp_api_err_t rc = begin_one(ctx, out_status, "out_status");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiCacheStatus status;
   lftp_api::ApiStatus st = ctx->impl.BookmarksAliasesCache().GetCacheStatus(&status);
   return return_one(ctx, st, status, out_status);
}

void lftp_api_cache_status_free(lftp_api_cache_status_t *status)
{
   lftp_api::free_one(status);
}

lftp_api_err_t lftp_api_cache_flush(lftp_api_ctx_t *ctx)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.FlushCache());
}

lftp_api_err_t lftp_api_cache_configure(
   lftp_api_ctx_t *ctx, const lftp_api_cache_config_t *config)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   if(!config) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "config pointer is null", "config"));
   }
   return ctx->impl.RecordStatus(ctx->impl.ConfigureCache(
      config->enable_tri, config->max_bytes, config->expire, config->expire_negative,
      config->cache_empty_tri));
}

// Filesystem operations. Only a start seals; reading, cancel and release do not.
lftp_api_err_t lftp_api_fs_list(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_list_params_t *params, lftp_api_fs_op_t **out_op)
{
   return start_fs(ctx, session_id, params, out_op, &lftp_api::FilesystemService::StartList);
}

lftp_api_err_t lftp_api_fs_find(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_find_params_t *params, lftp_api_fs_op_t **out_op)
{
   return start_fs(ctx, session_id, params, out_op, &lftp_api::FilesystemService::StartFind);
}

lftp_api_err_t lftp_api_fs_du(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_du_params_t *params, lftp_api_fs_op_t **out_op)
{
   return start_fs(ctx, session_id, params, out_op, &lftp_api::FilesystemService::StartDu);
}

lftp_api_err_t lftp_api_fs_glob(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_glob_params_t *params, lftp_api_fs_op_t **out_op)
{
   lftp_api_err_t rc = begin_start(ctx, session_id, params, out_op);
   if(rc != LFTP_API_OK)
      return rc;
   // A C caller can put any int into an enum field, and C++ may not even load
   // one that is out of range: look at the bytes before anything reads it.
   int type = 0;
   static_assert(sizeof(params->type) == sizeof(type), "the enum is an int");
   memcpy(&type, &params->type, sizeof(type));
   if(type < LFTP_API_FS_GLOB_ANY || type > LFTP_API_FS_GLOB_DIRS) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "unknown type", "type"));
   }
   lftp_api::ApiFsOperation op;
   lftp_api::ApiStatus st = ctx->impl.Filesystem().StartGlob(session_id, *params, &op);
   return return_one(ctx, st, op, out_op);
}

lftp_api_err_t lftp_api_fs_cat(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_cat_params_t *params, lftp_api_fs_op_t **out_op)
{
   return start_fs(ctx, session_id, params, out_op, &lftp_api::FilesystemService::StartCat);
}

lftp_api_err_t lftp_api_fs_mkdir(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_paths_params_t *params, lftp_api_fs_op_t **out_op)
{
   return start_fs(ctx, session_id, params, out_op, &lftp_api::FilesystemService::StartMkdir);
}

lftp_api_err_t lftp_api_fs_rmdir(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_paths_params_t *params, lftp_api_fs_op_t **out_op)
{
   return start_fs(ctx, session_id, params, out_op, &lftp_api::FilesystemService::StartRmdir);
}

lftp_api_err_t lftp_api_fs_rm(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_rm_params_t *params, lftp_api_fs_op_t **out_op)
{
   return start_fs(ctx, session_id, params, out_op, &lftp_api::FilesystemService::StartRm);
}

lftp_api_err_t lftp_api_fs_mv(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_mv_params_t *params, lftp_api_fs_op_t **out_op)
{
   return start_fs(ctx, session_id, params, out_op, &lftp_api::FilesystemService::StartMv);
}

lftp_api_err_t lftp_api_fs_mmv(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_mmv_params_t *params, lftp_api_fs_op_t **out_op)
{
   return start_fs(ctx, session_id, params, out_op, &lftp_api::FilesystemService::StartMmv);
}

lftp_api_err_t lftp_api_fs_ln(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_ln_params_t *params, lftp_api_fs_op_t **out_op)
{
   return start_fs(ctx, session_id, params, out_op, &lftp_api::FilesystemService::StartLn);
}

lftp_api_err_t lftp_api_fs_chmod(
   lftp_api_ctx_t *ctx, const char *session_id,
   const lftp_api_fs_chmod_params_t *params, lftp_api_fs_op_t **out_op)
{
   return start_fs(ctx, session_id, params, out_op, &lftp_api::FilesystemService::StartChmod);
}

lftp_api_err_t lftp_api_fs_op_get(
   lftp_api_ctx_t *ctx, const char *op_id, lftp_api_fs_op_t **out_op)
{
   lftp_api_err_t rc = begin_one(ctx, out_op, "out_op");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiFsOperation op;
   lftp_api::ApiStatus st = ctx->impl.Filesystem().GetOperation(op_id, &op);
   return return_one(ctx, st, op, out_op);
}

lftp_api_err_t lftp_api_fs_op_list(
   lftp_api_ctx_t *ctx, lftp_api_fs_op_t **out_items, size_t *out_count)
{
   lftp_api_err_t rc = begin_list(ctx, out_items, out_count);
   if(rc != LFTP_API_OK)
      return rc;
   xarray_p<lftp_api::ApiFsOperation> items;
   lftp_api::ApiStatus st = ctx->impl.Filesystem().ListOperations(items);
   return return_array(ctx, st, items, out_items, out_count);
}

lftp_api_err_t lftp_api_fs_op_entries(
   lftp_api_ctx_t *ctx, const char *op_id, long offset, long max_count,
   lftp_api_fs_entry_t **out_items, size_t *out_count)
{
   lftp_api_err_t rc = begin_list(ctx, out_items, out_count);
   if(rc != LFTP_API_OK)
      return rc;
   xarray_p<lftp_api::ApiFsEntry> items;
   lftp_api::ApiStatus st = ctx->impl.Filesystem().GetEntries(op_id, offset, max_count, items);
   return return_array(ctx, st, items, out_items, out_count);
}

lftp_api_err_t lftp_api_fs_op_errors(
   lftp_api_ctx_t *ctx, const char *op_id,
   lftp_api_fs_item_error_t **out_items, size_t *out_count)
{
   lftp_api_err_t rc = begin_list(ctx, out_items, out_count);
   if(rc != LFTP_API_OK)
      return rc;
   xarray_p<lftp_api::ApiFsItemError> items;
   lftp_api::ApiStatus st = ctx->impl.Filesystem().GetItemErrors(op_id, items);
   return return_array(ctx, st, items, out_items, out_count);
}

lftp_api_err_t lftp_api_fs_op_cancel(lftp_api_ctx_t *ctx, const char *op_id)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.Filesystem().CancelOperation(op_id));
}

lftp_api_err_t lftp_api_fs_op_release(lftp_api_ctx_t *ctx, const char *op_id)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.Filesystem().ReleaseOperation(op_id));
}

// Reading and freeing data do not seal. The bytes are a copy of their own, with a
// NUL after them, also when there are none.
lftp_api_err_t lftp_api_fs_op_read(
   lftp_api_ctx_t *ctx, const char *op_id, long long offset, long long max_bytes,
   void **out_data, size_t *out_size)
{
   if(out_data)
      *out_data = 0;
   if(out_size)
      *out_size = 0;
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   if(!out_data || !out_size)
      return reject_null_out(ctx, !out_data ? "out_data" : "out_size");
   xstring data;
   lftp_api::ApiStatus st = ctx->impl.Filesystem().ReadOperationData(op_id, offset, max_bytes, &data);
   if(st.ok()) {
      const size_t size = data.length();
      char *copy = static_cast<char *>(xmalloc(size + 1));
      if(size > 0)
         memcpy(copy, data.get(), size);
      copy[size] = '\0';
      *out_data = copy;
      *out_size = size;
   }
   return ctx->impl.RecordStatus(st);
}

void lftp_api_fs_data_free(void *data)
{
   xfree(data);
}

void lftp_api_fs_op_free(lftp_api_fs_op_t *op)
{
   lftp_api::free_one(op);
}

void lftp_api_fs_op_array_free(lftp_api_fs_op_t *items, size_t count)
{
   lftp_api::free_array(items, count);
}

void lftp_api_fs_entry_array_free(lftp_api_fs_entry_t *items, size_t count)
{
   lftp_api::free_array(items, count);
}

void lftp_api_fs_item_error_array_free(lftp_api_fs_item_error_t *items, size_t count)
{
   lftp_api::free_array(items, count);
}

// Jobs. Start, kill, suspend and resume seal; reading and release do not.
lftp_api_err_t lftp_api_job_start(
   lftp_api_ctx_t *ctx, const lftp_api_action_t *action, lftp_api_job_t **out_job)
{
   lftp_api_err_t rc = begin_one(ctx, out_job, "out_job");
   if(rc != LFTP_API_OK)
      return rc;
   if(!action) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "action is required", "action"));
   }
   lftp_api::ApiJobInfo job;
   lftp_api::ApiStatus st = ctx->impl.StartJob(action, &job);
   return return_one(ctx, st, job, out_job);
}

lftp_api_err_t lftp_api_job_get(
   lftp_api_ctx_t *ctx, const char *job_id, lftp_api_job_t **out_job)
{
   lftp_api_err_t rc = begin_one(ctx, out_job, "out_job");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiJobInfo job;
   lftp_api::ApiStatus st = ctx->impl.Jobs().GetJob(job_id, &job);
   return return_one(ctx, st, job, out_job);
}

lftp_api_err_t lftp_api_job_list(
   lftp_api_ctx_t *ctx, long offset, long max_count,
   lftp_api_job_t **out_items, size_t *out_count)
{
   lftp_api_err_t rc = begin_list(ctx, out_items, out_count);
   if(rc != LFTP_API_OK)
      return rc;
   xarray_p<lftp_api::ApiJobInfo> items;
   lftp_api::ApiStatus st = ctx->impl.Jobs().ListJobs(offset, max_count, items);
   return return_array(ctx, st, items, out_items, out_count);
}

lftp_api_err_t lftp_api_job_errors(
   lftp_api_ctx_t *ctx, const char *job_id,
   lftp_api_fs_item_error_t **out_items, size_t *out_count)
{
   lftp_api_err_t rc = begin_list(ctx, out_items, out_count);
   if(rc != LFTP_API_OK)
      return rc;
   xarray_p<lftp_api::ApiFsItemError> items;
   lftp_api::ApiStatus st = ctx->impl.Jobs().GetJobErrors(job_id, items);
   return return_array(ctx, st, items, out_items, out_count);
}

lftp_api_err_t lftp_api_job_kill(lftp_api_ctx_t *ctx, const char *job_id)
{
   return control_job(ctx, job_id, &lftp_api::ApiContext::KillJob);
}

lftp_api_err_t lftp_api_job_suspend(lftp_api_ctx_t *ctx, const char *job_id)
{
   return control_job(ctx, job_id, &lftp_api::ApiContext::SuspendJob);
}

lftp_api_err_t lftp_api_job_resume(lftp_api_ctx_t *ctx, const char *job_id)
{
   return control_job(ctx, job_id, &lftp_api::ApiContext::ResumeJob);
}

lftp_api_err_t lftp_api_job_release(lftp_api_ctx_t *ctx, const char *job_id)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.Jobs().ReleaseJob(job_id));
}

void lftp_api_job_free(lftp_api_job_t *job)
{
   lftp_api::free_one(job);
}

void lftp_api_job_array_free(lftp_api_job_t *items, size_t count)
{
   lftp_api::free_array(items, count);
}

// Queues. Every call but the two reads seals, after the NULL checks.
lftp_api_err_t lftp_api_queue_create(
   lftp_api_ctx_t *ctx, const char *name, int parallel, int frozen, lftp_api_queue_t **out_queue)
{
   lftp_api_err_t rc = begin_one(ctx, out_queue, "out_queue");
   if(rc != LFTP_API_OK)
      return rc;
   lftp_api::ApiQueueInfo queue;
   lftp_api::ApiStatus st = ctx->impl.CreateQueue(name, parallel, frozen != 0, &queue);
   return return_one(ctx, st, queue, out_queue);
}

lftp_api_err_t lftp_api_queue_delete(lftp_api_ctx_t *ctx, const char *queue_id)
{
   return control_queue(ctx, queue_id, &lftp_api::ApiContext::DeleteQueue);
}

lftp_api_err_t lftp_api_queue_list(
   lftp_api_ctx_t *ctx, lftp_api_queue_t **out_items, size_t *out_count)
{
   lftp_api_err_t rc = begin_list(ctx, out_items, out_count);
   if(rc != LFTP_API_OK)
      return rc;
   xarray_p<lftp_api::ApiQueueInfo> items;
   lftp_api::ApiStatus st = ctx->impl.Jobs().ListQueues(items);
   return return_array(ctx, st, items, out_items, out_count);
}

lftp_api_err_t lftp_api_queue_items(
   lftp_api_ctx_t *ctx, const char *queue_id, long offset, long max_count,
   lftp_api_job_t **out_items, size_t *out_count)
{
   lftp_api_err_t rc = begin_list(ctx, out_items, out_count);
   if(rc != LFTP_API_OK)
      return rc;
   xarray_p<lftp_api::ApiJobInfo> items;
   lftp_api::ApiStatus st = ctx->impl.Jobs().ListItems(queue_id, offset, max_count, items);
   return return_array(ctx, st, items, out_items, out_count);
}

lftp_api_err_t lftp_api_queue_add(
   lftp_api_ctx_t *ctx, const char *queue_id, const lftp_api_action_t *action, long position,
   lftp_api_job_t **out_job)
{
   lftp_api_err_t rc = begin_one(ctx, out_job, "out_job");
   if(rc != LFTP_API_OK)
      return rc;
   if(!queue_id) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "queue id is required", "queue_id"));
   }
   if(!action) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "action is required", "action"));
   }
   lftp_api::ApiJobInfo job;
   lftp_api::ApiStatus st = ctx->impl.AddItem(queue_id, action, position, &job);
   return return_one(ctx, st, job, out_job);
}

lftp_api_err_t lftp_api_queue_move(
   lftp_api_ctx_t *ctx, const char *job_id, const char *to_queue_id, long position)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   if(!job_id) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "job id is required", "job_id"));
   }
   return ctx->impl.RecordStatus(ctx->impl.MoveItem(job_id, to_queue_id, position));
}

lftp_api_err_t lftp_api_queue_remove(lftp_api_ctx_t *ctx, const char *job_id)
{
   return control_job(ctx, job_id, &lftp_api::ApiContext::DeleteItem);
}

lftp_api_err_t lftp_api_queue_freeze(lftp_api_ctx_t *ctx, const char *queue_id)
{
   return control_queue(ctx, queue_id, &lftp_api::ApiContext::FreezeQueue);
}

lftp_api_err_t lftp_api_queue_start(lftp_api_ctx_t *ctx, const char *queue_id)
{
   return control_queue(ctx, queue_id, &lftp_api::ApiContext::StartQueue);
}

lftp_api_err_t lftp_api_queue_set_parallel(lftp_api_ctx_t *ctx, const char *queue_id, int parallel)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   if(!queue_id) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "queue id is required", "queue_id"));
   }
   return ctx->impl.RecordStatus(ctx->impl.SetParallel(queue_id, parallel));
}

void lftp_api_queue_free(lftp_api_queue_t *queue)
{
   lftp_api::free_one(queue);
}

void lftp_api_queue_array_free(lftp_api_queue_t *items, size_t count)
{
   lftp_api::free_array(items, count);
}

// Schedules. Create and delete seal, after the NULL checks; the list does not.
lftp_api_err_t lftp_api_schedule_create(
   lftp_api_ctx_t *ctx, const lftp_api_action_t *action, const lftp_api_schedule_params_t *params,
   lftp_api_schedule_t **out_schedule)
{
   lftp_api_err_t rc = begin_one(ctx, out_schedule, "out_schedule");
   if(rc != LFTP_API_OK)
      return rc;
   if(!action) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "action is required", "action"));
   }
   if(!params) {
      return ctx->impl.RecordStatus(
         lftp_api::ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "params pointer is null", "params"));
   }
   lftp_api::ApiScheduleParams p;
   p.repeat = params->repeat != 0;
   p.at_sec = params->at_sec;
   p.delay_ms = params->delay_ms;
   p.max_count = params->max_count;
   // copied as bytes: a C caller can put any int there, and the service refuses
   // it before anything reads it as the enum
   static_assert(sizeof(p.stop) == sizeof(params->stop), "both enums are an int");
   memcpy(&p.stop, &params->stop, sizeof(p.stop));
   lftp_api::ApiScheduleInfo schedule;
   lftp_api::ApiStatus st = ctx->impl.CreateSchedule(action, p, &schedule);
   return return_one(ctx, st, schedule, out_schedule);
}

lftp_api_err_t lftp_api_schedule_delete(lftp_api_ctx_t *ctx, const char *schedule_id)
{
   return control_by_id(ctx, schedule_id, &lftp_api::ApiContext::DeleteSchedule,
                        "schedule id is required", "schedule_id");
}

lftp_api_err_t lftp_api_schedule_list(
   lftp_api_ctx_t *ctx, lftp_api_schedule_t **out_items, size_t *out_count)
{
   lftp_api_err_t rc = begin_list(ctx, out_items, out_count);
   if(rc != LFTP_API_OK)
      return rc;
   xarray_p<lftp_api::ApiScheduleInfo> items;
   lftp_api::ApiStatus st = ctx->impl.Jobs().ListSchedules(items);
   return return_array(ctx, st, items, out_items, out_count);
}

void lftp_api_schedule_free(lftp_api_schedule_t *schedule)
{
   lftp_api::free_one(schedule);
}

void lftp_api_schedule_array_free(lftp_api_schedule_t *items, size_t count)
{
   lftp_api::free_array(items, count);
}

// Events. Nothing here seals.
lftp_api_err_t lftp_api_events_enable(lftp_api_ctx_t *ctx, unsigned mask, long progress_interval_ms)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   return ctx->impl.RecordStatus(ctx->impl.EnableEvents(mask, progress_interval_ms));
}

lftp_api_err_t lftp_api_events_disable(lftp_api_ctx_t *ctx)
{
   if(!ctx)
      return LFTP_API_ERR_INVALID_ARGUMENT;
   ctx->impl.DisableEvents();
   return ctx->impl.RecordStatus(lftp_api::ApiStatus::Ok());
}

lftp_api_err_t lftp_api_events_read(
   lftp_api_ctx_t *ctx, unsigned long long after_seq, unsigned mask, long max_count,
   lftp_api_event_t **out_events, size_t *out_count,
   unsigned long long *out_next_seq, unsigned long long *out_lost)
{
   if(out_next_seq)
      *out_next_seq = 0;
   if(out_lost)
      *out_lost = 0;
   lftp_api_err_t rc = begin_list(ctx, out_events, out_count);
   if(rc != LFTP_API_OK)
      return rc;
   if(!out_next_seq || !out_lost)
      return reject_null_out(ctx, !out_next_seq ? "out_next_seq" : "out_lost");
   xarray_p<lftp_api::ApiEvent> events;
   lftp_api::ApiStatus st = ctx->impl.Events().Read(after_seq, mask, max_count, events,
                                                    out_next_seq, out_lost);
   return return_array(ctx, st, events, out_events, out_count);
}

void lftp_api_event_array_free(lftp_api_event_t *events, size_t count)
{
   lftp_api::free_array(events, count);
}

} // extern "C"
