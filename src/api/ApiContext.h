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

#ifndef API_CONTEXT_H
#define API_CONTEXT_H

#include "lftp/api.h"
#include "api/ApiPolicy.h"
#include "api/ApiStatus.h"
#include "api/SettingsService.h"

namespace lftp_api {

class ApiContext {
   ApiPolicy policy;
   SettingsService settings;
   ApiStatus last_status;
   int debug_level;

   ApiContext(const ApiContext &);
   ApiContext &operator=(const ApiContext &);

public:
   ApiContext();
   ~ApiContext();

   ApiPolicy &MutablePolicy() { return policy; }
   const ApiPolicy &Policy() const { return policy; }
   SettingsService &Settings() { return settings; }
   const SettingsService &Settings() const { return settings; }

   const ApiStatus &LastStatus() const { return last_status; }
   const char *LastErrorMessage() const;
   lftp_api_err_t RecordStatus(const ApiStatus &st);

   ApiStatus AllowTlsTrustMutation(bool allow);
   ApiStatus AllowHostExec(bool allow);
   ApiStatus ClearAllowedLocalDirs();
   ApiStatus AddAllowedLocalDir(const char *dir_path);

   void Seal();
   int Step();

   ApiStatus GetSystemInfo(lftp_api_system_info_t *out_info) const;
   ApiStatus SetDebugLevel(int new_level);

   ApiStatus GetSetting(const char *name, const char *closure, ApiSettingEntry *out) const;
   ApiStatus ListSettings(bool include_defaults, xarray_p<ApiSettingEntry> &out) const;
   ApiStatus ListSettingsSchema(xarray_p<ApiSettingSchema> &out) const;
   ApiStatus SetSetting(const char *name, const char *closure, const char *value);
   ApiStatus UnsetSetting(const char *name, const char *closure);
   ApiStatus ApplySettingsBatch(const ApiSettingMutation *items, int count);
};

} // namespace lftp_api

#endif // API_CONTEXT_H
