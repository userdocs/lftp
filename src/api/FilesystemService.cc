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
#include <stdlib.h>
#include <string.h>
CDECL_BEGIN
#include "modechange.h"
CDECL_END
#include "api/FilesystemService.h"
#include "api/ApiText.h"
#include "api/FsMutate.h"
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
   sessions.SetIdentityListener(this);
}

FilesystemService::~FilesystemService()
{
   // Every operation is aborted and freed here, before the sessions go: the
   // backends hold open descriptors and connections.
   ops.truncate();
   workers.truncate();
   sessions.SetIdentityListener(0);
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
      if(ops[i]->IsRunning() && !ops[i]->IsPaused())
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
      op->Settle();
      op->UpdateClock(now);   // a paused one only
      if(!op->CheckTimeout(now) && !op->IsPaused())
         op->Tick();
      if(!op->IsRunning()) {
         FileAccess *w = op->TakeWorker();
         if(!w)
            continue;
         xstring_c unused;
         if(sessions.GetSessionLocalCwd(op->SessionId(), &unused).ok()) {
            StoreWorker(op->SessionId(), w);
         } else {
            // The session is gone: nobody will use this connection, and it holds the
            // password. An SMTaskRef deletes it; it never goes to SessionPool.
            SMTaskRef<FileAccess> gone(w);
         }
      }
   }
}

ApiStatus FilesystemService::PrepareBackend(const char *session_id, const char *operand, bool follow_leaf,
                                            const char *remote_text, const char *field, Ref<FsBackend> &backend,
                                            xstring *resolved)
{
   ApiStatus st = MakeBackend(session_id, remote_text, field, backend);
   if(!st.ok())
      return st;
   return backend->Resolve(operand, follow_leaf, resolved);
}

ApiStatus FilesystemService::MakeBackend(const char *session_id, const char *remote_text, const char *field,
                                         Ref<FsBackend> &backend, const FsStartOptions *opt)
{
   FileAccess *raw = 0;
   ApiStatus st = sessions.CloneForOperation(session_id, &raw);
   if(!st.ok())
      return st;
   SMTaskRef<FileAccess> clone(raw);
   const FileAccess::Path *given = opt ? opt->cwd : 0;
   xstring_c own;       // the session's own directory, when the given one differs from it
   bool held = false;
   if(given) {
      if(!api_has(given->path))
         return api_bad_arg("the given directory is empty", "cwd");
      const char *at = api_nz(clone->GetCwd().path.get());   // still the session's
      held = strcmp(at, given->path) != 0;
      if(held)
         own.set(at);
   }
   if(!strcmp(clone->GetProto(), "file")) {
      // A file: session needs nothing but its directory from the clone.
      xstring_c cwd;
      cwd.set(api_nz(given ? given->path.get() : clone->GetCwd().path.get()));
      clone.unset();
      if(!api_has(cwd))
         return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "session has no working directory", "session_id");
      LocalFsBackend *local = new LocalFsBackend(policy, cwd);
      backend = local;
      if(given) {
         // Here, so that no other rule answers first; Resolve() checks it again.
         local->RequireCanonicalCwd();
         st = local->CheckCwd();
         if(!st.ok())
            return st;
      }
   } else {
      // A remote name may not carry a control character: the server would take it for a command.
      st = fs_check_operand(remote_text, false, field);
      if(!st.ok())
         return st;
      if(given) {
         // as CloneForOperation() does for the session's own
         if(!api_text_is_safe(given->path.get(), false) || !api_text_is_safe(given->url.get(), false))
            return api_bad_arg("remote working directory contains control characters", "remote_cwd");
         clone->SetCwd(*given);   // before the backend, which reads is_file
      }
      backend = new RemoteFsBackend(clone.borrow());
   }
   if(held)
      backend->SetAlsoProtected(own);
   return ApiStatus::Ok();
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

