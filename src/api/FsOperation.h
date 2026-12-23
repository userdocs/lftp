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

#ifndef API_FS_OPERATION_H
#define API_FS_OPERATION_H

#include "api/FilesystemService.h"
#include "api/FsBackend.h"
#include "FileSet.h"
#include "Ref.h"
#include "SMTask.h"

namespace lftp_api {

// The limits of one operation, after defaults have been filled in.
struct FsLimits {
   long max_entries;
   long depth_cap;
   long long max_result_bytes;
   long timeout_ms;
};

// Limits of one call. 0 in a field of the caller's limits means the default;
// a negative value or one above the maximum is INVALID_ARGUMENT.
ApiStatus fs_resolve_limits(const lftp_api_fs_limits_t &asked, FsLimits *out);

// CLOCK_MONOTONIC in milliseconds.
long long fs_monotonic_ms();

// The API type of an entry. The local lister gives no type to a FIFO, a socket
// or a device (it has a mode only): OTHER, on a local backend.
lftp_api_fs_type_t fs_entry_type(const FileInfo &fi, bool local);
// Everything of an entry that comes from the FileInfo (not path, depth or operable).
void fs_fill_entry(ApiFsEntry *e, const FileInfo &fi, bool local);

// One running operation of FilesystemService. A plain object in the service's
// table, not an SMTask; the objects inside its backend are tasks and are
// advanced by SMTask::Schedule(). Every Tick() does a bounded amount of work.
class FsOperation {
   FsOperation(const FsOperation &);
   FsOperation &operator=(const FsOperation &);

   Ref<FsBackend> backend;
   ApiFsOperation rec;
   SMTaskRef<FileAccess> worker;
   RefArray<ApiFsEntry> entries;          // not xarray_p: its virtual dispose trips clang-analyzer in destructors
   RefArray<ApiFsItemError> item_errors;
   FsLimits limits;
   long long result_bytes;         // charged to this operation
   long long held_bytes;           // memory of the work in progress, charged to the context only
   long long *context_bytes;       // charged to the context
   long long context_cap;
   long long deadline_ms;
   bool owned, paused;
   long long left_ms;              // paused and idle: what was left when the clock stopped; -1: it runs

   void Close();

protected:
   // The part of an operation's results that the subclass fills in is reached
   // through the helpers below; `backend` only through Backend().
   FsBackend *Backend() const { return backend.get_non_const(); }
   const FsLimits &Limits() const { return limits; }
   ApiFsOperation &Record() { return rec; }
   ApiFsEntry *MutableEntry(int i) const { return entries[i].get_non_const(); }

   // Takes `bytes` from this operation's and the context's result memory.
   // False, with nothing taken, when either limit would be exceeded.
   bool Charge(long long bytes);
   // Gives back `bytes` that Charge() took.
   void Uncharge(long long bytes);
   // Takes ownership of e. False (e is gone) when max_entries or the result
   // memory is reached; the matching LFTP_API_FS_TRUNC_* bit is then set.
   bool AddEntry(ApiFsEntry *e);
   // Counts the failure; stores it while fewer than 1000 are stored and memory allows.
   void AddItemError(const char *path, const ApiStatus &st);
   // Ends the operation: DONE for an ok status, FAILED otherwise. The backend's
   // connection (if any) is kept for TakeWorker(); the backend is dropped.
   // Call it only from Tick(): the service collects the connection after the tick.
   void Finish(const ApiStatus &st);
   // Takes `bytes` from the context's result memory for work in progress (a
   // directory listing that a walk holds). False, with nothing taken, when the
   // context's limit would be exceeded. Give it back with ReleaseHeld(); the
   // destructor returns what is still held.
   bool HoldBytes(long long bytes);
   void ReleaseHeld(long long bytes);
   // What this operation may still take: the smaller of its own and the context's
   // remaining result memory, at least 1.
   long long BudgetLeft() const;
   // Cancel and timeout call this after the backend is gone: free what the
   // operation still holds for its remaining work (not the results).
   virtual void DropPendingWork() {}
   // Finish() has made the operation FAILED with an error: results that must not
   // be read after such a failure are freed here. A timeout and a cancel keep
   // their results and do not call this.
   virtual void OnFailed() {}

public:
   // Takes ownership of the backend. ctx_bytes is the context's counter of
   // result memory, which must outlive this object.
   FsOperation(FsBackend *be, lftp_api_fs_op_kind_t kind, const char *op_id, const char *session_id,
               const FsLimits &lim, long long *ctx_bytes, long long ctx_cap);
   virtual ~FsOperation();

   // Called before the timeout is checked: takes a result that has already
   // arrived, so that a timeout in the same step cannot lose a confirmed change.
   // Never ends the operation and never starts a request: it is called while the
   // operation is paused too. Only called while RUNNING.
   virtual void Settle() {}
   // One bounded step. Only called while RUNNING and not paused.
   virtual void Tick() = 0;

