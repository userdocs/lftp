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
#include "api/SettingsService.h"
#include "ResMgr.h"
#include "url.h"

namespace lftp_api {

namespace {

template<typename T>
class ScopedArray {
   T *data;
   ScopedArray(const ScopedArray &);
   ScopedArray &operator=(const ScopedArray &);
public:
   explicit ScopedArray(int n) : data(n > 0 ? new T[static_cast<size_t>(n)] : 0) {}
   ~ScopedArray() { delete[] data; }
   T &operator[](int idx) { return data[idx]; }
   const T &operator[](int idx) const { return data[idx]; }
};

struct BatchResolvedItem {
   const ResType *type;
   xstring_c effective_closure;
   bool is_unset;
   BatchResolvedItem() : type(0), is_unset(false) {}
};

struct BatchUndoItem {
   const ResType *type;
   xstring_c effective_closure;
   bool had_prev;
   xstring_c prev_raw_value;
   BatchUndoItem() : type(0), had_prev(false) {}
};

const char *normalize_closure(const char *closure)
{
   return (closure && *closure) ? closure : 0;
}

const char *map_value_type(ResValValid *val_valid)
{
   if(!val_valid)
      return "string";
   if(val_valid == ResMgr::BoolValidate)
      return "bool";
   if(val_valid == ResMgr::TriBoolValidate)
      return "tri_bool";
   if(val_valid == ResMgr::NumberValidate)
      return "number";
   if(val_valid == ResMgr::UNumberValidate)
      return "unumber";
   if(val_valid == ResMgr::FloatValidate)
      return "float";
   if(val_valid == ResMgr::TimeIntervalValidate)
      return "time_interval";
   if(val_valid == ResMgr::RangeValidate)
      return "range";
   if(val_valid == ResMgr::ERegExpValidate)
      return "eregexp";
   if(val_valid == ResMgr::IPv4AddrValidate)
      return "ipv4";
#if INET6
   if(val_valid == ResMgr::IPv6AddrValidate)
      return "ipv6";
#endif
   if(val_valid == ResMgr::UNumberPairValidate)
      return "unumber_pair";
   if(val_valid == ResMgr::CharsetValidate)
      return "charset";
   if(val_valid == ResMgr::FileReadable
   || val_valid == ResMgr::FileExecutable
   || val_valid == ResMgr::DirReadable
   || val_valid == ResMgr::FileCreatable) {
      return "path";
   }
   return "string";
}

ApiStatus resolve_canonical(
   const char *name, const char *closure,
   const ResType **out_type, const char **out_closure)
{
   if(!name || !*name)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "setting name is empty", "name");
   if(!ResType::types_by_name)
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "settings registry is not initialized", "name");

   const char *norm_closure = normalize_closure(closure);
   const ResType *type = 0;
   const char *re_closure = 0;
   const char *msg = ResType::FindVar(name, &type, &re_closure);
   if(msg) {
      if(strcmp(msg, _("no such variable")) == 0 || strcmp(msg, "no such variable") == 0)
         return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, msg, name);
      if(strcmp(msg, _("ambiguous variable name")) == 0 || strcmp(msg, "ambiguous variable name") == 0)
         return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, msg, name);
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, msg, name);
   }
   if(!type)
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such variable", name);

   // ResType::FindVar returns early without unwrapping aliases when VarNameCmp
   // matches EXACT_PREFIX+EXACT_NAME via '-'/'_' equivalence (e.g. "xfer:log_file").
   for(int hops = 0; hops < 8 && type->IsAlias(); hops++) {
      const char *alias_c = type->GetAliasTarget();
      if(!alias_c)
         return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "invalid compatibility alias", name);
      xstring alias_buf(alias_c);
      const char *slash = strchr(alias_c, '/');
      if(slash) {
         alias_buf.truncate(static_cast<size_t>(slash - alias_c));
         re_closure = slash + 1;
      }
      type = ResType::types_by_name->lookup(alias_buf.get());
      if(!type)
         return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "invalid compatibility alias", name);
   }
   if(type->IsAlias())
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "alias resolution loop", name);

   *out_type = type;
   *out_closure = (re_closure && *re_closure) ? re_closure : norm_closure;
   return ApiStatus::Ok();
}

bool find_exact_override(
   const char *canonical_name, const char *effective_closure, xstring_c *raw_val_out)
{
   const char *cl_scan = 0;
   Resource *res_iter = 0;
   for(;;) {
      const char *val = ResMgr::QueryNext(canonical_name, &cl_scan, &res_iter);
      if(!val)
         break;
      if(xstrcmp(cl_scan, effective_closure) == 0) {
         if(raw_val_out)
            raw_val_out->set(val);
         return true;
      }
   }
   if(raw_val_out)
      raw_val_out->unset();
   return false;
}