bool FilesystemService::HasRoom() const
{
   return CheckRoom().ok();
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

// ---------------------------------------------------------------------------
// Changes
// ---------------------------------------------------------------------------

namespace {

// Frees a compiled mode string that no operation took over.
struct ModeGuard {
   struct mode_change *spec;
   ModeGuard() : spec(0) {}
   ~ModeGuard() { free(spec); }
   struct mode_change *Take()
   {
      struct mode_change *s = spec;
      spec = 0;
      return s;
   }
};

// What a local target is compared with: the directory it is counted from and $HOME,
// each as written and in its canonical form (a symlinked home must not be unlinked
// under its other name), the session's own directory in both forms when another one
// was given, and the allowed directories.
struct LocalFacts {
   xstring_c cwd[2];
   xstring_c home[2];
   xstring_c also[2];
   int cwd_count, home_count, also_count;
   LocalFacts() : cwd_count(0), home_count(0), also_count(0) {}
   void Load(const FsBackend &be)
   {
      xstring_c c, h;
      be.GetLocation(&c, &h);
      Add(cwd, cwd_count, c.get());
      char *real = c.get() && c.get()[0] ? realpath(c.get(), 0) : 0;
      Add(cwd, cwd_count, real);
      free(real);
      const char *held = be.AlsoProtected();
      if(held) {
         Add(also, also_count, held);
         char *held_real = held[0] ? realpath(held, 0) : 0;
         Add(also, also_count, held_real);
         free(held_real);
      }
      const char *typed = getenv("HOME");
      if(typed && typed[0] == '/')
         Add(home, home_count, typed);
      Add(home, home_count, h.get());   // canonical, when HOME is absolute
      if(home_count == 0)
         Add(home, home_count, "");
   }
   static void Add(xstring_c *list, int &count, const char *text)
   {
      if(!text || count >= 2)
         return;
      if(count == 1 && !strcmp(list[0].get(), text))
         return;
      list[count++].set(text);
   }
   // `path` against every cwd, home and held directory. The first refusal wins.
   ApiStatus Check(const char *path, const char *field) const
   {
      for(int i = 0; i < cwd_count; i++) {
         for(int j = 0; j < home_count; j++) {
            ApiStatus st = fs_check_mutation_target(path, cwd[i].get(), home[j].get(), field);
            for(int k = 0; st.ok() && k < also_count; k++)
               st = fs_check_mutation_target(path, cwd[i].get(), home[j].get(), field, also[k].get());
            if(!st.ok())
               return st;
         }
      }
      return ApiStatus::Ok();
   }
};

// The resolved path of a local target against the allowed directories: never one of
// them, nor an ancestor of one (an inner root of two nested ones is safe too).
ApiStatus check_not_a_root(const ApiPolicy &policy, const char *resolved, const char *field)
{
   for(int i = 0; i < policy.AllowedLocalDirCount(); i++) {
      ApiStatus st = fs_check_mutation_target(resolved, policy.AllowedLocalDirAt(i), "", field);
      if(!st.ok()) {
         return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT,
                                 "an allowed directory and its parents cannot be the target", field);
      }
   }
   return ApiStatus::Ok();
}

// The same rules for what a scan finds: the typed and the resolved form against the
// cwd and home, and the resolved one against the allowed directories.
class LocalRules : public FsTargetRules {
   const ApiPolicy &policy;
public:
   LocalFacts facts;
   explicit LocalRules(const ApiPolicy &p) : policy(p) {}
   ApiStatus Check(const char *typed, const char *resolved, const char *field) const
   {
      ApiStatus st = facts.Check(typed, field);
      if(st.ok())
         st = facts.Check(resolved, field);
      if(st.ok())
         st = check_not_a_root(policy, resolved, field);
      return st;
   }
};

bool is_http_proto(const char *p)
{
   return !strcmp(p, "http") || !strcmp(p, "https") || !strcmp(p, "hftp");
}

ApiStatus not_supported(const char *what)
{
   xstring msg;
   msg.setf("Operation not supported: %s", what);
   return ApiStatus::Error(LFTP_API_ERR_REMOTE_PROTOCOL, msg);
}

// A remote operand that a server could read as something else than a path of the cwd.
ApiStatus check_remote_operand(const char *text, const char *field, bool refuse_tilde)
{
   ApiStatus st = fs_check_operand(text, false, field);
   if(!st.ok())
      return st;
   if(fs_has_dotdot_component(text))
      return api_bad_arg("'..' is not allowed in a path that is changed", field);
   if(refuse_tilde && text[0] == '~')
      return api_bad_arg("a path that starts with '~' is not accepted here: write ./~name", field);
   return ApiStatus::Ok();
}

} // namespace

