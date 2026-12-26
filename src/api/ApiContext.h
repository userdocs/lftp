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
#include "api/ApiEventBus.h"
#include "api/ApiObservers.h"
#include "api/ApiPolicy.h"
#include "api/ApiStatus.h"
#include "api/BookmarkAliasCacheService.h"
#include "api/FilesystemService.h"
#include "api/JobQueueService.h"
#include "api/SessionSlotService.h"
#include "api/SettingsService.h"

namespace lftp_api {

class ApiContext {
   // Members are destroyed from the last to the first: each may use those above it.
   ApiPolicy policy;
   ApiEventBus events;                          // before every service that publishes to it
   ApiSettingObserver setting_watch;            // before the services: their setting changes count
   ApiSessionObserver session_watch;
   SettingsService settings;
   BookmarkAliasCacheService bookmarks_cache;   // before sessions: SessionSlotService refers to it
   SessionSlotService sessions;
   FilesystemService filesystem;                // after sessions: destroyed (and aborted) first
   JobQueueService jobs;                        // after filesystem: cancels its operations in it
   ApiStatus last_status;
   int debug_level;

   ApiContext(const ApiContext &);
   ApiContext &operator=(const ApiContext &);

   // For a caller that sleeps in SMTask::Block() between steps.
   void PlanWakeUp() const;
   // Gives session_watch the level of every object that acts for a session: its
   // own FileAccess, its idle worker and those of its operations.
   void LookAtSessions();

public:
   ApiContext();
   ~ApiContext();

   ApiPolicy &MutablePolicy() { return policy; }
   const ApiPolicy &Policy() const { return policy; }
   SettingsService &Settings() { return settings; }
   const SettingsService &Settings() const { return settings; }
   BookmarkAliasCacheService &BookmarksAliasesCache() { return bookmarks_cache; }
   const BookmarkAliasCacheService &BookmarksAliasesCache() const { return bookmarks_cache; }
   SessionSlotService &Sessions() { return sessions; }
   const SessionSlotService &Sessions() const { return sessions; }
   // Starting an operation does not seal by itself: the caller calls Seal() first.
   FilesystemService &Filesystem() { return filesystem; }
   // For reads and release, which do not seal; the job and queue calls that seal
   // are below.
   JobQueueService &Jobs() { return jobs; }
   ApiEventBus &Events() { return events; }
   const ApiSessionObserver &SessionWatch() const { return session_watch; }

   // Recording is switched here, not through Events(): the next step after a
   // switch on reports every session that is connected then. `mask` and
   // `progress_ms` (250 to 10 000; 0: 500) are both checked before either of
   // them changes anything.
   ApiStatus EnableEvents(unsigned mask, long progress_ms);
   void DisableEvents();

   const ApiStatus &LastStatus() const { return last_status; }
   const char *LastErrorMessage() const;
   lftp_api_err_t RecordStatus(const ApiStatus &st);

   ApiStatus AllowTlsTrustMutation(bool allow);
   ApiStatus AllowHostExec(bool allow);
   ApiStatus AllowLoginRouting(bool allow);
   ApiStatus ClearAllowedLocalDirs();
   ApiStatus AddAllowedLocalDir(const char *dir_path);
   ApiStatus ClearAllowedProtocols();
   ApiStatus AddAllowedProtocol(const char *proto);

   void Seal();
   // One turn of the scheduler and of the services. A caller that sleeps in
   // SMTask::Block() between steps:
   //  - after any call that starts or resumes something (a job, a schedule, an
   //    operation, a verification) steps once more before it blocks: only Step()
   //    plans the wake-up;
   //  - with several contexts in one process gets only the wake-up of the one that
   //    was stepped last, as each Step() empties what Block() waits for.
   int Step();

   ApiStatus GetSystemInfo(lftp_api_system_info_t *out_info) const;
   ApiStatus SetDebugLevel(int new_level);

