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

#ifndef API_SESSION_SLOT_SERVICE_H
#define API_SESSION_SLOT_SERVICE_H

#include "lftp/api.h"
#include "api/ApiPolicy.h"
#include "api/ApiStatus.h"
#include "api/BookmarkAliasCacheService.h"
#include "FileAccess.h"
#include "Ref.h"
#include "SMTask.h"
#include "xarray.h"
#include "xstring.h"

namespace lftp_api {

struct ApiSessionOpenParams {
   xstring_c url_or_host;
   xstring_c proto;           // default "ftp" for scheme-less host text
   xstring_c port;
   xstring_c user;
   xstring_c password;
   bool has_password;         // false: no password supplied (user alone is refused)
   bool anonymous;
   bool no_bookmark;
   xstring_c slot_name;       // reserved for the slot dispatch; non-empty is refused for now
   bool verify;
   ApiSessionOpenParams();
};

struct ApiSessionInfo {
   xstring_c session_id;
   xstring_c proto;           // visual protocol
   xstring_c host;
   xstring_c port;
   xstring_c user;
   bool has_password;
   xstring_c connect_url;     // redacted
   xstring_c remote_cwd;      // redacted
   xstring_c local_cwd;
   xstring_c slot_name;
   bool is_connected;
   lftp_api_session_state_t state;
   lftp_api_err_t last_error_code;
   xstring_c last_error;      // redacted
   ApiSessionInfo();
};

struct ApiSlotEntry {
   xstring_c name;
   xstring_c proto;
   xstring_c host;
   xstring_c port;
   xstring_c user;
   bool has_password;
   xstring_c connect_url;     // redacted
   xstring_c remote_cwd;      // redacted
   bool is_connected;
   ApiSlotEntry();
};

struct ApiCachedSessionEntry {
   int pool_index;
   xstring_c proto;
   xstring_c host;
   xstring_c port;
   xstring_c user;
   bool has_password;
   xstring_c connect_url;     // redacted
   xstring_c remote_cwd;      // redacted
   bool is_connected;
   ApiCachedSessionEntry();
};

class SessionSlotService {
   struct SessionEntry {
      xstring_c id;
      SMTaskRef<FileAccess> fa;
      xstring_c local_cwd;
      xstring_c slot_name;
      FileAccess::Path prev_cwd;         // rollback target of a verified cd
      bool verifying_cd;
      lftp_api_session_state_t state;
      lftp_api_err_t last_error_code;
      xstring_c last_error;              // already redacted
      SessionEntry();
   };
   struct OpenTarget;

   const ApiPolicy &policy;
   const BookmarkAliasCacheService &bookmarks;
   RefArray<SessionEntry> sessions;
   unsigned long next_id;                // ids are never reused

   SessionSlotService(const SessionSlotService &);
   SessionSlotService &operator=(const SessionSlotService &);

   SessionEntry *FindEntry(const char *session_id, int *index_out, ApiStatus *error_out) const;
   void FillInfo(const SessionEntry *e, ApiSessionInfo *out) const;
   void InitialLocalCwd(xstring_c &out) const;

   // Validated open pipeline shared by every way of creating a FileAccess
   // (OpenSession today; bookmark URLs and slot URLs reuse it). Every policy
   // check happens in ResolveTarget, before BuildAccess calls FileAccess::New.
   ApiStatus ResolveTarget(const ApiSessionOpenParams &params, const char *initial_local_cwd,
                           OpenTarget &target) const;
   ApiStatus BuildAccess(const OpenTarget &target, FileAccess **out_fa) const;
   // Confines a local directory (relative paths resolve against base_dir, "~"
   // against $HOME) and checks that it exists and is a directory.
   ApiStatus ConfineLocalDir(const char *path, const char *base_dir, xstring_c *canonical_out) const;

public:
   SessionSlotService(const ApiPolicy &pol, const BookmarkAliasCacheService &bookmarks);
   ~SessionSlotService();

   ApiStatus OpenSession(const ApiSessionOpenParams &params, ApiSessionInfo *out);
   ApiStatus GetSession(const char *session_id, ApiSessionInfo *out);
   ApiStatus ListSessions(xarray_p<ApiSessionInfo> &out);
   ApiStatus SetLocalDir(const char *session_id, const char *local_path, ApiSessionInfo *out);
   // disconnect=false pools a connectable session in SessionPool (never a file: one).
   ApiStatus CloseSession(const char *session_id, bool disconnect);
   // Raw access for in-process services; the session keeps ownership.
   ApiStatus BorrowSessionFileAccess(const char *session_id, FileAccess **out_fa);
   ApiStatus GetSessionLocalCwd(const char *session_id, xstring_c *out_local_cwd) const;
};

} // namespace lftp_api

#endif // API_SESSION_SLOT_SERVICE_H
