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

} // namespace

ApiContext::ApiContext()
   : policy(),
     settings(policy),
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

ApiStatus ApiContext::ClearAllowedLocalDirs()
{
   return policy.ClearAllowedLocalDirs();
}

ApiStatus ApiContext::AddAllowedLocalDir(const char *dir_path)
{
   return policy.AddAllowedLocalDir(dir_path);
}

void ApiContext::Seal()
{
   policy.Seal();
}

int ApiContext::Step()
{
   SMTask::Schedule();
   SMTask::CollectGarbage();
   return SMTask::TaskCount();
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

} // namespace lftp_api

struct lftp_api_ctx {
   lftp_api::ApiContext impl;
};

extern "C" {

lftp_api_ctx_t *lftp_api_ctx_create(void)
{
   return new lftp_api_ctx();
}

void lftp_api_ctx_destroy(lftp_api_ctx_t *ctx)
{
   delete ctx;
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

} // extern "C"
