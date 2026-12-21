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
#include "api/FilesystemService.h"
#include "api/ApiText.h"
#include "api/FsOperation.h"
#include "api/FsPath.h"
#include "api/FsTree.h"
#include "api/LocalFsBackend.h"
#include "api/RemoteFsBackend.h"

namespace lftp_api {

// Operations of one context (design D5).
static const int max_running_ops = 16;
static const int max_held_ops = 64;
// A new start needs at least this much room left in the context's result memory.
static const long long start_headroom_bytes = 4096;
static const long default_entries_per_call = 1000;
static const long max_entries_per_call = 10000;
// Operands per call and bytes per operand.
static const size_t max_operands = 1000;
static const size_t max_operand_bytes = 4096;
// `cat` (design D5).
static const long long cat_default_bytes = 1024LL * 1024;
static const long long cat_max_bytes = 16LL * 1024 * 1024;

ApiFsEntry::ApiFsEntry()
   : operable(true), type(LFTP_API_FS_TYPE_UNKNOWN), depth(0),
     has_size(false), size(0), has_mtime(false), mtime(0), mtime_precision(0), has_mode(false), mode(0),
     nlinks(0), du_files(0)
{
}

ApiFsItemError::ApiFsItemError()
   : code(LFTP_API_OK), sys_errno(0)
{
}

ApiFsOperation::ApiFsOperation()
   : kind(LFTP_API_FS_LIST), state(LFTP_API_FS_RUNNING), error_code(LFTP_API_OK),
     entry_count(0), byte_count(0), items_ok(0), items_failed(0), truncated(0)
{
}

ApiFsOperation::ApiFsOperation(const ApiFsOperation &other)
   : kind(LFTP_API_FS_LIST), state(LFTP_API_FS_RUNNING), error_code(LFTP_API_OK),
     entry_count(0), byte_count(0), items_ok(0), items_failed(0), truncated(0)
{
   *this = other;
}

ApiFsOperation &ApiFsOperation::operator=(const ApiFsOperation &other)
{
   if(this == &other)
      return *this;
   op_id.set(api_nz(other.op_id.get()));
   session_id.set(api_nz(other.session_id.get()));
   kind = other.kind;
   state = other.state;
   error_code = other.error_code;
   error_message.set(api_nz(other.error_message.get()));
   entry_count = other.entry_count;
   byte_count = other.byte_count;
   items_ok = other.items_ok;
   items_failed = other.items_failed;
   truncated = other.truncated;
   return *this;
}

static void copy_entry(const ApiFsEntry &src, ApiFsEntry *dst)
{
   dst->name.set(api_nz(src.name.get()));
   dst->path.set(api_nz(src.path.get()));
   dst->operable = src.operable;
   dst->type = src.type;
   dst->depth = src.depth;
   dst->has_size = src.has_size;
   dst->size = src.size;
   dst->has_mtime = src.has_mtime;
   dst->mtime = src.mtime;
   dst->mtime_precision = src.mtime_precision;
   dst->has_mode = src.has_mode;
   dst->mode = src.mode;
   dst->user.set(api_nz(src.user.get()));
   dst->group.set(api_nz(src.group.get()));
   dst->nlinks = src.nlinks;
   dst->link_target.set(api_nz(src.link_target.get()));
   dst->du_files = src.du_files;
}

FilesystemService::FilesystemService(const ApiPolicy &pol, SessionSlotService &sess, long long context_result_bytes)
   : policy(pol), sessions(sess), context_cap(context_result_bytes), context_bytes(0), next_id(0)
{
}

FilesystemService::~FilesystemService()
{
   // Every operation is aborted and freed here, before the sessions go: the
   // backends hold open descriptors and connections.
   ops.truncate();
   workers.truncate();
}

FsOperation *FilesystemService::FindOp(const char *op_id) const
{
   if(!api_has(op_id))
      return 0;
   for(int i = 0; i < ops.count(); i++) {
      if(!strcmp(ops[i]->Id(), op_id))
         return ops[i].get_non_const();
   }
   return 0;
}

int FilesystemService::RunningCount() const
{
   int n = 0;
   for(int i = 0; i < ops.count(); i++) {
      if(ops[i]->IsRunning())
         n++;
   }
   return n;
}

void FilesystemService::StoreWorker(const char *session_id, FileAccess *fa)
{
   for(int i = 0; i < workers.count(); i++) {
      if(!strcmp(workers[i]->session_id, session_id)) {
         workers[i]->fa = fa;   // replaces (and so frees) the earlier one
         return;
      }
   }
   Worker *w = new Worker;
   w->session_id.set(session_id);
   w->fa = fa;
   workers.append(w);
}

void FilesystemService::DropWorker(const char *session_id)
{
   for(int i = 0; i < workers.count(); i++) {
      if(!strcmp(workers[i]->session_id, session_id)) {
         workers.remove(i);
         return;
      }
   }
}

void FilesystemService::TickOperations()
{
   const long long now = fs_monotonic_ms();
   for(int i = 0; i < ops.count(); i++) {
      FsOperation *op = ops[i].get_non_const();
      if(!op->IsRunning())
         continue;
      if(!op->CheckTimeout(now))
         op->Tick();
      if(!op->IsRunning()) {
         FileAccess *w = op->TakeWorker();
         if(w)
            StoreWorker(op->SessionId(), w);
      }
   }
}

ApiStatus FilesystemService::PrepareBackend(const char *session_id, const char *operand, bool follow_leaf,
                                            const char *remote_text, const char *field, Ref<FsBackend> &backend,
                                            xstring *resolved)
{
   FileAccess *raw = 0;
   ApiStatus st = sessions.CloneForOperation(session_id, &raw);
   if(!st.ok())
      return st;
   SMTaskRef<FileAccess> clone(raw);
   if(!strcmp(clone->GetProto(), "file")) {
      // A file: session needs nothing but its directory from the clone.
      xstring_c cwd;
      cwd.set(api_nz(clone->GetCwd().path.get()));
      clone.unset();
      if(!api_has(cwd))
         return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "session has no working directory", "session_id");
      backend = new LocalFsBackend(policy, cwd);
   } else {
      // A remote name may not carry a control character: the server would take it for a command.
      st = fs_check_operand(remote_text, false, field);
      if(!st.ok())
         return st;
      backend = new RemoteFsBackend(clone.borrow());
   }
   return backend->Resolve(operand, follow_leaf, resolved);
}