ApiStatus FilesystemService::StartPathsOp(lftp_api_fs_op_kind_t kind, const char *session_id,
                                          const char *const *paths, size_t count, const lftp_api_fs_limits_t &asked,
                                          bool parents, const char *mode_text, ApiFsOperation *out,
                                          const FsStartOptions *opt)
{
   xstring_c sid_copy;
   sid_copy.set(api_nz(session_id));
   session_id = sid_copy.get();
   if(out)
      *out = ApiFsOperation();
   if(!api_has(session_id))
      return api_bad_arg("session id is required", "session_id");
   FsLimits lim;
   ApiStatus st = fs_resolve_limits(asked, &lim);
   if(!st.ok())
      return st;
   if(!paths || count == 0 || count > max_operands)
      return api_bad_arg("paths are missing or there are too many", "paths");
   for(size_t i = 0; i < count; i++) {
      if(!api_has(paths[i]))
         return api_bad_arg("a path is empty", "paths");
      st = fs_check_operand(paths[i], true, "paths");
      if(!st.ok())
         return st;
   }
   ModeGuard mode;
   bool relative_mode = false;
   mode_t absolute_mode = 0;
   if(kind == LFTP_API_FS_CHMOD) {
      if(!api_has(mode_text))
         return api_bad_arg("mode is required", "mode");
      mode.spec = mode_compile(mode_text);
      if(!mode.spec)
         return api_bad_arg("invalid mode string", "mode");
      relative_mode = mode_adjust(07777, false, 0, mode.spec, 0) != mode_adjust(0, false, 0, mode.spec, 0);
      absolute_mode = static_cast<mode_t>(mode_adjust(0, false, 022, mode.spec, 0) & 07777);
   }

   Ref<FsBackend> backend;
   st = MakeBackend(session_id, paths[0], "paths", backend, opt);
   if(!st.ok())
      return st;
   const bool local = backend->IsLocal();
   const bool protect = kind == LFTP_API_FS_RM || kind == LFTP_API_FS_RMDIR || kind == LFTP_API_FS_CHMOD;
   if(!local && is_http_proto(backend->Protocol())) {
      if(kind == LFTP_API_FS_RMDIR)
         return not_supported("rmdir is refused on HTTP: a DELETE of a directory takes its whole tree");
      if(kind == LFTP_API_FS_CHMOD)
         return not_supported("chmod");
   }
   // A local chmod never adds the setuid or setgid bit, because a file that this
   // process owns would hand its identity to other users of the machine.
   if(local && kind == LFTP_API_FS_CHMOD && (absolute_mode & 06000))
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "the setuid and setgid bits cannot be set", "mode");
   if(local && kind == LFTP_API_FS_CHMOD && relative_mode && (mode_adjust(0, false, 022, mode.spec, 0) & 06000))
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "the setuid and setgid bits cannot be set", "mode");

   // Every operand, before anything is started.
   LocalFacts facts;
   if(local)
      facts.Load(*backend);
   RefArray<xstring> resolved;
   for(size_t i = 0; i < count; i++) {
      if(local) {
         if(protect) {
            st = facts.Check(paths[i], "paths");
            if(!st.ok())
               return st;
         }
      } else {
         st = check_remote_operand(paths[i], "paths", kind == LFTP_API_FS_MKDIR);
         if(!st.ok())
            return st;
      }
      xstring *r = new xstring;
      resolved.append(r);
      st = backend->Resolve(paths[i], false, r);
      if(!st.ok())
         return st;
      if(local && protect) {
         st = facts.Check(*r, "paths");
         if(st.ok())
            st = check_not_a_root(policy, *r, "paths");
         if(!st.ok())
            return st;
      }
   }

   const bool validate_only = opt && opt->validate_only;
   st = validate_only ? ApiStatus::Ok() : CheckRoom();
   if(!st.ok())
      return st;
   xstring id;
   NextId(id);
   FsMutateOperation *op = new FsMutateOperation(backend.borrow(), kind, id, session_id, lim, &context_bytes,
                                                 context_cap);
   for(size_t i = 0; i < count; i++) {
      FsMutation m;
      m.kind = kind == LFTP_API_FS_MKDIR ? FsMutation::MAKE_DIR
             : kind == LFTP_API_FS_RM ? FsMutation::REMOVE_FILE
             : kind == LFTP_API_FS_RMDIR ? FsMutation::REMOVE_DIR : FsMutation::CHANGE_MODE;
      m.path.set(*resolved[static_cast<int>(i)]);
      m.parents = parents;
      m.mode = absolute_mode;
      FsMutateItem *it = op->Append(m);
      it->label.set(paths[i]);
      it->field.set("paths");
      it->protect = protect;
      if(protect)
         it->typed.set(paths[i]);
      it->relative_mode = relative_mode;
      it->no_special_bits = local;
   }
   if(kind == LFTP_API_FS_CHMOD)
      op->SetModeChange(mode.Take());
   st = op->Begin();
   if(!st.ok() || validate_only) {
      delete op;
      return st;
   }
   op->SetOwned(opt && opt->owned);
   next_id++;
   ops.append(op);
   if(out)
      *out = op->Info();
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::StartMkdir(const char *session_id, const lftp_api_fs_paths_params_t &p, ApiFsOperation *out,
                                        const FsStartOptions *opt)
{
   return StartPathsOp(LFTP_API_FS_MKDIR, session_id, p.paths, p.path_count, p.limits, p.parents != 0, 0, out, opt);
}

