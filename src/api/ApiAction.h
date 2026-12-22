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

#ifndef API_ACTION_H
#define API_ACTION_H

#include "lftp/api.h"
#include "api/ApiStatus.h"
#include "api/FilesystemService.h"
#include "api/SessionSlotService.h"
#include "FileAccess.h"
#include "Ref.h"
#include "xstring.h"

namespace lftp_api {

// One accepted call (design D2): what a queue, a schedule or a direct start
// turns into a job. It is checked and copied when it is made and does not change
// afterwards, so it can be started any number of times.
class ApiAction {
   lftp_api_action_t call;       // its pointers go into `strings`, `list` and `session`
   RefToArray<char> strings;     // the strings of the parameters, one block
   RefToArray<const char *> list;
   xstring_c session;            // "" for SLEEP
   FileAccess::Path cwd;         // of the session when the action was made (design D3)
   xstring label;
   long long param_bytes;

   ApiAction();
   ApiAction(const ApiAction &);
   ApiAction &operator=(const ApiAction &);

   static ApiStatus Build(const lftp_api_action_t *a, FilesystemService &fs, const SessionSlotService &sessions,
                          Ref<ApiAction> &made);
   static ApiStatus BuildSleep(const lftp_api_action_t *a, Ref<ApiAction> &made);
   // The one call of FilesystemService for a file system action, for the check and the start.
   static ApiStatus StartCall(FilesystemService &fs, const lftp_api_action_t &a, const FileAccess::Path *dir,
                              bool validate_only, ApiFsOperation *out);
   void CopyParameters(size_t string_bytes, size_t list_count);
   ApiStatus MakeLabel(const SessionSlotService &sessions);

public:
   // Memory of one action's parameters.
   static long long MaxParamBytes() { return 16LL * 1024 * 1024; }
   static long long MaxSleepMs() { return 365LL * 24 * 60 * 60 * 1000; }

   // Checks everything that needs no connection, copies everything and remembers
   // the session's directory. A refusal of a file system action is the one a
   // direct start would give; an action that takes more than MaxParamBytes() is
   // PAYLOAD_TOO_LARGE. *out is 0 on an error. Nothing of `a` is referred to
   // afterwards. Does not seal the policy.
   static ApiStatus Create(const lftp_api_action_t *a, FilesystemService &fs, const SessionSlotService &sessions,
                           Ref<ApiAction> *out);

   lftp_api_action_kind_t Kind() const { return call.kind; }
   const char *SessionId() const { return session ? session.get() : ""; }
   // For people, never parsed: at most 256 bytes of valid UTF-8 without control
   // characters or passwords.
   const char *Label() const { return label; }
   // Memory that the copied parameters take.
   long long ParamBytes() const { return param_bytes; }
   long long SleepMs() const { return call.kind == LFTP_API_ACTION_SLEEP ? call.params.sleep.duration_ms : 0; }
   // File system kinds: starts the operation in the remembered directory; every
   // check runs again. The operation is owned (FsStartOptions::owned). SLEEP is
   // INVALID_ARGUMENT ("kind").
   ApiStatus StartFs(FilesystemService &fs, ApiFsOperation *out) const;
};

// A share of one accepted action, whose parameter memory is added to a total
// once, however many hold it, and taken off with the last share: what is charged
// is what is alive. A job that was started or queued holds the only share of its
// action; a schedule and each of its runs hold one. The total must outlive them.
class ApiActionRef {
   struct Shared {
      Ref<ApiAction> action;
      long long &total;
      int users;
      Shared(ApiAction *a, long long &sum) : action(a), total(sum), users(1) { total += a->ParamBytes(); }
      ~Shared() { total -= action->ParamBytes(); }
   private:
      Shared(const Shared &);
      Shared &operator=(const Shared &);
   };
   Shared *shared;

   ApiActionRef(const ApiActionRef &);
   ApiActionRef &operator=(const ApiActionRef &);

public:
   ApiActionRef() : shared(0) {}
   ~ApiActionRef() { unset(); }
   // Takes the action, which must not be null, from `a` and charges it to `total`.
   void Own(Ref<ApiAction> &a, long long &total)
   {
      unset();
      shared = new Shared(a.borrow(), total);
   }
   void Share(const ApiActionRef &other)
   {
      if(other.shared)
         other.shared->users++;
      unset();
      shared = other.shared;
   }
   void unset()
   {
      if(shared && --shared->users == 0)
         delete shared;
      shared = 0;
   }
   const ApiAction *operator->() const { return shared->action.get_non_const(); }
};

} // namespace lftp_api

#endif // API_ACTION_H
