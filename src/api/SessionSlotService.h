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
   xstring_c slot_name;       // bind the new session to this slot (written after verification succeeds)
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
public:
   // Sessions of one service (that is: of one context), those in state ERROR
   // included. An operation's copy of a session is not one.
   static const int kMaxSessions = 64;
   // The longest string that a session or slot call takes from a client.
   static const size_t kMaxTextBytes = 4096;

   // Told before a session's user or password changes by a login, while
   // RedactForSession() still looks for the old password: what holds text of the
   // session and masks it later has to do that now.
   class IdentityListener {
   public:
      virtual void BeforeIdentityChange(const char *session_id) = 0;
   protected:
      ~IdentityListener() {}
   };

private:
   struct SessionEntry {
      xstring_c id;
      SMTaskRef<FileAccess> fa;
      xstring_c local_cwd;
      xstring_c slot_name;               // the slot this session is bound to ("" when unbound)
      xstring_c slot_snapshot;           // what this service last wrote there (secret: see PushToSlot)
      xstring_c pending_slot;            // slot to bind once the opening verification succeeds
      FileAccess::Path prev_cwd;         // rollback target of a verified cd or login
      xstring_c prev_user;               // rollback target of a verified login
      xstring_c prev_pass;
      bool verifying_cd;
      bool verifying_login;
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
   IdentityListener *identity_listener;  // not owned; 0: none

   SessionSlotService(const SessionSlotService &);
   SessionSlotService &operator=(const SessionSlotService &);

   SessionEntry *FindEntry(const char *session_id, int *index_out, ApiStatus *error_out) const;
   void FillInfo(const SessionEntry *e, ApiSessionInfo *out) const;
   void InitialLocalCwd(xstring_c &out) const;
   // RATE_LIMITED when there is no room for another session. Asked before
   // anything is built, connected or taken out of the connection cache.
   ApiStatus CheckSessionLimit() const;

   // Validated open pipeline shared by every way of creating a FileAccess
   // (OpenSession today; bookmark URLs and slot URLs reuse it). Every policy
   // check happens in ResolveTarget, before BuildAccess calls FileAccess::New.
   ApiStatus ResolveTarget(const ApiSessionOpenParams &params, const char *initial_local_cwd,
                           OpenTarget &target) const;
   ApiStatus BuildAccess(const OpenTarget &target, FileAccess **out_fa) const;
   // Confines a local directory (relative paths resolve against base_dir, "~"
   // against $HOME) and checks that it exists and is a directory.
   ApiStatus ConfineLocalDir(const char *path, const char *base_dir, xstring_c *canonical_out) const;

   // Mutation and verification. A session is "busy" while it verifies or while
   // a borrower left an operation open on its FileAccess.
   ApiStatus CheckIdle(const SessionEntry *e) const;
   ApiStatus StartLogin(SessionEntry *e, const char *user, const char *pass, bool verify);
   void BeginVerification(SessionEntry *e, const FileAccess::Path &target, bool is_cd, bool is_login);
   void TickEntry(SessionEntry *e);
   void FailVerification(SessionEntry *e, int res);
   // The one place where a cwd or login change becomes final (verified or not):
   // every successful change ends here, so slot propagation hooks in here.
   void FinishChange(SessionEntry *e);

   // Slots and the connection cache are process-global: the lftp CLI in the same
   // process can put objects there that this policy forbids. Anything handed out
   // from them is re-checked first (protocol, host, user, port, and for file:
   // the working directory), and a refusal leaves slot and pool untouched.
   ApiStatus CheckForeignAccess(const FileAccess *fa, xstring_c *file_dir) const;
   // Takes ownership of fa. file_dir (file: only) is the validated working directory.
   ApiStatus AdoptAccess(FileAccess *fa, const char *file_dir, ApiSessionInfo *out);
   // A binding is intact while the slot still holds exactly what this service wrote.
   bool IsBindingIntact(const SessionEntry *e) const;
   void UnbindHolders(const char *slot_name, const SessionEntry *except);
   ApiStatus BindAndWrite(SessionEntry *e, const char *slot_name);
   ApiStatus WriteSlot(SessionEntry *e);
   void PushToSlot(SessionEntry *e);

public:
   SessionSlotService(const ApiPolicy &pol, const BookmarkAliasCacheService &bookmarks);
   ~SessionSlotService();

   // One listener (FilesystemService); 0 removes it.
   void SetIdentityListener(IdentityListener *l) { identity_listener = l; }

   // Cooperative: call once per scheduler step (after SMTask::Schedule()); never blocks.
   void TickVerifications();

   ApiStatus OpenSession(const ApiSessionOpenParams &params, ApiSessionInfo *out);
   ApiStatus GetSession(const char *session_id, ApiSessionInfo *out);
   ApiStatus ListSessions(xarray_p<ApiSessionInfo> &out);
   // The ids alone, for a caller that acts on every session. An id is valid until
   // its session is closed.
   int SessionCount() const { return sessions.count(); }
   const char *SessionIdAt(int i) const { return sessions[i]->id; }
   // The session's own FileAccess, for a reader of its state; valid as the id is.
   const FileAccess *SessionAccessAt(int i) const { return sessions[i]->fa.get(); }
   // user and password are literal text (never URL-decoded); a user needs an explicit
   // password ("" is fine), so ~/.netrc and other sessions' passwords are never consulted.
   // verify=true reconnects and logs in non-blockingly: the call returns state VERIFYING.
   // Not allowed on file: sessions (Login resets the cwd to "~").
   ApiStatus LoginSession(const char *session_id, const char *user, const char *password, bool verify,
                          ApiSessionInfo *out);
   ApiStatus AnonymousLoginSession(const char *session_id, bool verify, ApiSessionInfo *out);
   // remote_path is a directory name relative to the session's cwd, never a URL.
   // verify=true checks it on the server first; the cwd only changes when the server agrees.
   // On file: sessions the stat() check is the verification and the result is READY at once.
   ApiStatus ChangeRemoteDir(const char *session_id, const char *remote_path, bool verify, ApiSessionInfo *out);
   ApiStatus SetLocalDir(const char *session_id, const char *local_path, ApiSessionInfo *out);
   // Drops the connection of one idle session, or of every idle session with all_sessions
   // (busy ones are skipped). CONFLICT for a single busy session.
   ApiStatus DisconnectIdleSession(const char *session_id, bool all_sessions);
   // disconnect=false pools a READY, connectable session in SessionPool (never a file: one, and
   // never one that is verifying or failed). Closing aborts a verification still in flight.
   ApiStatus CloseSession(const char *session_id, bool disconnect);
   // Raw access for in-process tests; the session keeps ownership. The pointer is valid
   // only until the next call on this service or the next step. FilesystemService must
   // use CloneForOperation() instead.
   ApiStatus BorrowSessionFileAccess(const char *session_id, FileAccess **out_fa);
   // A private copy of the session's FileAccess for one operation: same site, login
   // and working directory, and RestrictRedirects() set. The caller owns *out_fa (reference
   // count 0): put it in an SMTaskRef<FileAccess> at once, never in a FileAccessRef, whose
   // destructor would park it, password included, in SessionPool.
   // NOT_FOUND for an unknown id, CONFLICT while the session verifies, POLICY_DENIED when
   // the protocol is not allowed, INVALID_ARGUMENT when a remote working directory holds a
   // control character.
   ApiStatus CloneForOperation(const char *session_id, FileAccess **out_fa);
   // True for an open session, one that is verifying or has failed included.
   bool HasSession(const char *session_id) const;
   ApiStatus GetSessionLocalCwd(const char *session_id, xstring_c *out_local_cwd) const;
   // The session's remote directory with everything that belongs to it (is_file, url,
   // device_prefix_len), for a change that is to act there later. VERIFYING: CONFLICT.
   // Does not seal.
   ApiStatus GetRemoteCwdPath(const char *session_id, FileAccess::Path *out) const;
   // A text that a client sent, as it may be shown: the session's password, which
   // stays here, and the passwords in URLs are masked. The text is taken for one
   // token (an operand), so a URL in it goes on past spaces and control characters.
   // out is "" on an error.
   ApiStatus RedactForSession(const char *session_id, const char *text, xstring_c &out) const;

   // Named slots. A name is [A-Za-z0-9._-]{1,64}. A session is bound to at most one slot and
   // a slot to at most one session: binding, SetSlotUrl and DeleteSlot unbind earlier holders.
   // A bound session pushes verified cwd changes and login changes to its slot; a failed
   // verification never touches it. If someone else deletes or rewrites the slot, the session
   // is unbound and the slot is never re-created.
   ApiStatus ListSlots(xarray_p<ApiSlotEntry> &out) const;
   ApiStatus GetSlot(const char *slot_name, ApiSlotEntry *out) const;
   ApiStatus AssignSlotFromSession(const char *slot_name, const char *session_id, ApiSlotEntry *out);
   // url goes through the same validated pipeline as OpenSession.
   ApiStatus SetSlotUrl(const char *slot_name, const char *url, ApiSlotEntry *out);
   // Returns a new, unbound, independent session cloned from the slot.
   ApiStatus OpenSessionFromSlot(const char *slot_name, ApiSessionInfo *out);
   ApiStatus DeleteSlot(const char *slot_name);

   // Connection cache (SessionPool, "scache").
   ApiStatus ListCachedSessions(xarray_p<ApiCachedSessionEntry> &out) const;
   // Moves the pooled object into a new unbound session; a refused entry stays in the pool.
   ApiStatus AdoptCachedSession(int pool_index, ApiSessionInfo *out);
   ApiStatus CloseCachedSession(int pool_index);
   ApiStatus ClearCachedSessions(int *out_closed_count = 0);
};

} // namespace lftp_api

#endif // API_SESSION_SLOT_SERVICE_H
