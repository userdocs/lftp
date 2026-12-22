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
#include <time.h>
#include "api/FsOperation.h"
#include "api/ApiText.h"
#include "api/FsPath.h"

namespace lftp_api {

// Largest limits a caller may ask for, and the defaults for 0 (design D5).
static const long max_entries_default = 10000;
static const long max_entries_max = 1000000;
static const long depth_cap_default = 64;
static const long depth_cap_max = 256;
static const long long result_bytes_default = 16LL * 1024 * 1024;
static const long long result_bytes_max = 64LL * 1024 * 1024;
static const long timeout_ms_default = 300000;
static const long timeout_ms_max = 86400000;
// Stored item errors; the failures are counted beyond it.
static const int max_item_errors = 1000;
// Local directory entries converted or inspected in one tick.
static const int entries_per_tick = 256;

long long fs_monotonic_ms()
{
   struct timespec ts;
   if(clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
      return 0;
   return static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

static ApiStatus bad_limit(const char *field)
{
   return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "limit is negative or above the maximum", field);
}

ApiStatus fs_resolve_limits(const lftp_api_fs_limits_t &asked, FsLimits *out)
{
   if(asked.max_entries < 0 || asked.max_entries > max_entries_max)
      return bad_limit("limits.max_entries");
   if(asked.depth_cap < 0 || asked.depth_cap > depth_cap_max)
      return bad_limit("limits.depth_cap");
   if(asked.max_result_bytes < 0 || asked.max_result_bytes > result_bytes_max)
      return bad_limit("limits.max_result_bytes");
   if(asked.timeout_ms < 0 || asked.timeout_ms > timeout_ms_max)
      return bad_limit("limits.timeout_ms");
   out->max_entries = asked.max_entries ? asked.max_entries : max_entries_default;
   out->depth_cap = asked.depth_cap ? asked.depth_cap : depth_cap_default;
   out->max_result_bytes = asked.max_result_bytes ? asked.max_result_bytes : result_bytes_default;
   out->timeout_ms = asked.timeout_ms ? asked.timeout_ms : timeout_ms_default;
   return ApiStatus::Ok();
}

static long long text_bytes(const xstring_c &s)
{
   return s.get() ? static_cast<long long>(strlen(s.get())) + 1 : 0;
}

static long long entry_bytes(const ApiFsEntry &e)
{
   return static_cast<long long>(sizeof(ApiFsEntry)) + text_bytes(e.name) + text_bytes(e.path)
        + text_bytes(e.user) + text_bytes(e.group) + text_bytes(e.link_target);
}

static long long item_error_bytes(const ApiFsItemError &e)
{
   return static_cast<long long>(sizeof(ApiFsItemError)) + text_bytes(e.path) + text_bytes(e.message);
}

// ---------------------------------------------------------------------------
// FsOperation
// ---------------------------------------------------------------------------

FsOperation::FsOperation(FsBackend *be, lftp_api_fs_op_kind_t kind, const char *op_id, const char *session_id,
                         const FsLimits &lim, long long *ctx_bytes, long long ctx_cap)
   : backend(be), limits(lim), result_bytes(0), held_bytes(0), context_bytes(ctx_bytes), context_cap(ctx_cap),
     deadline_ms(fs_monotonic_ms() + lim.timeout_ms), owned(false), paused(false), left_ms(-1)
{
   rec.op_id.set(op_id);
   rec.session_id.set(session_id);
   rec.kind = kind;
   rec.state = LFTP_API_FS_RUNNING;
}

FsOperation::~FsOperation()
{
   Close();
   *context_bytes -= result_bytes + held_bytes;
}

// Aborts and frees the backend. Whatever it held is gone.
void FsOperation::Close()
{
   if(backend.get()) {
      backend->Abort();
      backend.unset();
   }
}

bool FsOperation::Charge(long long bytes)
{
   if(bytes < 0 || result_bytes + bytes > limits.max_result_bytes)
      return false;
   if(*context_bytes + bytes > context_cap)
      return false;
   result_bytes += bytes;
   *context_bytes += bytes;
   return true;
}

void FsOperation::Uncharge(long long bytes)
{
   if(bytes > result_bytes)
      bytes = result_bytes;
   if(bytes <= 0)
      return;
   result_bytes -= bytes;
   *context_bytes -= bytes;
}

bool FsOperation::HoldBytes(long long bytes)
{
   if(bytes < 0 || *context_bytes + bytes > context_cap)
      return false;
   held_bytes += bytes;
   *context_bytes += bytes;
   return true;
}

void FsOperation::ReleaseHeld(long long bytes)
{
   if(bytes > held_bytes)
      bytes = held_bytes;
   held_bytes -= bytes;
   *context_bytes -= bytes;
}

long long FsOperation::BudgetLeft() const
{
   long long left = limits.max_result_bytes - result_bytes;
   if(context_cap - *context_bytes < left)
      left = context_cap - *context_bytes;
   return left < 1 ? 1 : left;
}

bool FsOperation::AddEntry(ApiFsEntry *e)
{
   if(entries.count() >= limits.max_entries) {
      rec.truncated |= LFTP_API_FS_TRUNC_ENTRIES;
      delete e;
      return false;
   }
   if(!Charge(entry_bytes(*e))) {
      rec.truncated |= LFTP_API_FS_TRUNC_MEMORY;
      delete e;
      return false;
   }
   entries.append(e);
   rec.entry_count = entries.count();
   return true;
}

void FsOperation::AddItemError(const char *path, const ApiStatus &st)
{
   rec.items_failed++;
   if(item_errors.count() >= max_item_errors)
      return;
   ApiFsItemError *e = new ApiFsItemError;
   e->path.set(api_nz(path));
   e->code = st.code;
   e->sys_errno = st.sys_errno;
   api_redact_error_text(st.message.get() ? st.message.get() : lftp_api_err_name(st.code), 0, e->message);
   if(!Charge(item_error_bytes(*e))) {
      delete e;   // counted above, not stored
      rec.truncated |= LFTP_API_FS_TRUNC_MEMORY;
      return;
   }
   item_errors.append(e);
}

void FsOperation::Finish(const ApiStatus &st)
{
   if(!IsRunning())
      return;
   FileAccess *fa = backend.get() ? backend->TakeAccess() : 0;
   if(fa)
      worker = fa;
   backend.unset();
   if(st.ok()) {
      rec.state = LFTP_API_FS_DONE;
      rec.error_code = LFTP_API_OK;
      rec.error_message.set("");
   } else {
      rec.state = LFTP_API_FS_FAILED;
      rec.error_code = st.code;
      api_redact_error_text(st.message.get() ? st.message.get() : lftp_api_err_name(st.code), 0, rec.error_message);
      OnFailed();
   }
}

void FsOperation::Cancel()
{
   if(!IsRunning())
      return;
   Close();
   worker.unset();
   DropPendingWork();
   rec.state = LFTP_API_FS_CANCELLED;
}

void FsOperation::Pause(long long now_ms)
{
   paused = true;
   UpdateClock(now_ms);
}

void FsOperation::Resume(long long now_ms)
{
   paused = false;
   if(left_ms >= 0)
      deadline_ms = now_ms + left_ms;
   left_ms = -1;
}

void FsOperation::UpdateClock(long long now_ms)
{
   if(!IsPaused())
      return;
   if(Backend()->Busy()) {
      if(left_ms >= 0) {
         deadline_ms = now_ms + left_ms;
         left_ms = -1;
      }
   } else if(left_ms < 0 && now_ms < deadline_ms) {
      // one whose time is up already is left for CheckTimeout() to end
      left_ms = deadline_ms - now_ms;
   }
}

bool FsOperation::CheckTimeout(long long now_ms)
{
   if(!IsRunning() || left_ms >= 0 || now_ms < deadline_ms)
      return false;
   Close();
   worker.unset();
   DropPendingWork();
   rec.state = LFTP_API_FS_FAILED;
   rec.error_code = LFTP_API_ERR_TIMEOUT;
   rec.error_message.set("operation timed out");   // no OnFailed(): a timeout keeps the results so far
   return true;
}

FileAccess *FsOperation::TakeWorker()
{
   return worker.borrow();
}

// ---------------------------------------------------------------------------
// FsListOperation
// ---------------------------------------------------------------------------

FsListOperation::FsListOperation(FsBackend *be, const char *op_id, const char *session_id, const FsLimits &lim,
                                 long long *ctx_bytes, long long ctx_cap)
   : FsOperation(be, LFTP_API_FS_LIST, op_id, session_id, lim, ctx_bytes, ctx_cap),
     phase(LISTING), itself(false), refresh(false), entry_is_start(false), next_info(0), next_inspect(0),
     inspect_started(false)
{
}

ApiStatus FsListOperation::Begin(const char *operand, const char *resolved_path, bool itself_only,
                                 bool refresh_cache, bool exact)
{
   xstring typed;
   typed.set(api_nz(operand));
   while(typed.length() > 1 && typed.last_char() == '/')
      typed.truncate(typed.length() - 1);
   base.set(typed.get());
   resolved.set(resolved_path);
   itself = itself_only;
   refresh = refresh_cache;
   // A remote backend asks the server for each missing bit of every entry (one
   // request per file), so only `exact` asks for anything. Without it nothing is
   // requested: a file the parent's listing hides is still found by core's
   // single-file fallback, which needs at least one bit and takes the date.
   unsigned need = exact ? static_cast<unsigned>(FileInfo::ALL_INFO) : 0u;
   // A directory is read no further than this operation could keep.
   Backend()->SetScanLimit(Limits().max_entries, BudgetLeft(), static_cast<long long>(sizeof(ApiFsEntry)));
   return Backend()->StartList(resolved_path, itself, refresh, need);
}

// The operand that names an entry. The directory's own entry (itself, or a file
// given as the path) is named by the typed path.
void FsListOperation::EntryPath(const char *name, bool operable, xstring &out) const
{
   if(!operable) {
      out.set("");
   } else if(entry_is_start) {
      out.set(base.length() > 0 ? base.get() : ".");
   } else {
      fs_join(base, name, out);
   }
}

lftp_api_fs_type_t fs_entry_type(const FileInfo &fi, bool local)
{
   // A FIFO, socket or device of a remote listing; an UNKNOWN type stays so.
   if(fi.special && !fi.Has(FileInfo::TYPE))
      return LFTP_API_FS_TYPE_OTHER;
   if(fi.Has(FileInfo::TYPE)) {
      switch(fi.filetype) {
      case FileInfo::NORMAL:
         return LFTP_API_FS_TYPE_FILE;
      case FileInfo::DIRECTORY:
         return LFTP_API_FS_TYPE_DIRECTORY;
      case FileInfo::SYMLINK:
         return LFTP_API_FS_TYPE_SYMLINK;
      case FileInfo::REDIRECT:
         return LFTP_API_FS_TYPE_REDIRECT;
      case FileInfo::UNKNOWN:
      default:
         return LFTP_API_FS_TYPE_UNKNOWN;
      }
   }
   // The local lister gives no type to a FIFO, a socket or a device.
   if(fi.Has(FileInfo::MODE) && local)
      return LFTP_API_FS_TYPE_OTHER;
   return LFTP_API_FS_TYPE_UNKNOWN;
}

void fs_fill_entry(ApiFsEntry *e, const FileInfo &fi, bool local)
{
   e->name.set(fi.name.get());
   e->type = fs_entry_type(fi, local);
   if(fi.Has(FileInfo::SIZE) && fi.size >= 0) {
      e->has_size = true;
      e->size = fi.size;
   }
   if(fi.Has(FileInfo::DATE) && fi.date.ts != NO_DATE && fi.date.ts != NO_DATE_YET) {
      e->has_mtime = true;
      e->mtime = fi.date.ts;
      e->mtime_precision = fi.date.ts_prec;
   }
   if(fi.Has(FileInfo::MODE)) {
      e->has_mode = true;
      e->mode = static_cast<unsigned>(fi.mode & 07777);
   }
   e->user.set(api_nz(fi.user));
   e->group.set(api_nz(fi.group));
   e->nlinks = fi.Has(FileInfo::NLINKS) ? fi.nlinks : 0;
   if(e->type == LFTP_API_FS_TYPE_SYMLINK) {
      e->link_target.set(api_nz(fi.symlink));
   } else if(e->type == LFTP_API_FS_TYPE_REDIRECT) {
      xstring red;
      ApiPolicy::RedactEmbeddedUrls(api_nz(fi.symlink), red);
      e->link_target.set(red.get() ? red.get() : "");
   }
}

void FsListOperation::FillEntry(ApiFsEntry *e, FileInfo *fi) const
{
   fs_fill_entry(e, *fi, Backend()->IsLocal());
}

void FsListOperation::DropPendingWork()
{
   set.unset();
   to_inspect.truncate();
   phase = FINISHED;
}

void FsListOperation::Tick()
{
   switch(phase) {
   case LISTING: {
      ApiStatus err;
      fs_poll_t r = Backend()->Poll(&err);
      if(r == FS_PENDING)
         return;
      if(r == FS_FAILED) {
         phase = FINISHED;
         Finish(err);
         return;
      }
      bool was_directory = false;
      // Asked now, not compared with a limit later: what the operation may keep can
      // have grown since the scan began (another operation released its results).
      bool cut_by_bytes = false;
      if(Backend()->ScanWasCut(&cut_by_bytes))
         Record().truncated |= cut_by_bytes ? LFTP_API_FS_TRUNC_MEMORY : LFTP_API_FS_TRUNC_ENTRIES;
      set = Backend()->TakeList(&was_directory);
      if(!set.get()) {
         phase = FINISHED;
         Finish(ApiStatus::Error(LFTP_API_ERR_INTERNAL, "the listing has no result"));
         return;
      }
      entry_is_start = itself || !was_directory;
      set->Sort(FileSet::BYNAME);
      phase = CONVERTING;
      return;
   }
   case CONVERTING:
      Convert();
      return;
   case INSPECTING:
      Inspect();
      return;
   case FINISHED:
   default:
      return;
   }
}

void FsListOperation::Convert()
{
   const int total = set->count();
   bool full = false;
   for(int n = 0; n < entries_per_tick && next_info < total; n++) {
      FileInfo *fi = (*set)[next_info++];
      // The entry of `itself` is the start path: whatever it is called ("/" or
      // "."), it is named by the operand as typed.
      if(!itself && (!strcmp(fi->name, ".") || !strcmp(fi->name, "..")))
         continue;
      ApiFsEntry *e = new ApiFsEntry;
      FillEntry(e, fi);
      e->operable = itself || fs_name_is_operable(fi->name, Backend()->IsLocal());
      xstring path;
      EntryPath(fi->name, e->operable, path);
      e->path.set(path.get());
      e->depth = 0;
      // Neither type nor mode: the local lister could not inspect the entry.
      const bool unknown = !entry_is_start && Backend()->IsLocal() && e->operable
                        && !fi->Has(FileInfo::TYPE) && !fi->Has(FileInfo::MODE);
      if(!AddEntry(e)) {
         full = true;
         break;
      }
      if(unknown)
         to_inspect.append(EntryCount() - 1);
   }
   if(full || next_info >= total) {
      set.unset();
      phase = INSPECTING;
      if(to_inspect.count() == 0)
         Inspect();   // nothing to look into: the operation ends in this tick
   }
}

// Why could the entry not be inspected? The same call that failed, on that one
// path. Takes at most 256 entries per tick.
void FsListOperation::Inspect()
{
   for(int n = 0; n < entries_per_tick && next_inspect < to_inspect.count(); n++) {
      ApiFsEntry *e = MutableEntry(to_inspect[next_inspect]);
      if(!inspect_started) {
         xstring child;
         fs_join(resolved, e->name, child);
         ApiStatus st = Backend()->StartList(child, true, false, 0);
         if(!st.ok()) {
            AddItemError(e->path, st);
            next_inspect++;
            continue;
         }
         inspect_started = true;
      }
      ApiStatus err;
      fs_poll_t r = Backend()->Poll(&err);
      if(r == FS_PENDING)
         return;
      inspect_started = false;
      next_inspect++;
      if(r == FS_FAILED) {
         AddItemError(e->path, err);
         continue;
      }
      // It can be read now (it changed since the listing): use what it says.
      bool was_directory = false;
      Ref<FileSet> one(Backend()->TakeList(&was_directory));
      if(one.get() && one->count() == 1) {
         ApiFsEntry fresh;
         FillEntry(&fresh, (*one)[0]);
         // The text may be longer than what was listed: it is charged first, and
         // when it does not fit the entry stays as it was.
         const long long grown = text_bytes(fresh.user) + text_bytes(fresh.group) + text_bytes(fresh.link_target)
                               - text_bytes(e->user) - text_bytes(e->group) - text_bytes(e->link_target);
         if(grown > 0 && !Charge(grown)) {
            Record().truncated |= LFTP_API_FS_TRUNC_MEMORY;
            continue;
         }
         e->type = fresh.type;
         e->has_size = fresh.has_size;
         e->size = fresh.size;
         e->has_mtime = fresh.has_mtime;
         e->mtime = fresh.mtime;
         e->mtime_precision = fresh.mtime_precision;
         e->has_mode = fresh.has_mode;
         e->mode = fresh.mode;
         e->user.set(api_nz(fresh.user.get()));
         e->group.set(api_nz(fresh.group.get()));
         e->nlinks = fresh.nlinks;
         e->link_target.set(api_nz(fresh.link_target.get()));
      }
   }
   if(next_inspect >= to_inspect.count()) {
      phase = FINISHED;
      Record().items_ok = EntryCount() - Record().items_failed;
      Finish(ApiStatus::Ok());
   }
}

// ---------------------------------------------------------------------------
// FsCatOperation
// ---------------------------------------------------------------------------

// Bytes read from the backend in one call, and in one tick (design D2).
static const int cat_chunk_bytes = 16384;
static const long long cat_tick_bytes = 65536;

FsCatOperation::FsCatOperation(FsBackend *be, const char *op_id, const char *session_id, const FsLimits &lim,
                               long long *ctx_bytes, long long ctx_cap, long long max_bytes_to_hold, bool truncate_ok)
   : FsOperation(be, LFTP_API_FS_CAT, op_id, session_id, lim, ctx_bytes, ctx_cap),
     phase(OPENING), max_bytes(max_bytes_to_hold), allow_truncate(truncate_ok), data(new xstring), reserved(0)
{
}

ApiStatus FsCatOperation::Begin(const char *resolved_path, long long offset)
{
   return Backend()->StartRead(resolved_path, offset);
}

void FsCatOperation::DropData()
{
   Uncharge(static_cast<long long>(data.get() ? data->length() : 0));
   data.unset();   // freed, not just emptied: nothing stays to be read
   Record().byte_count = 0;
}

void FsCatOperation::Fail(const ApiStatus &st)
{
   Finish(st);   // OnFailed() drops the data
}

void FsCatOperation::Over(int flag, const char *why)
{
   if(!allow_truncate) {
      Fail(ApiStatus::Error(LFTP_API_ERR_PAYLOAD_TOO_LARGE, why, "max_bytes"));
      return;
   }
   Record().truncated |= flag;
   Finish(ApiStatus::Ok());
}

void FsCatOperation::Tick()
{
   FsBackend *be = Backend();
   if(!be)
      return;
   ApiStatus err;
   if(phase == OPENING) {
      fs_poll_t r = be->Poll(&err);
      if(r == FS_PENDING)
         return;
      if(r == FS_FAILED) {
         Fail(err);
         return;
      }
      phase = READING;
   }
   char buf[cat_chunk_bytes];
   long long budget = cat_tick_bytes;
   while(budget > 0) {
      const long long kept = static_cast<long long>(data->length());
      // At the limit one more byte tells "exactly max_bytes" from "longer".
      const bool probing = kept >= max_bytes;
      int want = cat_chunk_bytes;
      if(probing)
         want = 1;
      else if(max_bytes - kept < want)
         want = static_cast<int>(max_bytes - kept);
      bool eof = false;
      int n = be->Read(buf, want, &eof);
      if(n < 0) {
         if(be->Poll(&err) != FS_FAILED)
            err = ApiStatus::Error(LFTP_API_ERR_INTERNAL, "read failed");
         Fail(err);
         return;
      }
      if(n == 0) {
         if(eof)
            Finish(ApiStatus::Ok());
         return;
      }
      budget -= n;
      if(probing) {
         Over(LFTP_API_FS_TRUNC_BYTES, "the file is longer than max_bytes");
         return;
      }
      if(!Charge(n)) {
         Over(LFTP_API_FS_TRUNC_MEMORY, "the file does not fit in the result memory");
         return;
      }
      if(data->length() + static_cast<size_t>(n) > reserved) {
         // room for what is coming, by doubling: xstring itself grows by 32 bytes
         reserved = reserved * 2 > data->length() + static_cast<size_t>(n) ? reserved * 2
                                                                           : data->length() + static_cast<size_t>(n);
         if(reserved < 65536)
            reserved = 65536;
         if(reserved > static_cast<size_t>(max_bytes))
            reserved = static_cast<size_t>(max_bytes);
         data->get_space(reserved);
      }
      data->append(buf, static_cast<size_t>(n));
      Record().byte_count = static_cast<long long>(data->length());
   }
}

void FsCatOperation::CopyData(long long offset, long long max, xstring *out) const
{
   out->set("");
   if(!data.get() || offset < 0 || offset >= static_cast<long long>(data->length()))
      return;
   long long avail = static_cast<long long>(data->length()) - offset;
   if(max > 0 && max < avail)
      avail = max;
   out->append(data->get() + offset, static_cast<size_t>(avail));
}

} // namespace lftp_api