ApiStatus FilesystemService::StartRmdir(const char *session_id, const lftp_api_fs_paths_params_t &p, ApiFsOperation *out,
                                        const FsStartOptions *opt)
{
   return StartPathsOp(LFTP_API_FS_RMDIR, session_id, p.paths, p.path_count, p.limits, false, 0, out, opt);
}

ApiStatus FilesystemService::StartScanOp(lftp_api_fs_op_kind_t kind, const char *session_id,
                                         const char *const *paths, size_t count, const lftp_api_fs_limits_t &asked,
                                         bool patterns, bool recursive, bool overwrite, const char *mode_text,
                                         const char *dest_dir, ApiFsOperation *out, const FsStartOptions *opt)
{
   xstring_c sid_copy;
   sid_copy.set(api_nz(session_id));
   session_id = sid_copy.get();
   if(out)
      *out = ApiFsOperation();
   if(!api_has(session_id))
      return api_bad_arg("session id is required", "session_id");
   const bool mmv = kind == LFTP_API_FS_MMV;
   const char *field = mmv || patterns ? "patterns" : "paths";
   FsLimits lim;
   ApiStatus st = fs_resolve_limits(asked, &lim);
   if(!st.ok())
      return st;
   if(!paths || count == 0 || count > max_operands)
      return api_bad_arg("paths are missing or there are too many", field);
   for(size_t i = 0; i < count; i++) {
      if(!api_has(paths[i]))
         return api_bad_arg("a path is empty", field);
      st = fs_check_operand(paths[i], true, field);
      if(!st.ok())
         return st;
   }
   if(mmv) {
      if(!api_has(dest_dir))
         return api_bad_arg("dest_dir is required", "dest_dir");
      st = fs_check_operand(dest_dir, true, "dest_dir");
      if(!st.ok())
         return st;
   }
   ModeGuard mode;
   bool relative_mode = false;
   mode_t absolute_mode = 0;
   if(kind == LFTP_API_FS_CHMOD) {
      if(!api_has(mode_text))
         return api_bad_arg("mode is required", "mode");
      mode.spec = mode_compile(mode_text);
      if(!mode.spec)
         return api_bad_arg("invalid mode string", "mode");
      relative_mode = mode_adjust(07777, false, 0, mode.spec, 0) != mode_adjust(0, false, 0, mode.spec, 0);
      absolute_mode = static_cast<mode_t>(mode_adjust(0, false, 022, mode.spec, 0) & 07777);
   }

   Ref<FsBackend> backend;
   st = MakeBackend(session_id, paths[0], field, backend, opt);
   if(!st.ok())
      return st;
   const bool local = backend->IsLocal();
   if(!local && is_http_proto(backend->Protocol()) && kind == LFTP_API_FS_CHMOD)
      return not_supported("chmod");
   if(local && kind == LFTP_API_FS_CHMOD && (absolute_mode & 06000))
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "the setuid and setgid bits cannot be set", "mode");
   if(local && kind == LFTP_API_FS_CHMOD && relative_mode && (mode_adjust(0, false, 022, mode.spec, 0) & 06000))
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "the setuid and setgid bits cannot be set", "mode");

   Ref<LocalRules> rules;
   if(local) {
      rules = new LocalRules(policy);
      rules->facts.Load(*backend);
   }
   xstring dest_resolved;
   if(mmv) {
      // The spellings that mv refuses are refused here too.
      if(!local) {
         st = check_remote_operand(dest_dir, "dest_dir", true);
         if(!st.ok())
            return st;
      }
      st = backend->Resolve(dest_dir, true, &dest_resolved);
      if(!st.ok())
         return st;
   }

   // Every operand, before anything is started.
   RefArray<FsScanOperand> operands;
   for(size_t i = 0; i < count; i++) {
      const char *raw = paths[i];
      FsScanOperand *o = new FsScanOperand;
      operands.append(o);
      xstring literal, base, rest;
      bool dirs_only = false;
      literal.set(raw);
      if(patterns) {
         // "~user" and ".." are refused whatever the wildcards around them, and the
         // base is checked as it reads without its quoting.
         fs_glob_split(raw, base, rest, &dirs_only);
         const char *texts[2] = { raw, base.get() };
         for(int k = 0; k < 2; k++) {
            if(texts[k][0] == '~' && texts[k][1] && texts[k][1] != '/')
               return api_bad_arg("'~user' is not accepted here", field);
            if(fs_has_dotdot_component(texts[k]))
               return api_bad_arg("'..' is not allowed in a path that is changed", field);
         }
         // mmv refuses a remote "~" however it is spelled.
         if(mmv && !local && raw[0] == '~')
            return api_bad_arg("a path that starts with '~' is not accepted here: write ./~name", field);
         if(rest.length() == 0)
            literal.set(base);
      }
      if(rest.length() > 0) {
         if(base.length() > 0) {
            st = local ? fs_check_operand(base, true, field) : check_remote_operand(base, field, mmv);
            if(!st.ok())
               return st;
         }
         xstring resolved;
         st = backend->Resolve(base.length() > 0 ? base.get() : ".", true, &resolved);
         if(!st.ok())
            return st;
         o->typed.set(base);
         o->resolved.set(resolved);
         o->rest.set(rest);
         o->dirs_only = dirs_only;
         continue;
      }
      st = local ? rules->facts.Check(literal, field) : check_remote_operand(literal, field, mmv);
      if(!st.ok())
         return st;
      while(literal.length() > 1 && literal.last_char() == '/')
         literal.truncate(literal.length() - 1);
      xstring resolved;
      st = backend->Resolve(literal, false, &resolved);
      if(!st.ok())
         return st;
      if(local) {
         st = rules->facts.Check(resolved, field);
         if(st.ok())
            st = check_not_a_root(policy, resolved, field);
         if(!st.ok())
            return st;
      }
      o->typed.set(literal);
      o->resolved.set(resolved);
   }

   const bool validate_only = opt && opt->validate_only;
   st = validate_only ? ApiStatus::Ok() : CheckRoom();
   if(!st.ok())
      return st;
   xstring id;
   NextId(id);
   FsMutateOperation *op = new FsMutateOperation(backend.borrow(), kind, id, session_id, lim, &context_bytes,
                                                 context_cap);
   op->SetScan(recursive, overwrite, rules.borrow(), field);
   if(kind == LFTP_API_FS_CHMOD) {
      op->SetScanMode(relative_mode, absolute_mode);
      op->SetModeChange(mode.Take());
   }
   if(mmv)
      op->SetDestination(dest_dir, dest_resolved);
   for(int i = 0; i < operands.count(); i++)
      op->AddOperand(*operands[i]);
   st = op->Begin();
   if(!st.ok()) {
      delete op;
      return st;
   }
   // A remote name that stands for no entry of a directory ("." and "/") is refused
   // by the check above; one that the check lets through is refused here.
   if(!local) {
      for(int i = 0; i < operands.count(); i++) {
         if(api_has(operands[i]->rest))
            continue;
         xstring parent, leaf;
         fs_split(operands[i]->resolved, parent, leaf);
         if(!fs_name_is_operable(leaf, false)) {
            delete op;
            return api_bad_arg("path does not name an entry of a directory", field);
         }
      }
   }
   if(validate_only) {
      delete op;
      return ApiStatus::Ok();
   }
   op->SetOwned(opt && opt->owned);
   next_id++;
   ops.append(op);
   if(out)
      *out = op->Info();
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::StartRm(const char *session_id, const lftp_api_fs_rm_params_t &p, ApiFsOperation *out,
                                     const FsStartOptions *opt)
{
   if(p.patterns || p.recursive) {
      return StartScanOp(LFTP_API_FS_RM, session_id, p.paths, p.path_count, p.limits, p.patterns != 0,
                         p.recursive != 0, false, 0, 0, out, opt);
   }
   return StartPathsOp(LFTP_API_FS_RM, session_id, p.paths, p.path_count, p.limits, false, 0, out, opt);
}