   // A job's operation: see FsStartOptions::owned.
   void SetOwned(bool is_owned) { owned = is_owned; }
   bool IsOwned() const { return owned; }
   // A paused operation stays RUNNING and is not ticked. Its clock runs while the
   // backend is busy and stands while it is not.
   void Pause(long long now_ms);
   void Resume(long long now_ms);
   bool IsPaused() const { return paused && IsRunning(); }
   // Of a running operation: whether it acts on this machine's files.
   bool IsLocal() const { return backend.get() && backend->IsLocal(); }
   // For a paused operation, after Settle(): stops or starts the clock.
   void UpdateClock(long long now_ms);
   // When CheckTimeout() will end the operation; -1: ended, or the clock stands.
   long long Deadline() const { return IsRunning() && left_ms < 0 ? deadline_ms : -1; }

   bool IsRunning() const { return rec.state == LFTP_API_FS_RUNNING; }
   const ApiFsOperation &Info() const { return rec; }
   const char *Id() const { return rec.op_id.get(); }
   const char *SessionId() const { return rec.session_id.get(); }
   // The object that has the connection of a running operation; 0 when it has ended or is local.
   const FileAccess *Access() const { return backend.get() ? backend.get()->Access() : 0; }
   int EntryCount() const { return entries.count(); }
   // Memory held for work in progress (not results): 0 when the operation has ended.
   long long HeldBytes() const { return held_bytes; }
   const ApiFsEntry *EntryAt(int i) const { return entries[i].get(); }
   int ItemErrorCount() const { return item_errors.count(); }
   const ApiFsItemError *ItemErrorAt(int i) const { return item_errors[i].get(); }
   // For masking a stored path (see FilesystemService::BeforeIdentityChange()).
   ApiFsItemError *MutableItemError(int i) const { return item_errors[i].get_non_const(); }

   // RUNNING to CANCELLED. The backend is aborted and dropped; results stay.
   void Cancel();
   // RUNNING to FAILED with TIMEOUT when the deadline has passed and the clock runs.
   bool CheckTimeout(long long now_ms);
   // The connection of a finished operation, for the service to keep as the
   // session's idle worker; the caller owns it (reference count 0). 0 when none.
   FileAccess *TakeWorker();
};

// `list` (cls, recls, ls, rels): one directory, or one path by itself.
class FsListOperation : public FsOperation {
   enum phase_t { LISTING, CONVERTING, INSPECTING, FINISHED };

   phase_t phase;
   xstring_c base;          // the typed operand without trailing slashes; "" for the session's directory
   xstring_c resolved;      // resolved path of the listing
   bool itself;
   bool refresh;
   bool entry_is_start;     // the entries describe the start path, not the contents of a directory
   Ref<FileSet> set;
   int next_info;           // next FileInfo of `set` to convert
   xarray<int> to_inspect;  // entries without type and mode: why?
   int next_inspect;
   bool inspect_started;

   void Convert();
   void Inspect();
   void DropPendingWork();
   void FillEntry(ApiFsEntry *e, FileInfo *fi) const;
   void EntryPath(const char *name, bool operable, xstring &out) const;

public:
   FsListOperation(FsBackend *be, const char *op_id, const char *session_id, const FsLimits &lim,
                   long long *ctx_bytes, long long ctx_cap);
   // `operand` as typed ("" for the session's directory), `resolved_path` from
   // FsBackend::Resolve(). Starts the backend; on an error the operation must be dropped.
   ApiStatus Begin(const char *operand, const char *resolved_path, bool itself_only, bool refresh_cache,
                   bool exact);
   void Tick();
};

// `cat`: the bytes of one regular file, held in memory (charged to the operation
// and the context). Reads one byte more than max_bytes to tell a file of exactly
// that size from a longer one. After a failure other than a timeout no byte can be read; a timeout or a cancel keeps what was read.
class FsCatOperation : public FsOperation {
   enum phase_t { OPENING, READING };

   phase_t phase;
   long long max_bytes;
   bool allow_truncate;
   Ref<xstring> data;      // freed on a failure (not a timeout), so that nothing is left to read
   size_t reserved;        // what `data` has room for: grown by doubling, never above max_bytes

   void DropData();
   void Fail(const ApiStatus &st);
   // The file has more than the operation may hold: fail, or keep what is held.
   void Over(int flag, const char *why);
   void OnFailed() { DropData(); }

public:
   FsCatOperation(FsBackend *be, const char *op_id, const char *session_id, const FsLimits &lim,
                  long long *ctx_bytes, long long ctx_cap, long long max_bytes_to_hold, bool truncate_ok);
   // `resolved_path` from FsBackend::Resolve(). Starts the backend; on an error the
   // operation must be dropped.
   ApiStatus Begin(const char *resolved_path, long long offset);
   void Tick();
   // Up to max bytes (0: all) from offset of what is held; nothing after a failure
   // other than a timeout.
   void CopyData(long long offset, long long max, xstring *out) const;
};

} // namespace lftp_api

#endif // API_FS_OPERATION_H
