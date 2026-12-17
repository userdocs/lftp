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

#ifndef API_SETTINGS_SERVICE_H
#define API_SETTINGS_SERVICE_H

#include "lftp/api.h"
#include "api/ApiPolicy.h"
#include "api/ApiStatus.h"
#include "xarray.h"
#include "xstring.h"

namespace lftp_api {

struct ApiSettingSchema {
   xstring_c name;
   xstring_c default_value;   // redacted via ApiPolicy
   xstring_c value_type;      // "bool","tri_bool","number","unumber","float","time_interval","range","eregexp","ipv4","ipv6","unumber_pair","charset","path","string"
   lftp_api_tier_t tier;
   bool writable;
   bool accepts_closure;
   bool requires_closure;
   ApiSettingSchema()
      : tier(LFTP_API_TIER_1_SAFE),
        writable(false),
        accepts_closure(false),
        requires_closure(false) {}
};

struct ApiSettingEntry {
   xstring_c name;
   xstring_c closure;         // null if global
   xstring_c effective_value; // redacted via ApiPolicy
   xstring_c default_value;   // redacted via ApiPolicy
   lftp_api_tier_t tier;
   bool is_overridden;
   bool writable;
   ApiSettingEntry()
      : tier(LFTP_API_TIER_1_SAFE),
        is_overridden(false),
        writable(false) {}
};

struct ApiSettingMutation {
   xstring_c name;
   xstring_c closure;
   xstring_c value;           // null or unset=true to reset override
   bool unset;
   ApiSettingMutation() : unset(false) {}
};

class SettingsService {
   const ApiPolicy &policy;

   SettingsService(const SettingsService &);
   SettingsService &operator=(const SettingsService &);

public:
   explicit SettingsService(const ApiPolicy &pol);
   ~SettingsService();

   ApiStatus ListSchema(xarray_p<ApiSettingSchema> &out) const;
   ApiStatus Get(const char *name, const char *closure, ApiSettingEntry *out) const;
   ApiStatus List(bool include_defaults, xarray_p<ApiSettingEntry> &out) const;
   ApiStatus Set(const char *name, const char *closure, const char *value);
   ApiStatus Unset(const char *name, const char *closure);
   ApiStatus ApplyBatch(const ApiSettingMutation *items, int count);
};

} // namespace lftp_api

#endif // API_SETTINGS_SERVICE_H