ApiStatus FilesystemService::StartChmod(const char *session_id, const lftp_api_fs_chmod_params_t &p, ApiFsOperation *out,
                                        const FsStartOptions *opt)
{
   // mode_compile() allocates for every operator, so the length comes first.
   if(p.mode && strnlen(p.mode, max_operand_bytes + 1) > max_operand_bytes) {
      if(out)
         *out = ApiFsOperation();
      return api_bad_arg("mode is longer than 4096 bytes", "mode");
   }
   if(p.recursive) {
      return StartScanOp(LFTP_API_FS_CHMOD, session_id, p.paths, p.path_count, p.limits, false, true, false, p.mode, 0,
                         out, opt);
   }
   return StartPathsOp(LFTP_API_FS_CHMOD, session_id, p.paths, p.path_count, p.limits, false, p.mode, out, opt);
}

ApiStatus FilesystemService::StartMmv(const char *session_id, const lftp_api_fs_mmv_params_t &p, ApiFsOperation *out,
                                      const FsStartOptions *opt)
{
   return StartScanOp(LFTP_API_FS_MMV, session_id, p.patterns, p.pattern_count, p.limits, true, false, p.overwrite != 0,
                      0, p.dest_dir, out, opt);
}

ApiStatus FilesystemService::StartMv(const char *session_id, const lftp_api_fs_mv_params_t &p, ApiFsOperation *out,
                                     const FsStartOptions *opt)
{
   xstring_c sid_copy;
   sid_copy.set(api_nz(session_id));
   session_id = sid_copy.get();
   if(out)
      *out = ApiFsOperation();
   if(!api_has(session_id))
      return api_bad_arg("session id is required", "session_id");
   lftp_api_fs_limits_t asked;
   memset(&asked, 0, sizeof(asked));
   asked.timeout_ms = p.timeout_ms;
   FsLimits lim;
   ApiStatus st = fs_resolve_limits(asked, &lim);
   if(!st.ok())
      return st;
   if(!api_has(p.from))
      return api_bad_arg("from is required", "from");
   if(!api_has(p.to))
      return api_bad_arg("to is required", "to");
   st = fs_check_operand(p.from, true, "from");
   if(st.ok())
      st = fs_check_operand(p.to, true, "to");
   if(!st.ok())
      return st;
   // A trailing "/" names a directory to move into: the name of `from` is appended.
   xstring to_text, from_parent, from_leaf;
   fs_split(p.from, from_parent, from_leaf);
   if(!fs_name_is_operable(from_leaf, true))
      return api_bad_arg("from does not name a file", "from");
   to_text.set(p.to);
   if(to_text.last_char() == '/') {
      while(to_text.length() > 1 && to_text.last_char() == '/')
         to_text.truncate(to_text.length() - 1);
      fs_join(to_text, from_leaf, to_text);
   }
   xstring to_parent, to_leaf;
   fs_split(to_text, to_parent, to_leaf);
   if(!fs_name_is_operable(to_leaf, true))
      return api_bad_arg("to does not name a file", "to");

   Ref<FsBackend> backend;
   xstring from_resolved, to_resolved;
   st = MakeBackend(session_id, p.from, "from", backend, opt);
   if(!st.ok())
      return st;
   const bool local = backend->IsLocal();
   if(local) {
      LocalFacts facts;
      facts.Load(*backend);
      st = facts.Check(p.from, "from");
      if(st.ok())
         st = backend->Resolve(p.from, false, &from_resolved);
      if(st.ok())
         st = backend->Resolve(to_text, false, &to_resolved);
      if(st.ok())
         st = facts.Check(from_resolved, "from");
      if(st.ok())
         st = check_not_a_root(policy, from_resolved, "from");
      if(!st.ok())
         return st;
   } else {
      st = check_remote_operand(p.from, "from", true);
      if(st.ok())
         st = check_remote_operand(to_text, "to", true);
      if(st.ok())
         st = backend->Resolve(p.from, false, &from_resolved);
      if(st.ok())
         st = backend->Resolve(to_text, false, &to_resolved);
      if(!st.ok())
         return st;
   }

   const bool validate_only = opt && opt->validate_only;
   st = validate_only ? ApiStatus::Ok() : CheckRoom();
   if(!st.ok())
      return st;
   xstring id;
   NextId(id);
   FsMutateOperation *op = new FsMutateOperation(backend.borrow(), LFTP_API_FS_MV, id, session_id, lim,
                                                 &context_bytes, context_cap);
   FsMutation m;
   m.kind = FsMutation::RENAME;
   m.path.set(from_resolved);
   m.path2.set(to_resolved);
   FsMutateItem *it = op->Append(m);
   it->label.set(p.from);
   it->field.set("from");
   it->typed.set(p.from);
   it->protect = true;
   it->overwrite = p.overwrite != 0;
   it->target_absent = true;
   st = op->Begin();
   if(!st.ok() || validate_only) {
      delete op;
      return st;
   }
   op->SetOwned(opt && opt->owned);
   next_id++;
   ops.append(op);
   if(out)
      *out = op->Info();
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::StartLn(const char *session_id, const lftp_api_fs_ln_params_t &p, ApiFsOperation *out,
                                     const FsStartOptions *opt)
{
   xstring_c sid_copy;
   sid_copy.set(api_nz(session_id));
   session_id = sid_copy.get();
   if(out)
      *out = ApiFsOperation();
   if(!api_has(session_id))
      return api_bad_arg("session id is required", "session_id");
   lftp_api_fs_limits_t asked;
   memset(&asked, 0, sizeof(asked));
   asked.timeout_ms = p.timeout_ms;
   FsLimits lim;
   ApiStatus st = fs_resolve_limits(asked, &lim);
   if(!st.ok())
      return st;
   if(!api_has(p.target))
      return api_bad_arg("target is required", "target");
   if(!api_has(p.link_path))
      return api_bad_arg("link_path is required", "link_path");
   st = fs_check_operand(p.target, true, "target");
   if(st.ok())
      st = fs_check_operand(p.link_path, true, "link_path");
   if(!st.ok())
      return st;
   xstring link_parent, link_leaf;
   fs_split(p.link_path, link_parent, link_leaf);
   if(!fs_name_is_operable(link_leaf, true))
      return api_bad_arg("link_path does not name a file", "link_path");

   const bool symbolic = p.symbolic != 0;
   Ref<FsBackend> backend;
   xstring target_resolved, link_resolved;
   st = MakeBackend(session_id, p.link_path, "link_path", backend, opt);
   if(!st.ok())
      return st;
   const bool local = backend->IsLocal();
   if(!local && is_http_proto(backend->Protocol()))
      return not_supported("ln");
   if(local) {
      st = backend->Resolve(p.link_path, false, &link_resolved);
      if(!st.ok())
         return st;
      if(symbolic) {
         // Text that a later reader resolves from the link's directory: it may not
         // leave the allowed directories.
         if(p.target[0] == '/') {
            st = policy.ValidateLocalPath(p.target);
         } else if(fs_has_dotdot_component(p.target)) {
            st = ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "a symbolic link may not point out of its directory",
                                  "target");
         }
         target_resolved.set(p.target);
      } else {
         st = backend->Resolve(p.target, false, &target_resolved);
      }
      if(!st.ok())
         return st;
   } else {
      // FTP sends both names in one line, separated by a space.
      if(!strncmp(backend->Protocol(), "ftp", 3) && (strchr(p.target, ' ') || strchr(p.link_path, ' ')))
         return api_bad_arg("a name with a space cannot be linked over FTP", "target");
      st = check_remote_operand(p.link_path, "link_path", true);
      if(st.ok())
         st = backend->Resolve(p.link_path, false, &link_resolved);
      if(st.ok())
         st = symbolic ? fs_check_operand(p.target, false, "target") : check_remote_operand(p.target, "target", true);
      if(st.ok() && symbolic && p.target[0] == '~')
         st = api_bad_arg("a target that starts with '~' is not accepted here: write ./~name", "target");
      if(st.ok())
         st = symbolic ? ApiStatus::Ok() : backend->Resolve(p.target, false, &target_resolved);
      if(!st.ok())
         return st;
      if(symbolic)
         target_resolved.set(p.target);
   }

   const bool validate_only = opt && opt->validate_only;
   st = validate_only ? ApiStatus::Ok() : CheckRoom();
   if(!st.ok())
      return st;
   xstring id;
   NextId(id);
   FsMutateOperation *op = new FsMutateOperation(backend.borrow(), LFTP_API_FS_LN, id, session_id, lim,
                                                 &context_bytes, context_cap);
   FsMutation m;
   m.kind = symbolic ? FsMutation::SYM_LINK : FsMutation::HARD_LINK;
   m.path.set(target_resolved);
   m.path2.set(link_resolved);
   FsMutateItem *it = op->Append(m);
   it->label.set(p.link_path);
   it->field.set("link_path");
   it->target_absent = true;
   st = op->Begin();
   if(!st.ok() || validate_only) {
      delete op;
      return st;
   }
   op->SetOwned(opt && opt->owned);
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

ApiStatus FilesystemService::GetItemErrors(const char *op_id, xarray_p<ApiFsItemError> &out, int first) const
{
   out.truncate();
   if(!api_has(op_id))
      return api_bad_arg("operation id is required", "op_id");
   if(first < 0)
      return api_bad_arg("first is negative", "first");
   FsOperation *op = FindOp(op_id);
   if(!op)
      return ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such operation", "op_id");
   for(int i = first; i < op->ItemErrorCount(); i++) {
      const ApiFsItemError *src = op->ItemErrorAt(i);
      ApiFsItemError *copy = new ApiFsItemError;
      if(!op->IsOwned())
         copy->path.set(api_nz(src->path.get()));
      else if(!sessions.RedactForSession(op->SessionId(), api_nz(src->path.get()), copy->path).ok())
         copy->path.set("***");   // the session is gone: its password cannot be looked for
      copy->code = src->code;
      copy->message.set(api_nz(src->message.get()));
      copy->sys_errno = src->sys_errno;
      out.append(copy);
   }
   return ApiStatus::Ok();
}

void FilesystemService::BeforeIdentityChange(const char *session_id)
{
   for(int i = 0; i < ops.count(); i++) {
      FsOperation *op = ops[i].get_non_const();
      if(!op->IsOwned() || strcmp(op->SessionId(), session_id) != 0)
         continue;   // a caller's own operation gives its paths as they are
      for(int k = 0; k < op->ItemErrorCount(); k++) {
         ApiFsItemError *e = op->MutableItemError(k);
         xstring_c masked;
         if(!sessions.RedactForSession(session_id, api_nz(e->path.get()), masked).ok())
            masked.set("***");
         e->path.set(masked.get());
      }
   }
}

FsOperation *FilesystemService::LookUp(const char *op_id, ApiStatus *st) const
{
   FsOperation *op = FindOp(op_id);
   if(!api_has(op_id))
      *st = api_bad_arg("operation id is required", "op_id");
   else if(!op)
      *st = ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such operation", "op_id");
   return op;
}

static ApiStatus wrong_owner(bool owner)
{
   return ApiStatus::Error(LFTP_API_ERR_CONFLICT,
                           owner ? "operation does not belong to a job" : "operation belongs to a job", "op_id");
}

ApiStatus FilesystemService::CancelAs(const char *op_id, bool owner)
{
   ApiStatus st;
   FsOperation *op = LookUp(op_id, &st);
   if(!op)
      return st;
   if(op->IsOwned() != owner)
      return wrong_owner(owner);
   if(!op->IsRunning())
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "operation has already ended", "op_id");
   op->Cancel();
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::ReleaseAs(const char *op_id, bool owner)
{
   ApiStatus st;
   FsOperation *op = LookUp(op_id, &st);
   if(!op)
      return st;
   if(op->IsOwned() != owner)
      return wrong_owner(owner);
   if(op->IsRunning())
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "operation is still running: cancel it first", "op_id");
   for(int i = 0; i < ops.count(); i++) {
      if(ops[i].get() == op) {
         ops.remove(i);
         break;
      }
   }
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::CancelOperation(const char *op_id)
{
   return CancelAs(op_id, false);
}

ApiStatus FilesystemService::CancelOwnedOperation(const char *op_id)
{
   return CancelAs(op_id, true);
}

ApiStatus FilesystemService::ReleaseOperation(const char *op_id)
{
   return ReleaseAs(op_id, false);
}

ApiStatus FilesystemService::ReleaseOwnedOperation(const char *op_id)
{
   return ReleaseAs(op_id, true);
}

ApiStatus FilesystemService::PauseOperation(const char *op_id)
{
   ApiStatus st;
   FsOperation *op = LookUp(op_id, &st);
   if(!op)
      return st;
   if(!op->IsRunning())
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "operation has already ended", "op_id");
   if(op->IsPaused())
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "operation is paused already", "op_id");
   op->Pause(fs_monotonic_ms());
   return ApiStatus::Ok();
}