ApiStatus check_ftp_proxy_safety(const char *canonical_name, const char *value)
{
   if(strcmp(canonical_name, "ftp:proxy") != 0 || !value || !*value)
      return ApiStatus::Ok();

   ParsedURL url(value);
   if(url.host != 0) {
      if(url.proto && strcmp(url.proto, "ftp") != 0 && strcmp(url.proto, "http") != 0) {
         return ApiStatus::Error(
            LFTP_API_ERR_INVALID_ARGUMENT,
            "Proxy protocol unsupported",
            canonical_name);
      }
      // FtpProxyValidate calls GetPass() on /dev/tty when user is present without pass.
      if(url.user && !url.pass) {
         return ApiStatus::Error(
            LFTP_API_ERR_INVALID_ARGUMENT,
            "ftp:proxy with username requires an explicit password in API mode",
            canonical_name);
      }
   }
   return ApiStatus::Ok();
}

void fill_entry(
   const ApiPolicy &pol, const ResType *type, const char *closure,
   const char *raw_effective, bool is_overridden, ApiSettingEntry *out)
{
   out->name.set(type->name);
   out->closure.set(normalize_closure(closure));

   xstring redacted;
   ApiPolicy::RedactSettingValue(type->name, raw_effective, redacted);
   out->effective_value.set(redacted.get());

   ApiPolicy::RedactSettingValue(type->name, type->defvalue, redacted);
   out->default_value.set(redacted.get());

   out->tier = ApiPolicy::ClassifySetting(type->name);
   out->is_overridden = is_overridden;
   out->writable = pol.CheckSettingWrite(type->name, normalize_closure(closure), 0).ok();
}

int cmp_schema_item(const ApiSettingSchema *a, const ApiSettingSchema *b)
{
   return strcmp(a->name, b->name);
}

int cmp_entry_item(const ApiSettingEntry *a, const ApiSettingEntry *b)
{
   int diff = strcmp(a->name, b->name);
   if(diff != 0)
      return diff;
   const char *ca = a->closure.get();
   const char *cb = b->closure.get();
   if(ca == cb)
      return 0;
   if(!ca)
      return -1;
   if(!cb)
      return 1;
   return strcmp(ca, cb);
}

template<typename T>
void sort_ptr_array(T **arr, int n, int (*cmp)(const T *, const T *))
{
   if(!arr || n <= 1)
      return;
   for(int gap = n / 2; gap > 0; gap /= 2) {
      for(int i = gap; i < n; i++) {
         T *temp = arr[i];
         int j = i;
         while(j >= gap && cmp(arr[j - gap], temp) > 0) {
            arr[j] = arr[j - gap];
            j -= gap;
         }
         arr[j] = temp;
      }
   }
}

} // namespace

SettingsService::SettingsService(const ApiPolicy &pol)
   : policy(pol)
{
   ResType::ClassInit();
}

SettingsService::~SettingsService()
{
}

ApiStatus SettingsService::ListSchema(xarray_p<ApiSettingSchema> &out) const
{
   out.truncate();
   if(!ResType::types_by_name)
      return ApiStatus::Ok();

   xstring redacted;
   for(const ResType *type = ResType::types_by_name->each_begin();
       type;
       type = ResType::types_by_name->each_next()) {
      if(type->IsAlias())
         continue;
      ApiSettingSchema *item = new ApiSettingSchema;
      item->name.set(type->name);
      ApiPolicy::RedactSettingValue(type->name, type->defvalue, redacted);
      item->default_value.set(redacted.get());
      item->value_type.set(map_value_type(type->val_valid));
      item->tier = ApiPolicy::ClassifySetting(type->name);
      // with a suitable closure: the entry says it for its own
      item->writable = policy.CheckSettingAccess(type->name).ok();
      item->accepts_closure = (type->closure_valid != ResMgr::NoClosure);
      item->requires_closure = type->closure_valid == ResMgr::HasClosure || policy.NeedsHostClosure(type->name);
      out.append(item);
   }

   sort_ptr_array(out.get_non_const(), out.count(), cmp_schema_item);
   return ApiStatus::Ok();
}

ApiStatus SettingsService::Get(const char *name, const char *closure, ApiSettingEntry *out) const
{
   if(!out)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "output entry pointer is null", "out");

   const ResType *type = 0;
   const char *effective_closure = 0;
   ApiStatus st = resolve_canonical(name, closure, &type, &effective_closure);
   if(!st.ok())
      return st;
   if(!type)
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "null setting descriptor", name);

   bool is_overridden = find_exact_override(type->name, effective_closure, 0);
   ResValue effective_val = type->Query(effective_closure);
   fill_entry(policy, type, effective_closure, effective_val, is_overridden, out);
   return ApiStatus::Ok();
}

