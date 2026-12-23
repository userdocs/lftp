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

#ifndef API_FILESYSTEM_SERVICE_H
#define API_FILESYSTEM_SERVICE_H

#include "lftp/api.h"
#include "api/ApiPolicy.h"
#include "api/ApiStatus.h"
#include "api/SessionSlotService.h"
#include "FileAccess.h"
#include "Ref.h"
#include "SMTask.h"
#include "xarray.h"
#include "xstring.h"

namespace lftp_api {

struct ApiFsEntry {
   xstring_c name;               // as received
   xstring_c path;               // usable as an operand; "" when !operable
   bool operable;
   lftp_api_fs_type_t type;
   int depth;                    // 0: the start path or a direct child of a listed directory
   bool has_size;  long long size;
   bool has_mtime; long long mtime; int mtime_precision;
   bool has_mode;  unsigned mode;
   xstring_c user, group;        // "" when unknown
   int nlinks;                   // 0 when unknown
   xstring_c link_target;        // redacted for REDIRECT
   long long du_files;           // files counted below a du entry
   ApiFsEntry();
};

struct ApiFsItemError {
   xstring_c path;
   lftp_api_err_t code;
   xstring_c message;
   int sys_errno;
   ApiFsItemError();
};

struct ApiFsOperation {
   xstring_c op_id, session_id;
   lftp_api_fs_op_kind_t kind;
   lftp_api_fs_op_state_t state;
   lftp_api_err_t error_code;
   xstring_c error_message;      // redacted
   long entry_count;
   long long byte_count;         // cat: bytes held; du: total size
   long items_ok, items_failed;
   int truncated;                // LFTP_API_FS_TRUNC_* bits
   ApiFsOperation();
   ApiFsOperation(const ApiFsOperation &other);
   ApiFsOperation &operator=(const ApiFsOperation &other);
};

class FsOperation;
class FsBackend;

// How a change is started when it was accepted earlier, or is only to be checked.
struct FsStartOptions {
   // 0: the session's current directory. On a file: session a given one that is not its own
   // canonical form any more (now reached through a link) is POLICY_DENIED, field "cwd".
   const FileAccess::Path *cwd;
   bool validate_only;            // every check of a start, but nothing is started
   // The operation belongs to a job: CancelOperation() and ReleaseOperation() refuse it
   // with CONFLICT, and only the owner's functions end and drop it. ReleaseSession()
   // reaches it like any other.
   bool owned;
   FsStartOptions() : cwd(0), validate_only(false), owned(false) {}
};

// Filesystem operations. Every Start* call checks its arguments and returns an
// operation at once; TickOperations() (called once per scheduler step, after
// SMTask::Schedule()) advances the running ones a little, and the caller polls
// GetOperation(). An operation owns everything it needs and never refers to the
// session it was started from: closing the session or changing its directory
// does not reach it. Nothing here blocks.
//
// The service never seals the policy. A caller that wants "starting an operation
// seals" (the C functions do) seals before calling a Start* method.
class FilesystemService : private SessionSlotService::IdentityListener {
   struct Worker {
      xstring_c session_id;
      SMTaskRef<FileAccess> fa;
   };

   const ApiPolicy &policy;
   SessionSlotService &sessions;
   const long long context_cap;      // result memory of all operations together
   long long context_bytes;          // charged by the operations in `ops`
   unsigned long next_id;            // ids are never reused
   RefArray<Worker> workers;         // at most one idle connection per session
   RefArray<FsOperation> ops;        // declared last: destroyed (and aborted) first

   FilesystemService(const FilesystemService &);
   FilesystemService &operator=(const FilesystemService &);