ApiStatus FilesystemService::ResumeOperation(const char *op_id)
{
   ApiStatus st;
   FsOperation *op = LookUp(op_id, &st);
   if(!op)
      return st;
   if(!op->IsPaused())
      return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "operation is not paused", "op_id");
   if(RunningCount() >= max_running_ops)
      return ApiStatus::Error(LFTP_API_ERR_RATE_LIMITED, "too many running operations", "op_id");
   op->Resume(fs_monotonic_ms());
   return ApiStatus::Ok();
}

bool FilesystemService::IsPaused(const char *op_id) const
{
   const FsOperation *op = FindOp(op_id);
   return op && op->IsPaused();
}

long long FilesystemService::NextDeadlineMs() const
{
   long long next = -1;
   for(int i = 0; i < ops.count(); i++) {
      const long long at = ops[i]->Deadline();
      if(at >= 0 && (next < 0 || at < next))
         next = at;
   }
   return next;
}

int FilesystemService::StepWaitMs() const
{
   int wait = -1;
   for(int i = 0; i < ops.count(); i++) {
      if(!ops[i]->IsRunning() || ops[i]->IsPaused())
         continue;
      if(ops[i]->IsLocal())
         return 0;
      wait = 10;
   }
   return wait;
}

const FileAccess *FilesystemService::AccessAt(int i, const char **session_id) const
{
   if(i < workers.count()) {
      *session_id = workers[i]->session_id;
      return workers[i]->fa.get();
   }
   const FsOperation *op = ops[i - workers.count()].get();
   *session_id = op->SessionId();
   return op->Access();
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