ApiStatus SettingsService::List(bool include_defaults, xarray_p<ApiSettingEntry> &out) const
{
   out.truncate();
   if(!ResType::types_by_name)
      return ApiStatus::Ok();

   xarray<const ResType *> types;
   for(const ResType *type = ResType::types_by_name->each_begin();
       type;
       type = ResType::types_by_name->each_next()) {
      if(!type->IsAlias())
         types.append(type);
   }

   for(int i = 0; i < types.count(); i++) {
      const ResType *type = types[i];

      const char *cl_scan = 0;
      Resource *res_iter = 0;
      bool has_global_override = false;
      for(;;) {
         const char *val = ResMgr::QueryNext(type->name, &cl_scan, &res_iter);
         if(!val)
            break;
         if(!cl_scan)
            has_global_override = true;
         ApiSettingEntry *entry = new ApiSettingEntry;
         fill_entry(policy, type, cl_scan, val, true, entry);
         out.append(entry);
      }

      if(include_defaults && !has_global_override) {
         ApiSettingEntry *entry = new ApiSettingEntry;
         fill_entry(policy, type, 0, type->defvalue, false, entry);
         out.append(entry);
      }
   }

   sort_ptr_array(out.get_non_const(), out.count(), cmp_entry_item);
   return ApiStatus::Ok();
}

ApiStatus SettingsService::Set(const char *name, const char *closure, const char *value)
{
   if(!value)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "setting value is null", "value");

   const ResType *type = 0;
   const char *effective_closure = 0;
   ApiStatus st = resolve_canonical(name, closure, &type, &effective_closure);
   if(!st.ok())
      return st;
   if(!type)
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "null setting descriptor", name);

   st = policy.CheckSettingWrite(type->name, effective_closure, value);
   if(!st.ok())
      return st;

   st = check_ftp_proxy_safety(type->name, value);
   if(!st.ok())
      return st;

   const char *err = const_cast<ResType *>(type)->Set(effective_closure, value, false);
   if(err)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, *err ? err : "invalid setting value", type->name);

   return ApiStatus::Ok();
}

ApiStatus SettingsService::Unset(const char *name, const char *closure)
{
   const ResType *type = 0;
   const char *effective_closure = 0;
   ApiStatus st = resolve_canonical(name, closure, &type, &effective_closure);
   if(!st.ok())
      return st;
   if(!type)
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "null setting descriptor", name);

   st = policy.CheckSettingWrite(type->name, effective_closure, 0);
   if(!st.ok())
      return st;

   const char *err = const_cast<ResType *>(type)->Set(effective_closure, 0, false);
   if(err)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, *err ? err : "cannot unset setting", type->name);

   return ApiStatus::Ok();
}

ApiStatus SettingsService::ApplyBatch(const ApiSettingMutation *items, int count)
{
   if(count < 0)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "batch item count is negative", "count");
   if(count == 0)
      return ApiStatus::Ok();
   if(!items)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "batch items pointer is null", "items");

   ScopedArray<BatchResolvedItem> resolved(count);
   for(int i = 0; i < count; i++) {
      const ResType *type = 0;
      const char *effective_closure = 0;
      ApiStatus st = resolve_canonical(
         items[i].name.get(), items[i].closure.get(), &type, &effective_closure);
      if(!st.ok())
         return st;
      if(!type)
         return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "null setting descriptor", items[i].name.get());

      bool is_unset = items[i].unset || (items[i].value.get() == 0);
      const char *val = is_unset ? 0 : items[i].value.get();

      st = policy.CheckSettingWrite(type->name, effective_closure, val);
      if(!st.ok())
         return st;

      if(!is_unset) {
         st = check_ftp_proxy_safety(type->name, val);
         if(!st.ok())
            return st;
      }

      resolved[i].type = type;
      resolved[i].effective_closure.set(effective_closure);
      resolved[i].is_unset = is_unset;
   }

   ScopedArray<BatchUndoItem> undo_log(count);
   for(int i = 0; i < count; i++) {
      const BatchResolvedItem &res = resolved[i];
      const char *cl = res.effective_closure.get();

      undo_log[i].type = res.type;
      undo_log[i].effective_closure.set(cl);
      undo_log[i].had_prev = find_exact_override(res.type->name, cl, &undo_log[i].prev_raw_value);

      const char *val = res.is_unset ? 0 : items[i].value.get();
      const char *err = const_cast<ResType *>(res.type)->Set(cl, val, false);
      if(err) {
         for(int j = i - 1; j >= 0; j--) {
            const BatchUndoItem &u = undo_log[j];
            const char *restore_val = u.had_prev ? u.prev_raw_value.get() : 0;
            (void)const_cast<ResType *>(u.type)->Set(u.effective_closure.get(), restore_val, false);
         }
         return ApiStatus::Error(
            LFTP_API_ERR_INVALID_ARGUMENT,
            *err ? err : "invalid setting value in batch",
            res.type->name);
      }
   }

   return ApiStatus::Ok();
}

} // namespace lftp_api