   FsOperation *FindOp(const char *op_id) const;
   // The item errors of a job's operation are masked when they are read, with the
   // session's password of that time: before a login, the old one is masked.
   void BeforeIdentityChange(const char *session_id);
   // The operations that run and are not paused.
   int RunningCount() const;
   // FindOp(), with the reason in *st when the id is empty or unknown (then 0).
   FsOperation *LookUp(const char *op_id, ApiStatus *st) const;
   // Cancel and release, for a caller (owner false) or the owner; each only for its own.
   ApiStatus CancelAs(const char *op_id, bool owner);
   ApiStatus ReleaseAs(const char *op_id, bool owner);
   void StoreWorker(const char *session_id, FileAccess *fa);
   void DropWorker(const char *session_id);
   // The steps every start shares. The operand of a local session is checked
   // before this (fs_check_operand); `remote_text` is what a remote session
   // must also find free of control characters.
   ApiStatus PrepareBackend(const char *session_id, const char *operand, bool follow_leaf, const char *remote_text,
                            const char *field, Ref<FsBackend> &backend, xstring *resolved);
   // Clones the session and makes the backend of its kind, without resolving any operand.
   // With opt->cwd the backend acts there, and guards the session's own directory too.
   ApiStatus MakeBackend(const char *session_id, const char *remote_text, const char *field, Ref<FsBackend> &backend,
                         const FsStartOptions *opt = 0);
   ApiStatus CheckRoom() const;
   void NextId(xstring &id) const;
   // mkdir, rm, rmdir and chmod: the operands, the checks that need no connection, one item each.
   ApiStatus StartPathsOp(lftp_api_fs_op_kind_t kind, const char *session_id, const char *const *paths, size_t count,
                          const lftp_api_fs_limits_t &limits, bool parents, const char *mode_text, ApiFsOperation *out,
                          const FsStartOptions *opt);
   // rm with patterns or recursive, chmod with recursive, and mmv: the operands and the
   // checks that need no connection; the operation scans before it changes anything.
   ApiStatus StartScanOp(lftp_api_fs_op_kind_t kind, const char *session_id, const char *const *paths, size_t count,
                         const lftp_api_fs_limits_t &limits, bool patterns, bool recursive, bool overwrite,
                         const char *mode_text, const char *dest_dir, ApiFsOperation *out, const FsStartOptions *opt);

public:
   // Result memory of one context when nothing else is asked for.
   static long long DefaultContextResultBytes() { return 128LL * 1024 * 1024; }

   FilesystemService(const ApiPolicy &pol, SessionSlotService &sess,
                     long long context_result_bytes = DefaultContextResultBytes());
   ~FilesystemService();

   void TickOperations();

   ApiStatus StartList(const char *session_id, const lftp_api_fs_list_params_t &p, ApiFsOperation *out);
   // find: the path itself, then its tree in order of name, depth first. Links are
   // entries and never entered.
   ApiStatus StartFind(const char *session_id, const lftp_api_fs_find_params_t &p, ApiFsOperation *out);
   // du: one entry per directory (and per file with all_files) with the sum of the
   // sizes (size) and the number of files (du_files) below it; byte_count is the total.
   ApiStatus StartDu(const char *session_id, const lftp_api_fs_du_params_t &p, ApiFsOperation *out);
   // glob: the entries whose path matches the pattern, component by component.
   ApiStatus StartGlob(const char *session_id, const lftp_api_fs_glob_params_t &p, ApiFsOperation *out);
   // cat: the bytes of one regular file (at most 1 MiB, or max_bytes up to 16 MiB).
   // A limit above the maximum is PAYLOAD_TOO_LARGE, a negative offset or limit
   // INVALID_ARGUMENT. The file is opened (and checked) when the operation runs.
   ApiStatus StartCat(const char *session_id, const lftp_api_fs_cat_params_t &p, ApiFsOperation *out);
   // Copies the bytes of a cat that were received, from `offset`, at most
   // `max_bytes` of them (0: all), also while the operation is RUNNING. The data
   // may contain NUL: use out->length(). A FAILED operation holds none, except after a timeout. Any other
   // kind of operation: INVALID_ARGUMENT.
   // Changes. Each acts on the named entries themselves, never on what a symbolic
   // link points to. The operands are all checked before anything is started or
   // sent. A target that is the cwd, the home or an ancestor of either, the root,
   // "~user", a ".." path, an allowed directory or an ancestor of one is refused
   // (INVALID_ARGUMENT) for rm, rmdir, chmod and the source of mv. On a remote
   // session whose home is not known yet, the operation itself lists the first
   // target (which connects) and repeats the check for every target before it
   // changes anything. Item results are in GetItemErrors(). rm with patterns or
   // recursive, chmod with recursive and mmv scan everything before the first
   // change (see api.h).
   //
   // FsStartOptions, for these changes only. `cwd` is copied: relative operands count
   // from it instead of from the session's directory, which is not changed, and the
   // rules above hold for both directories. An empty one is INVALID_ARGUMENT ("cwd").
   // With validate_only the status is the one a start would give now, except that a
   // full service is not a reason: no operation is made, no id used, no connection
   // opened, and *out is left empty.
   ApiStatus StartMkdir(const char *session_id, const lftp_api_fs_paths_params_t &p, ApiFsOperation *out,
                    const FsStartOptions *opt = 0);
   // HTTP: REMOTE_PROTOCOL (a DELETE of a directory takes its tree).
   ApiStatus StartRmdir(const char *session_id, const lftp_api_fs_paths_params_t &p, ApiFsOperation *out,
                    const FsStartOptions *opt = 0);
   ApiStatus StartRm(const char *session_id, const lftp_api_fs_rm_params_t &p, ApiFsOperation *out,
                    const FsStartOptions *opt = 0);
   // An existing target is CONFLICT; with overwrite a file (and nothing else) is replaced.
   ApiStatus StartMv(const char *session_id, const lftp_api_fs_mv_params_t &p, ApiFsOperation *out,
                    const FsStartOptions *opt = 0);
   ApiStatus StartMmv(const char *session_id, const lftp_api_fs_mmv_params_t &p, ApiFsOperation *out,
                    const FsStartOptions *opt = 0);
   // HTTP: REMOTE_PROTOCOL. A symbolic link's target is text; on a local session it
   // must be relative without ".." or an absolute path the policy accepts.
   ApiStatus StartLn(const char *session_id, const lftp_api_fs_ln_params_t &p, ApiFsOperation *out,
                    const FsStartOptions *opt = 0);
   // HTTP: REMOTE_PROTOCOL. A local chmod never adds the setuid or setgid bit (POLICY_DENIED).
   ApiStatus StartChmod(const char *session_id, const lftp_api_fs_chmod_params_t &p, ApiFsOperation *out,
                    const FsStartOptions *opt = 0);
   ApiStatus ReadOperationData(const char *op_id, long long offset, long long max_bytes, xstring *out) const;
   ApiStatus GetOperation(const char *op_id, ApiFsOperation *out) const;
   ApiStatus ListOperations(xarray_p<ApiFsOperation> &out) const;
   // max_count 0: up to 1000. At most 10 000 per call. An offset past the end gives an empty array.
   ApiStatus GetEntries(const char *op_id, long offset, long max_count, xarray_p<ApiFsEntry> &out) const;
   // The paths are the operands and names as they are, for the caller who gave them.
   // Those of an owned operation are masked for its session, as a job's record is.
   // Errors before index `first` are left out, and not masked either.
   ApiStatus GetItemErrors(const char *op_id, xarray_p<ApiFsItemError> &out, int first = 0) const;
   // An owned operation: CONFLICT, here and in ReleaseOperation().
   ApiStatus CancelOperation(const char *op_id);
   // RUNNING: CONFLICT. Gives the result memory back.
   ApiStatus ReleaseOperation(const char *op_id);