   ApiStatus GetSetting(const char *name, const char *closure, ApiSettingEntry *out) const;
   ApiStatus ListSettings(bool include_defaults, xarray_p<ApiSettingEntry> &out) const;
   ApiStatus ListSettingsSchema(xarray_p<ApiSettingSchema> &out) const;
   ApiStatus SetSetting(const char *name, const char *closure, const char *value);
   ApiStatus UnsetSetting(const char *name, const char *closure);
   ApiStatus ApplySettingsBatch(const ApiSettingMutation *items, int count);

   // Every state-changing session, slot and scache call seals the policy first.
   // Reads go through Sessions() directly and do not seal. After a successful
   // login, anonymous login or close, the session's jobs and filesystem
   // operations are cancelled; after those and disconnect_idle its idle connection is dropped.
   ApiStatus OpenSession(const ApiSessionOpenParams &params, ApiSessionInfo *out);
   ApiStatus LoginSession(const char *session_id, const char *user, const char *password, bool verify,
                          ApiSessionInfo *out);
   ApiStatus AnonymousLoginSession(const char *session_id, bool verify, ApiSessionInfo *out);
   ApiStatus ChangeRemoteDir(const char *session_id, const char *remote_path, bool verify, ApiSessionInfo *out);
   ApiStatus SetLocalDir(const char *session_id, const char *local_path, ApiSessionInfo *out);
   ApiStatus DisconnectIdleSession(const char *session_id, bool all_sessions);
   ApiStatus CloseSession(const char *session_id, bool disconnect);
   ApiStatus AssignSlotFromSession(const char *slot_name, const char *session_id, ApiSlotEntry *out);
   ApiStatus SetSlotUrl(const char *slot_name, const char *url, ApiSlotEntry *out);
   ApiStatus OpenSessionFromSlot(const char *slot_name, ApiSessionInfo *out);
   ApiStatus DeleteSlot(const char *slot_name);
   ApiStatus AdoptCachedSession(int pool_index, ApiSessionInfo *out);
   ApiStatus CloseCachedSession(int pool_index);
   ApiStatus ClearCachedSessions(int *out_closed_count);

   // Bookmark, alias and listing-cache changes also seal the policy first.
   ApiStatus SetBookmark(const char *name, const char *url, bool save_password);
   ApiStatus DeleteBookmark(const char *name);
   ApiStatus SetAlias(const char *name, const char *value);
   ApiStatus DeleteAlias(const char *name);
   ApiStatus FlushCache();
   ApiStatus ConfigureCache(int enable_tri, long max_bytes, const char *expire, const char *expire_negative,
                            int cache_empty_tri);

   // Starting, killing, suspending and resuming a job also seal the policy first.
   ApiStatus StartJob(const lftp_api_action_t *action, ApiJobInfo *out);
   ApiStatus KillJob(const char *job_id);
   ApiStatus SuspendJob(const char *job_id);
   ApiStatus ResumeJob(const char *job_id);

   // Every queue call that changes something seals the policy first; the reads go
   // through Jobs().
   ApiStatus CreateQueue(const char *name, int parallel, bool frozen, ApiQueueInfo *out);
   ApiStatus DeleteQueue(const char *queue_id);
   ApiStatus AddItem(const char *queue_id, const lftp_api_action_t *action, long position, ApiJobInfo *out);
   ApiStatus MoveItem(const char *job_id, const char *to_queue_id, long position);
   ApiStatus DeleteItem(const char *job_id);
   ApiStatus FreezeQueue(const char *queue_id);
   ApiStatus StartQueue(const char *queue_id);
   ApiStatus SetParallel(const char *queue_id, int n);

   // Creating and deleting a schedule seal the policy first; the list goes
   // through Jobs(). Events have no calls of their own here beyond
   // EnableEvents() and DisableEvents(): they are read through Events().
   ApiStatus CreateSchedule(const lftp_api_action_t *action, const ApiScheduleParams &params,
                            ApiScheduleInfo *out);
   ApiStatus DeleteSchedule(const char *schedule_id);
};

} // namespace lftp_api

#endif // API_CONTEXT_H