ApiStatus FilesystemService::CheckRoom() const
{
   if(RunningCount() >= max_running_ops)
      return ApiStatus::Error(LFTP_API_ERR_RATE_LIMITED, "too many running operations", "session_id");
   if(ops.count() >= max_held_ops)
      return ApiStatus::Error(LFTP_API_ERR_RATE_LIMITED, "too many operations are held: release finished ones",
                              "session_id");
   if(context_bytes + start_headroom_bytes > context_cap)
      return ApiStatus::Error(LFTP_API_ERR_RATE_LIMITED, "the results held by this context are too large: release some",
                              "session_id");
   return ApiStatus::Ok();
}

void FilesystemService::NextId(xstring &id) const
{
   id.setf("f%lu", next_id + 1);
}

ApiStatus FilesystemService::StartList(const char *session_id, const lftp_api_fs_list_params_t &p,
                                       ApiFsOperation *out)
{
   // `out` may be the record that `session_id` belongs to: copy before clearing.
   xstring_c sid_copy;
   sid_copy.set(api_nz(session_id));
   session_id = sid_copy.get();
   if(out)
      *out = ApiFsOperation();
   if(!api_has(session_id))
      return api_bad_arg("session id is required", "session_id");

   // 1. Limits, 2. operand. The backend repeats the operand check with the
   // rules of its own kind of file system.
   FsLimits lim;
   ApiStatus st = fs_resolve_limits(p.limits, &lim);
   if(!st.ok())
      return st;
   const char *operand = api_has(p.path) ? p.path : ".";
   st = fs_check_operand(operand, true, "path");
   if(!st.ok())
      return st;

   // 3. The session's identity and directory, as they are now; 4. the backend;
   // 5. the path, confined by the policy before anything is opened.
   Ref<FsBackend> backend;
   xstring resolved;
   st = PrepareBackend(session_id, operand, !p.itself, operand, "path", backend, &resolved);
   if(!st.ok())
      return st;

   // 6. Limits of the context.
   st = CheckRoom();
   if(!st.ok())
      return st;

   // 7. The operation. An id is used only by an operation that exists.
   xstring id;
   NextId(id);
   FsListOperation *op = new FsListOperation(backend.borrow(), id, session_id, lim, &context_bytes, context_cap);
   st = op->Begin(api_has(p.path) ? p.path : "", resolved, p.itself != 0, p.refresh != 0, p.exact != 0);
   if(!st.ok()) {
      delete op;
      return st;
   }
   next_id++;
   ops.append(op);
   if(out)
      *out = op->Info();
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::StartFind(const char *session_id, const lftp_api_fs_find_params_t &p,
                                       ApiFsOperation *out)
{
   xstring_c sid_copy;
   sid_copy.set(api_nz(session_id));
   session_id = sid_copy.get();
   if(out)
      *out = ApiFsOperation();
   if(!api_has(session_id))
      return api_bad_arg("session id is required", "session_id");
   FsLimits lim;
   ApiStatus st = fs_resolve_limits(p.limits, &lim);
   if(!st.ok())
      return st;
   if(p.limit_depth && p.max_depth < 0)
      return api_bad_arg("max_depth is negative", "max_depth");
   const char *operand = api_has(p.path) ? p.path : ".";
   st = fs_check_operand(operand, true, "path");
   if(!st.ok())
      return st;
   Ref<FsBackend> backend;
   xstring resolved;
   st = PrepareBackend(session_id, operand, true, operand, "path", backend, &resolved);
   if(!st.ok())
      return st;
   st = CheckRoom();
   if(!st.ok())
      return st;
   xstring id;
   NextId(id);
   FsWalkOperation *op = new FsWalkOperation(backend.borrow(), LFTP_API_FS_FIND, id, session_id, lim, &context_bytes,
                                             context_cap, p.limit_depth ? p.max_depth : -1, p.refresh != 0);
   st = op->BeginFind(api_has(p.path) ? p.path : "", resolved);
   if(!st.ok()) {
      delete op;
      return st;
   }
   next_id++;
   ops.append(op);
   if(out)
      *out = op->Info();
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::StartDu(const char *session_id, const lftp_api_fs_du_params_t &p, ApiFsOperation *out)
{
   xstring_c sid_copy;
   sid_copy.set(api_nz(session_id));
   session_id = sid_copy.get();
   if(out)
      *out = ApiFsOperation();
   if(!api_has(session_id))
      return api_bad_arg("session id is required", "session_id");
   FsLimits lim;
   ApiStatus st = fs_resolve_limits(p.limits, &lim);
   if(!st.ok())
      return st;
   if(p.limit_depth && p.max_depth < 0)
      return api_bad_arg("max_depth is negative", "max_depth");
   if(p.block_size < 0)
      return api_bad_arg("block_size is negative", "block_size");
   if(p.exclude_count > max_operands || (p.exclude_count > 0 && !p.exclude_globs))
      return api_bad_arg("exclude_globs is missing or has too many entries", "exclude_globs");
   for(size_t i = 0; i < p.exclude_count; i++) {
      if(!api_has(p.exclude_globs[i]) || strlen(p.exclude_globs[i]) > max_operand_bytes)
         return api_bad_arg("an exclude glob is empty or too long", "exclude_globs");
   }
   const char *operand = api_has(p.path) ? p.path : ".";
   st = fs_check_operand(operand, true, "path");
   if(!st.ok())
      return st;
   Ref<FsBackend> backend;
   xstring resolved;
   st = PrepareBackend(session_id, operand, true, operand, "path", backend, &resolved);
   if(!st.ok())
      return st;
   st = CheckRoom();
   if(!st.ok())
      return st;
   xstring id;
   NextId(id);
   FsWalkOperation *op = new FsWalkOperation(backend.borrow(), LFTP_API_FS_DU, id, session_id, lim, &context_bytes,
                                             context_cap, -1, p.refresh != 0);
   st = op->BeginDu(api_has(p.path) ? p.path : "", resolved, p.limit_depth ? p.max_depth : -1, p.all_files != 0,
                    p.separate_dirs != 0, p.block_size, p.exclude_globs, p.exclude_count);
   if(!st.ok()) {
      delete op;
      return st;
   }
   next_id++;
   ops.append(op);
   if(out)
      *out = op->Info();
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::StartGlob(const char *session_id, const lftp_api_fs_glob_params_t &p,
                                       ApiFsOperation *out)
{
   xstring_c sid_copy;
   sid_copy.set(api_nz(session_id));
   session_id = sid_copy.get();
   if(out)
      *out = ApiFsOperation();
   if(!api_has(session_id))
      return api_bad_arg("session id is required", "session_id");
   FsLimits lim;
   ApiStatus st = fs_resolve_limits(p.limits, &lim);
   if(!st.ok())
      return st;
   if(p.type != LFTP_API_FS_GLOB_ANY && p.type != LFTP_API_FS_GLOB_FILES && p.type != LFTP_API_FS_GLOB_DIRS)
      return api_bad_arg("unknown type", "type");
   if(!api_has(p.pattern))
      return api_bad_arg("pattern is required", "pattern");
   st = fs_check_operand(p.pattern, true, "pattern");
   if(!st.ok())
      return st;
   // The base (the components before the first wildcard) is an operand like any
   // other; the rest is matched against listings.
   xstring base, rest;
   bool trailing_slash = false;
   fs_glob_split(p.pattern, base, rest, &trailing_slash);
   const lftp_api_fs_glob_type_t type = (trailing_slash && p.type == LFTP_API_FS_GLOB_ANY) ? LFTP_API_FS_GLOB_DIRS : p.type;
   const char *operand = base.length() > 0 ? base.get() : ".";
   Ref<FsBackend> backend;
   xstring resolved;
   st = PrepareBackend(session_id, operand, rest.length() > 0, p.pattern, "pattern", backend, &resolved);
   if(!st.ok())
      return st;
   st = CheckRoom();
   if(!st.ok())
      return st;
   xstring id;
   NextId(id);
   FsWalkOperation *op = new FsWalkOperation(backend.borrow(), LFTP_API_FS_GLOB, id, session_id, lim, &context_bytes,
                                             context_cap, -1, p.refresh != 0);
   st = op->BeginGlob(base, resolved, rest, type);
   if(!st.ok()) {
      delete op;
      return st;
   }
   next_id++;
   ops.append(op);
   if(out)
      *out = op->Info();
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::StartCat(const char *session_id, const lftp_api_fs_cat_params_t &p, ApiFsOperation *out)
{
   xstring_c sid_copy;
   sid_copy.set(api_nz(session_id));
   session_id = sid_copy.get();
   if(out)
      *out = ApiFsOperation();
   if(!api_has(session_id))
      return api_bad_arg("session id is required", "session_id");
   if(p.offset < 0)
      return api_bad_arg("offset is negative", "offset");
   if(p.max_bytes < 0)
      return api_bad_arg("max_bytes is negative", "max_bytes");
   if(p.max_bytes > cat_max_bytes)
      return ApiStatus::Error(LFTP_API_ERR_PAYLOAD_TOO_LARGE, "max_bytes is above 16 MiB", "max_bytes");
   // The operation's own memory limit is not what the caller asks for: only the
   // timeout is, and the bytes held are checked against max_bytes.
   lftp_api_fs_limits_t asked;
   memset(&asked, 0, sizeof(asked));
   asked.timeout_ms = p.timeout_ms;
   FsLimits lim;
   ApiStatus st = fs_resolve_limits(asked, &lim);
   if(!st.ok())
      return st;
   if(!api_has(p.path))
      return api_bad_arg("path is required", "path");
   st = fs_check_operand(p.path, true, "path");
   if(!st.ok())
      return st;
   // A name that ends in a slash is a directory, and "." and ".." are too.
   xstring leaf_check, leaf;
   fs_split(p.path, leaf_check, leaf);
   if(p.path[strlen(p.path) - 1] == '/' || !fs_name_is_operable(leaf, true))
      return api_bad_arg("path does not name a file", "path");
   Ref<FsBackend> backend;
   xstring resolved;
   st = PrepareBackend(session_id, p.path, true, p.path, "path", backend, &resolved);
   if(!st.ok())
      return st;
   st = CheckRoom();
   if(!st.ok())
      return st;
   xstring id;
   NextId(id);
   FsCatOperation *op = new FsCatOperation(backend.borrow(), id, session_id, lim, &context_bytes, context_cap,
                                           p.max_bytes ? p.max_bytes : cat_default_bytes, p.allow_truncate != 0);
   st = op->Begin(resolved, p.offset);
   if(!st.ok()) {
      delete op;
      return st;
   }
   next_id++;
   ops.append(op);
   if(out)
      *out = op->Info();
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::ReadOperationData(const char *op_id, long long offset, long long max_bytes,
                                               xstring *out) const
{
   if(!out)
      return api_bad_arg("output pointer is null", "out");
   out->set("");
   if(!api_has(op_id))
      return api_bad_arg("operation id is required", "op_id");
   if(offset < 0)
      return api_bad_arg("offset is negative", "offset");
   if(max_bytes < 0)
      return api_bad_arg("max_bytes is negative", "max_bytes");
   FsOperation *op = FindOp(op_id);
   if(!op)
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such operation", "op_id");
   if(op->Info().kind != LFTP_API_FS_CAT)
      return api_bad_arg("the operation is not a cat", "op_id");
   static_cast<const FsCatOperation *>(op)->CopyData(offset, max_bytes, out);
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::GetOperation(const char *op_id, ApiFsOperation *out) const
{
   if(!out)
      return api_bad_arg("output pointer is null", "out");
   if(!api_has(op_id))
      return api_bad_arg("operation id is required", "op_id");
   FsOperation *op = FindOp(op_id);
   if(!op)
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such operation", "op_id");
   *out = op->Info();
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::ListOperations(xarray_p<ApiFsOperation> &out) const
{
   out.truncate();
   for(int i = 0; i < ops.count(); i++) {
      ApiFsOperation *copy = new ApiFsOperation;
      *copy = ops[i]->Info();
      out.append(copy);
   }
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::GetEntries(const char *op_id, long offset, long max_count,
                                        xarray_p<ApiFsEntry> &out) const
{
   out.truncate();
   if(!api_has(op_id))
      return api_bad_arg("operation id is required", "op_id");
   if(offset < 0)
      return api_bad_arg("offset is negative", "offset");
   if(max_count < 0)
      return api_bad_arg("max_count is negative", "max_count");
   FsOperation *op = FindOp(op_id);
   if(!op)
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such operation", "op_id");
   if(max_count == 0)
      max_count = default_entries_per_call;
   if(max_count > max_entries_per_call)
      max_count = max_entries_per_call;
   const long total = op->EntryCount();
   for(long i = offset; i < total && i - offset < max_count; i++) {
      ApiFsEntry *copy = new ApiFsEntry;
      copy_entry(*op->EntryAt(static_cast<int>(i)), copy);
      out.append(copy);
   }
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::GetItemErrors(const char *op_id, xarray_p<ApiFsItemError> &out) const
{
   out.truncate();
   if(!api_has(op_id))
      return api_bad_arg("operation id is required", "op_id");
   FsOperation *op = FindOp(op_id);
   if(!op)
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such operation", "op_id");
   for(int i = 0; i < op->ItemErrorCount(); i++) {
      const ApiFsItemError *src = op->ItemErrorAt(i);
      ApiFsItemError *copy = new ApiFsItemError;
      copy->path.set(api_nz(src->path.get()));
      copy->code = src->code;
      copy->message.set(api_nz(src->message.get()));
      copy->sys_errno = src->sys_errno;
      out.append(copy);
   }
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::CancelOperation(const char *op_id)
{
   if(!api_has(op_id))
      return api_bad_arg("operation id is required", "op_id");
   FsOperation *op = FindOp(op_id);
   if(!op)
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such operation", "op_id");
   if(!op->IsRunning())
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "operation has already ended", "op_id");
   op->Cancel();
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::ReleaseOperation(const char *op_id)
{
   if(!api_has(op_id))
      return api_bad_arg("operation id is required", "op_id");
   for(int i = 0; i < ops.count(); i++) {
      if(strcmp(ops[i]->Id(), op_id) != 0)
         continue;
      if(ops[i]->IsRunning())
         return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "operation is still running: cancel it first", "op_id");
      ops.remove(i);
      return ApiStatus::Ok();
   }
   return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such operation", "op_id");
}

void FilesystemService::ReleaseSession(const char *session_id, bool cancel_running)
{
   if(!api_has(session_id))
      return;
   DropWorker(session_id);
   if(!cancel_running)
      return;
   for(int i = 0; i < ops.count(); i++) {
      if(ops[i]->IsRunning() && !strcmp(ops[i]->SessionId(), session_id))
         ops[i]->Cancel();
   }
}

} // namespace lftp_api