   // Whether a start would find room now: otherwise it is refused with RATE_LIMITED.
   bool HasRoom() const;

   // For the owner (the job service) only; no C function calls these four.
   //
   // A paused operation stays RUNNING: nothing new is started for it, but a request
   // on its way goes on, and a change the server confirms is still counted. Its time
   // limit runs while such a request is unanswered and stands otherwise. It does not
   // count among the running operations, but it is still held. Cancel and
   // ReleaseSession() work on it as on a running one.
   // Not running, or paused already: CONFLICT.
   ApiStatus PauseOperation(const char *op_id);
   // Not paused: CONFLICT. RATE_LIMITED, and still paused, while there are as many
   // running operations as there may be.
   ApiStatus ResumeOperation(const char *op_id);
   // As CancelOperation() and ReleaseOperation(), for an owned operation; one that is
   // not owned: CONFLICT.
   ApiStatus CancelOwnedOperation(const char *op_id);
   ApiStatus ReleaseOwnedOperation(const char *op_id);
   bool IsPaused(const char *op_id) const;
   // The next time (fs_monotonic_ms()) at which a running operation times out; -1: none.
   long long NextDeadlineMs() const;
   // Operations are no tasks, so a caller that sleeps in SMTask::Block() does not
   // wake for them by itself. How long it may sleep before the next
   // TickOperations(): 0 ms while a local operation runs, 10 ms while only remote
   // ones do; paused ones do not count. -1: no limit from here.
   int StepWaitMs() const;
   // Drops the idle worker; with cancel_running also cancels the session's operations.
   // Closing a session or logging it in again does not end the operations or drop
   // the worker of this service: the owner of the session calls this afterwards,
   // with cancel_running true when the operations must not go on.
   void ReleaseSession(const char *session_id, bool cancel_running);
   // Idle connections kept for the next operation, one per session at most.
   int IdleWorkerCount() const { return workers.count(); }
   // Result memory that the operations of this context hold now.
   long long ResultBytesInUse() const { return context_bytes; }
   // The objects besides a session's own that hold its connections: the idle
   // workers and those of the operations, running or paused. For a reader of their
   // state, until the next call or step. i is below AccessCount(); *session_id says
   // whose it is, which need not exist any more. 0 for an operation without one
   // (ended, or local).
   int AccessCount() const { return workers.count() + ops.count(); }
   const FileAccess *AccessAt(int i, const char **session_id) const;
};

} // namespace lftp_api

#endif // API_FILESYSTEM_SERVICE_H
