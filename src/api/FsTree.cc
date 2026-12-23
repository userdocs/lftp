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
#include <fnmatch.h>
#include <string.h>
#include "api/FsTree.h"
#include "api/ApiText.h"
#include "api/FsPath.h"

namespace lftp_api {

// Entries handled in one Poll(): keeps one walk from starving the event loop.
static const int entries_per_poll = 256;

void fs_copy_node(FsScanNode &dst, const FsScanNode &src)
{
   dst.path.set(api_nz(src.path.get()));
   dst.resolved.set(api_nz(src.resolved.get()));
   dst.type = src.type;
   dst.operable = src.operable;
   dst.has_mode = src.has_mode;
   dst.mode = src.mode;
   dst.depth = src.depth;
   dst.holder_path.set(api_nz(src.holder_path.get()));
   dst.holder_resolved.set(api_nz(src.holder_resolved.get()));
   dst.raw_name.set(api_nz(src.raw_name.get()));
}

// ---------------------------------------------------------------------------
// Listings
// ---------------------------------------------------------------------------

ApiStatus fs_check_listing(const char *protocol, const FileSet &set, bool strict)
{
   if(strcmp(api_nz(protocol), "fish") != 0)
      return ApiStatus::Ok();
   for(int i = 0; i < set.count(); i++) {
      const char *n = set[i]->name;
      while(!strict && n && *n == ' ')
         n++;
      if(n && !strcmp(n, "."))
         return ApiStatus::Ok();
   }
   return ApiStatus::Error(LFTP_API_ERR_REMOTE_PROTOCOL, "the server did not list the directory", "path");
}

// ---------------------------------------------------------------------------
// Patterns
// ---------------------------------------------------------------------------

static bool has_wildcard(const char *comp)
{
   for(const char *p = comp; *p; p++) {
      if(*p == '\\' && p[1]) {
         p++;
      } else if(*p == '*' || *p == '?' || *p == '[') {
         return true;
      }
   }
   return false;
}

// The quoting of a component without wildcards. A backslash makes the next
// character literal, whatever it is, exactly as fnmatch() reads it and as
// has_wildcard() skips it; a backslash at the end of the component is itself.
static void unquote_wildcards(const char *comp, xstring &out)
{
   out.set("");
   for(const char *p = comp; *p; p++) {
      if(*p == '\\' && p[1])
         p++;
      out.append(*p);
   }
}

void fs_glob_split(const char *pattern, xstring &base, xstring &rest, bool *dirs_only)
{
   const char *s = api_nz(pattern);
   const size_t n = strlen(s);
   base.set("");
   rest.set("");
   if(dirs_only)
      *dirs_only = n > 1 && s[n - 1] == '/';
   if(s[0] == '/')
      base.set("/");
   bool wild = false;
   const char *p = s;
   while(*p) {
      while(*p == '/')
         p++;
      if(!*p)
         break;
      const char *end = strchr(p, '/');
      const size_t len = end ? static_cast<size_t>(end - p) : strlen(p);
      xstring comp;
      comp.nset(p, static_cast<int>(len));
      p += len;
      if(!wild && has_wildcard(comp))
         wild = true;
      if(wild) {
         if(rest.length() > 0)
            rest.append('/');
         rest.append(comp);
      } else {
         xstring plain;
         unquote_wildcards(comp, plain);
         if(base.length() > 0 && !base.ends_with("/"))
            base.append('/');
         base.append(plain);
      }
   }
   // "\~" is a name. Without its quoting it would be read as the home directory, so it
   // gets "./" in front, before the base is checked or resolved.
   if(s[0] == '\\' && s[1] == '~' && base.length() > 0) {
      xstring named;
      named.set("./");
      named.append(base);
      base.set(named);
   }
}

// ---------------------------------------------------------------------------
// FsTreeScan
// ---------------------------------------------------------------------------

FsTreeScan::FsTreeScan(FsBackend &be, FsScanSink &snk, long max_depth_value, bool refresh_cache)
   : backend(be), sink(snk), max_depth(max_depth_value), depth_cap(64), max_entries(10000),
     entry_overhead(0), need(0), strict_listing(false), refresh(refresh_cache), pattern_mode(false), phase(IDLE), scanned(0),
     cut(false), stopped(false), entries_cut(false), memory_cut(false), depth_cut(false),
     failed_seen(false), entry_problem(false), depth_limited(false), ready(false), aborted(false),
     start_started(false), glob_type(LFTP_API_FS_GLOB_ANY), inspecting(false)
{
}

void FsTreeScan::SetLimits(long depth_cap_value, long max_entries_value, long long entry_overhead_value)
{
   depth_cap = depth_cap_value;
   max_entries = max_entries_value;
   entry_overhead = entry_overhead_value;
}

// Gives back the memory of every held listing, and drops the levels.
void FsTreeScan::ReleaseFrames()
{
   for(int i = 0; i < stack.count(); i++) {
      Frame *f = stack[i].get_non_const();
      if(f->held > 0)
         sink.Unhold(f->held);
      f->held = 0;
   }
   stack.truncate();
   inspecting = false;
}

void FsTreeScan::Abandon()
{
   if(!ready)
      aborted = true;
   ReleaseFrames();
   phase = FINISHED;
}

void FsTreeScan::ReportFailed(const FsScanNode &node, const ApiStatus &st)
{
   failed_seen = true;
   sink.Failed(node, st);
}

ApiStatus FsTreeScan::StartTree(const char *resolved, const char *typed)
{
   if(phase != IDLE)
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "the walk was started already");
   pattern_mode = false;
   start_resolved.set(api_nz(resolved));
   start_typed.set(api_nz(typed));
   phase = START_ITSELF;
   return ApiStatus::Ok();
}

ApiStatus FsTreeScan::StartDirectory(const FsScanNode &dir)
{
   if(phase != IDLE)
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "the walk was started already");
   pattern_mode = false;
   start_resolved.set(api_nz(dir.resolved.get()));
   start_typed.set(api_nz(dir.path.get()));
   PushFrame(start_resolved, start_typed, 0, 0, true, &dir);
   stack.last().get_non_const()->node.depth = 0;
   phase = WALK;
   return ApiStatus::Ok();
}

ApiStatus FsTreeScan::StartPattern(const char *resolved_base, const char *typed_base, const char *pattern_rest,
                                   lftp_api_fs_glob_type_t type)
{
   if(phase != IDLE)
      return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "the walk was started already");
   pattern_mode = true;
   glob_type = type;
   pattern.set(api_nz(pattern_rest));
   start_resolved.set(api_nz(resolved_base));
   start_typed.set(api_nz(typed_base));
   if(pattern.length() == 0) {
      phase = START_ITSELF;   // the base itself is the one candidate
   } else {
      PushFrame(start_resolved, start_typed, 0, 0, true, 0);
      phase = WALK;
   }
   return ApiStatus::Ok();
}

void FsTreeScan::ChildPaths(const Frame &f, const char *name, xstring &resolved, xstring &typed) const
{
   fs_join(f.typed.get(), name, typed);
   // A remote "." (the session's directory) is no prefix: "./~x" would be sent for "~x" either way.
   if(!Local() && !strcmp(f.resolved.get(), "."))
      fs_join("", name, resolved);
   else
      fs_join(f.resolved.get(), name, resolved);
}

void FsTreeScan::PushFrame(const char *resolved, const char *typed, int depth, int comp_pos, bool is_start,
                           const FsScanNode *node)
{
   Frame *f = new Frame;
   f->resolved.set(api_nz(resolved));
   f->typed.set(api_nz(typed));
   f->depth = depth;
   f->comp_pos = comp_pos;
   f->is_start = is_start;
   if(node) {
      fs_copy_node(f->node, *node);
   } else {
      f->node.path.set(f->typed.get()[0] ? f->typed.get() : ".");
      f->node.resolved.set(f->resolved.get());
      f->node.type = LFTP_API_FS_TYPE_DIRECTORY;
      f->node.depth = depth;
   }
   stack.append(f);
}

void FsTreeScan::PopFrame()
{
   Frame *f = stack.last().get_non_const();
   FsScanNode dir;
   fs_copy_node(dir, f->node);
   const bool whole = f->whole;
   if(f->held > 0)
      sink.Unhold(f->held);
   f->held = 0;
   stack.chop();
   if(pattern_mode)
      return;
   if(!whole && stack.count() > 0)
      stack.last().get_non_const()->whole = false;
   sink.Leave(dir, whole);
}

// A directory that was visited and not entered is not whole, and neither is its parent.
void FsTreeScan::LeaveNotEntered(Frame &parent, const FsScanNode &dir)
{
   parent.whole = false;
   sink.Leave(dir, false);
}

// A directory is entered unless a limit forbids it. The cap is a cut; an explicit
// depth is not. After a cut nothing more is read.
bool FsTreeScan::ShouldEnter(const FsScanNode &dir)
{
   if(dir.type != LFTP_API_FS_TYPE_DIRECTORY || !dir.operable || cut)
      return false;
   if(max_depth >= 0 && dir.depth >= max_depth) {
      depth_limited = true;
      return false;
   }
   if(dir.depth >= depth_cap) {
      depth_cut = true;
      return false;
   }
   return true;
}

fs_poll_t FsTreeScan::Poll(ApiStatus *error)
{
   const fs_poll_t r = PollInner(error);
   if(r == FS_READY)
      ready = true;
   return r;
}

fs_poll_t FsTreeScan::PollInner(ApiStatus *error)
{
   if(error)
      *error = ApiStatus::Ok();
   ApiStatus ignored;
   ApiStatus *err = error ? error : &ignored;
   switch(phase) {
   case IDLE:
      *err = ApiStatus::Error(LFTP_API_ERR_INTERNAL, "the walk was not started");
      return FS_FAILED;
   case START_ITSELF: {
      fs_poll_t r = PollStart(err);
      if(r != FS_READY || phase != WALK)
         return r;
      return PollWalk(err);
   }
   case WALK:
      return PollWalk(err);
   case FINISHED:
   default:
      return FS_READY;
   }
}

// The start path by itself: it is reported first, and its tree follows.
fs_poll_t FsTreeScan::PollStart(ApiStatus *error)
{
   if(!start_started) {
      ApiStatus st = backend.StartList(start_resolved, true, refresh, need);
      if(!st.ok()) {
         *error = st;
         phase = FINISHED;
         return FS_FAILED;
      }
      start_started = true;
   }
   ApiStatus err;
   fs_poll_t r = backend.Poll(&err);
   if(r == FS_PENDING)
      return FS_PENDING;
   if(r == FS_FAILED) {
      phase = FINISHED;
      // A path that is not there matches nothing; any other failure is the operation's.
      if(pattern_mode && err.code == LFTP_API_ERR_NOT_FOUND)
         return FS_READY;
      *error = err;
      return FS_FAILED;
   }
   bool was_directory = false;
   Ref<FileSet> one(backend.TakeList(&was_directory));
   if(!one.get() || one->count() < 1) {
      phase = FINISHED;
      *error = ApiStatus::Error(LFTP_API_ERR_INTERNAL, "the listing of the start path has no entry");
      return FS_FAILED;
   }
   const FileInfo *fi = (*one)[0];
   FsScanNode node;
   node.path.set(start_typed.get()[0] ? start_typed.get() : ".");
   node.type = fs_entry_type(*fi, Local());
   if(node.type == LFTP_API_FS_TYPE_UNKNOWN && was_directory)
      node.type = LFTP_API_FS_TYPE_DIRECTORY;
   node.resolved.set(start_resolved.get());
   node.operable = true;
   node.has_mode = fi->Has(FileInfo::MODE);
   node.mode = node.has_mode ? static_cast<unsigned>(fi->mode & 07777) : 0;
   node.depth = 0;
   scanned = 1;
   if(pattern_mode) {
      phase = FINISHED;
      if(!TypeAllowed(*fi))
         return FS_READY;
      if(!sink.Visit(*fi, node))
         stopped = true;
      else if(node.type == LFTP_API_FS_TYPE_UNKNOWN)
         entry_problem = true;
      return FS_READY;
   }
   if(!sink.Visit(*fi, node)) {
      stopped = true;
      phase = FINISHED;
      return FS_READY;
   }
   if(node.type == LFTP_API_FS_TYPE_UNKNOWN)
      entry_problem = true;
   if(node.type == LFTP_API_FS_TYPE_DIRECTORY) {
      if(ShouldEnter(node)) {
         PushFrame(start_resolved, start_typed, 0, 0, true, &node);
         phase = WALK;
         return FS_READY;
      }
      sink.Leave(node, false);
   }
   phase = FINISHED;
   return FS_READY;
}

// Glob::add: a name is kept unless its type is known and excluded; links are kept either way.
bool FsTreeScan::TypeAllowed(const FileInfo &fi) const
{
   if(!fi.Has(FileInfo::TYPE))
      return true;
   if(glob_type == LFTP_API_FS_GLOB_DIRS && fi.filetype == FileInfo::NORMAL)
      return false;
   if(glob_type == LFTP_API_FS_GLOB_FILES && fi.filetype == FileInfo::DIRECTORY)
      return false;
   return true;
}

// Starts the listing of a directory, bounded by what the operation may still take.
bool FsTreeScan::BeginListing(Frame &f, ApiStatus *st)
{
   long left = max_entries - scanned;
   if(left < 1)
      left = 1;   // 0 would mean "no limit"; one entry more than 0 is a cut all the same
   backend.SetScanLimit(left, sink.BudgetBytes(), entry_overhead);
   if(strict_listing) {
      // A walk that changes things. Every directory it opens was named by a listing,
      // except the base of a pattern, which the client typed.
      backend.SetListForChange(!(pattern_mode && f.is_start));
   }
   *st = backend.StartList(f.resolved, false, refresh, need);
   return st->ok();
}

// Takes the finished listing into the frame; applies the entry and memory limits.
bool FsTreeScan::TakeListing(Frame &f, ApiStatus *st)
{
   // Ask the backend whether it stopped early now, not by comparing with a limit
   // read later: the memory that this operation may use can have grown since the
   // scan began, and the stop would look like a complete listing.
   bool backend_cut_bytes = false;
   const bool backend_cut = backend.ScanWasCut(&backend_cut_bytes);
   bool was_directory = false;
   Ref<FileSet> set(backend.TakeList(&was_directory));
   if(!set.get()) {
      *st = ApiStatus::Error(LFTP_API_ERR_INTERNAL, "the listing has no result");
      return false;
   }
   if(!was_directory) {
      *st = ApiStatus::Error(LFTP_API_ERR_CONFLICT, "not a directory any more", "path");
      return false;
   }
   *st = fs_check_listing(backend.Protocol(), *set, strict_listing);   // "." goes next
   if(!st->ok())
      return false;
   // Names may be missing and a link may be listed as a directory: a walk that
   // changes things does nothing with what such a listing names.
   if(strict_listing && set->HasRejectedLines()) {
      *st = ApiStatus::Error(LFTP_API_ERR_REMOTE_PROTOCOL,
         "the listing has lines which were not understood: nothing in this directory is changed", "path");
      return false;
   }
   set->ExcludeDots();
   set->Sort(FileSet::BYNAME);
   int limit = set->count();
   long left = max_entries - scanned;
   if(left < 0)
      left = 0;
   if(limit > left) {
      limit = static_cast<int>(left);
      entries_cut = true;
      cut = true;
   }
   if(backend_cut) {
      if(backend_cut_bytes)
         memory_cut = true;
      else
         entries_cut = true;
      cut = true;
   }
   const long long budget = sink.BudgetBytes();
   long long bytes = 0;
   for(int i = 0; i < limit; i++) {
      bytes += entry_overhead + 2 * (static_cast<long long>(strlen((*set)[i]->name)) + 1);
      if(bytes > budget) {
         limit = i;
         memory_cut = true;
         cut = true;
         break;
      }
   }
   // The whole set stays in memory until the frame is popped.
   long long held = 0;
   for(int i = 0; i < set->count(); i++)
      held += static_cast<long long>(sizeof(FileInfo)) + static_cast<long long>(strlen((*set)[i]->name)) + 1;
   if(!sink.Hold(held)) {
      memory_cut = true;
      cut = true;
      f.limit = 0;
      f.next = 0;
      f.listed = true;
      f.whole = false;
      return true;
   }
   f.held = held;
   if(limit < set->count() || backend_cut)
      f.whole = false;
   scanned += limit;
   f.limit = limit;
   f.next = 0;
   f.set = set.borrow();
   f.listed = true;
   return true;
}

// Handles the entry whose attributes could not be read: asks why.
fs_poll_t FsTreeScan::PollInspect()
{
   ApiStatus err;
   fs_poll_t r = backend.Poll(&err);
   if(r == FS_PENDING)
      return FS_PENDING;
   if(r == FS_FAILED) {
      ReportFailed(inspect_node, err);
      if(stack.count() > 0)
         stack.last().get_non_const()->whole = false;
   } else {
      // It can be read now (it changed since the listing): the entry stays as reported.
      bool was_directory = false;
      Ref<FileSet> ignored(backend.TakeList(&was_directory));
   }
   inspecting = false;
   return FS_READY;
}

// One entry of a directory. *pushed: a directory was entered (the stack changed).
// False: the sink stopped the walk.
bool FsTreeScan::ProcessEntry(Frame &f, FileInfo *fi, bool *pushed)
{
   *pushed = false;
   const char *name = fi->name;
   if(!name)
      return true;
   if(sink.Excluded(*fi)) {
      f.whole = false;   // not visited
      return true;
   }
   xstring comp;
   bool last = true;
   if(pattern_mode) {
      const char *c = pattern.get() + f.comp_pos;
      const char *slash = strchr(c, '/');
      comp.nset(c, slash ? static_cast<int>(slash - c) : static_cast<int>(strlen(c)));
      last = slash == 0;
      if(fnmatch(comp, name, FNM_PERIOD) != 0)
         return true;
   }
   FsScanNode node;
   node.operable = fs_name_is_operable(name, Local()) && ((pattern_mode && last) || sink.Usable(name));
   node.holder_path.set(f.typed.get()[0] ? f.typed.get() : ".");
   node.holder_resolved.set(f.resolved.get());
   node.type = fs_entry_type(*fi, Local());
   node.has_mode = fi->Has(FileInfo::MODE);
   node.mode = node.has_mode ? static_cast<unsigned>(fi->mode & 07777) : 0;
   xstring child_resolved, child_typed;
   if(node.operable) {
      ChildPaths(f, name, child_resolved, child_typed);
      node.path.set(child_typed.get());
      node.resolved.set(child_resolved.get());
   } else {
      node.path.set("");
      node.raw_name.set(name);
   }
   // Neither type nor mode: a local entry that could not be inspected. Why?
   const bool uninspectable = Local() && node.operable && !fi->Has(FileInfo::TYPE) && !fi->Has(FileInfo::MODE);
   if(pattern_mode && !last) {
      // Only a directory leads on; a link never does.
      node.depth = f.depth + 1;
      if(node.type == LFTP_API_FS_TYPE_UNKNOWN || (node.type == LFTP_API_FS_TYPE_DIRECTORY && !node.operable)) {
         entry_problem = true;   // it might lead on, and the walk cannot follow it
         if(!uninspectable)
            sink.Unfollowed(node);
      }
      if(uninspectable) {
         ApiStatus st = backend.StartList(child_resolved, true, false, 0);
         if(!st.ok()) {
            ReportFailed(node, st);
         } else {
            inspecting = true;
            fs_copy_node(inspect_node, node);
         }
         return true;
      }
      if(ShouldEnter(node)) {
         PushFrame(child_resolved, child_typed, node.depth, f.comp_pos + static_cast<int>(comp.length()) + 1, false,
                   &node);
         *pushed = true;
      }
      return true;
   }
   if(pattern_mode) {
      if(!TypeAllowed(*fi))
         return true;
      node.depth = f.depth;
   } else {
      node.depth = f.depth + 1;
   }
   if(!sink.Visit(*fi, node))
      return false;
   if(!node.operable || node.type == LFTP_API_FS_TYPE_UNKNOWN) {
      entry_problem = true;
      f.whole = false;
   }
   if(uninspectable) {
      ApiStatus st = backend.StartList(child_resolved, true, false, 0);
      if(!st.ok()) {
         ReportFailed(node, st);
         f.whole = false;
      } else {
         inspecting = true;
         fs_copy_node(inspect_node, node);
      }
      return true;
   }
   if(!pattern_mode && node.type == LFTP_API_FS_TYPE_DIRECTORY) {
      if(ShouldEnter(node)) {
         PushFrame(child_resolved, child_typed, node.depth, 0, false, &node);
         *pushed = true;
      } else {
         LeaveNotEntered(f, node);
      }
   }
   return true;
}

fs_poll_t FsTreeScan::PollWalk(ApiStatus *error)
{
   int budget = entries_per_poll;
   for(;;) {
      if(stopped) {
         ReleaseFrames();
         phase = FINISHED;
         return FS_READY;
      }
      if(inspecting) {
         if(PollInspect() == FS_PENDING)
            return FS_PENDING;
         continue;
      }
      if(stack.count() == 0) {
         phase = FINISHED;
         return FS_READY;
      }
      Frame *f = stack.last().get_non_const();
      if(!f->listed) {
         ApiStatus st;
         bool ok = true;
         if(!f->listing_started) {
            ok = BeginListing(*f, &st);
            f->listing_started = ok;
         }
         if(ok) {
            ApiStatus err;
            fs_poll_t r = backend.Poll(&err);
            if(r == FS_PENDING)
               return FS_PENDING;
            if(r == FS_FAILED) {
               ok = false;
               st = err;
            } else {
               ok = TakeListing(*f, &st);
            }
         }
         if(!ok) {
            if(f->is_start) {
               ReleaseFrames();
               phase = FINISHED;
               // A base that is not there matches nothing; any other failure is the operation's.
               if(pattern_mode && st.code == LFTP_API_ERR_NOT_FOUND)
                  return FS_READY;
               *error = st;
               return FS_FAILED;
            }
            ReportFailed(f->node, st);
            f->whole = false;
            PopFrame();
         }
         continue;
      }
      bool pushed = false;
      while(f->next < f->limit) {
         if(budget-- <= 0)
            return FS_PENDING;
         FileInfo *fi = (*f->set)[f->next++];
         if(!ProcessEntry(*f, fi, &pushed)) {
            stopped = true;
            break;
         }
         if(pushed || inspecting)
            break;
      }
      if(stopped || pushed || inspecting)
         continue;
      PopFrame();
   }
}

// ---------------------------------------------------------------------------
// FsWalkOperation
// ---------------------------------------------------------------------------

static long long saturating_add(long long a, long long b)
{
   const long long top = 0x7fffffffffffffffLL;
   return (b > 0 && a > top - b) ? top : a + b;
}

FsWalkOperation::FsWalkOperation(FsBackend *be, lftp_api_fs_op_kind_t kind, const char *op_id, const char *session_id,
                                 const FsLimits &lim, long long *ctx_bytes, long long ctx_cap, long walk_max_depth,
                                 bool refresh_cache)
   : FsOperation(be, kind, op_id, session_id, lim, ctx_bytes, ctx_cap),
     scan(*be, *this, walk_max_depth, refresh_cache),
     du_max_depth(-1), du_total(0), block_size(0), all_files(false), separate_dirs(false), halted(false)
{
   scan.SetLimits(lim.depth_cap, lim.max_entries, static_cast<long long>(sizeof(ApiFsEntry)));
}

FsWalkOperation::~FsWalkOperation()
{
   // The scan gives back what it holds through this object, which is still whole here.
   scan.Abandon();
}

static void strip_slashes(const char *operand, xstring &typed)
{
   typed.set(api_nz(operand));
   while(typed.length() > 1 && typed.last_char() == '/')
      typed.truncate(typed.length() - 1);
}

ApiStatus FsWalkOperation::BeginFind(const char *operand, const char *resolved)
{
   xstring typed;
   strip_slashes(operand, typed);
   return scan.StartTree(resolved, typed);
}

ApiStatus FsWalkOperation::BeginDu(const char *operand, const char *resolved, long report_depth, bool report_files,
                                   bool separate, long long block, const char *const *exclude_globs,
                                   size_t exclude_count)
{
   du_max_depth = report_depth;
   all_files = report_files;
   separate_dirs = separate;
   block_size = block;
   for(size_t i = 0; i < exclude_count; i++)
      excludes.append(new xstring_c(exclude_globs[i]));
   scan.SetNeed(FileInfo::SIZE);
   xstring typed;
   strip_slashes(operand, typed);
   return scan.StartTree(resolved, typed);
}

ApiStatus FsWalkOperation::BeginGlob(const char *base_typed, const char *resolved_base, const char *rest,
                                     lftp_api_fs_glob_type_t type)
{
   xstring typed;
   strip_slashes(base_typed, typed);
   return scan.StartPattern(resolved_base, typed, rest, type);
}

void FsWalkOperation::DropPendingWork()
{
   scan.Abandon();
   du_stack.truncate();
}

bool FsWalkOperation::Excluded(const FileInfo &fi)
{
   for(int i = 0; i < excludes.count(); i++) {
      if(fnmatch(excludes[i]->get(), fi.name, 0) == 0)
         return true;
   }
   return false;
}

bool FsWalkOperation::Visit(const FileInfo &fi, const FsScanNode &node)
{
   if(halted)
      return false;
   if(Info().kind == LFTP_API_FS_DU)
      return VisitDu(fi, node);
   ApiFsEntry *e = new ApiFsEntry;
   fs_fill_entry(e, fi, Backend()->IsLocal());
   e->operable = node.operable;
   e->path.set(api_nz(node.path.get()));
   e->depth = node.depth;
   if(!AddEntry(e)) {
      halted = true;
      return false;
   }
   return true;
}

// A directory waits for its children; a file is added to the directory around it.
bool FsWalkOperation::VisitDu(const FileInfo &fi, const FsScanNode &node)
{
   const bool local = Backend()->IsLocal();
   if(node.type == LFTP_API_FS_TYPE_DIRECTORY) {
      DuDir *d = new DuDir;
      d->entry = new ApiFsEntry;
      fs_fill_entry(d->entry, fi, local);
      d->entry->operable = node.operable;
      d->entry->path.set(api_nz(node.path.get()));
      d->entry->depth = node.depth;
      d->depth = node.depth;
      du_stack.append(d);
      return true;
   }
   const bool has_size = fi.Has(FileInfo::SIZE) && fi.size >= 0;
   long long add = 0;
   if(has_size) {
      add = fi.size;
      if(block_size > 0 && add % block_size != 0)
         add = saturating_add(add, block_size - add % block_size);
   }
   if(du_stack.count() > 0) {
      DuDir *top = du_stack.last().get_non_const();
      top->size = saturating_add(top->size, add);
      top->files++;
   }
   du_total = saturating_add(du_total, add);
   Record().byte_count = du_total;
   if((all_files || du_stack.count() == 0) && (du_max_depth < 0 || node.depth <= du_max_depth)) {
      ApiFsEntry *e = new ApiFsEntry;
      fs_fill_entry(e, fi, local);
      e->operable = node.operable;
      e->path.set(api_nz(node.path.get()));
      e->depth = node.depth;
      e->has_size = has_size;
      e->size = has_size ? add : 0;
      e->du_files = 1;
      if(!AddEntry(e)) {
         halted = true;
         return false;
      }
   }
   return true;
}

// The directory is complete: report it, and add it to its parent.
void FsWalkOperation::LeaveDu()
{
   DuDir *d = du_stack.last().get_non_const();
   const long long size = d->size, files = d->files;
   if(du_max_depth < 0 || d->depth <= du_max_depth) {
      ApiFsEntry *e = d->entry;
      d->entry = 0;   // AddEntry takes it, also when it does not fit
      e->has_size = true;
      e->size = size;
      e->du_files = files;
      if(!AddEntry(e))
         halted = true;
   }
   du_stack.chop();
   if(!separate_dirs && du_stack.count() > 0) {
      DuDir *parent = du_stack.last().get_non_const();
      parent->size = saturating_add(parent->size, size);
      parent->files += files;
   }
}

void FsWalkOperation::Leave(const FsScanNode & /*dir*/, bool /*whole*/)
{
   if(Info().kind == LFTP_API_FS_DU && du_stack.count() > 0)
      LeaveDu();
}

void FsWalkOperation::Failed(const FsScanNode &node, const ApiStatus &st)
{
   AddItemError(node.path.get(), st);
}

// Ends the walk: what was held for a directory is reported, flags are set.
void FsWalkOperation::FinishWalk()
{
   while(du_stack.count() > 0)
      LeaveDu();
   scan.Abandon();
   if(scan.DepthWasCut())
      Record().truncated |= LFTP_API_FS_TRUNC_DEPTH;
   if(scan.EntriesCut())
      Record().truncated |= LFTP_API_FS_TRUNC_ENTRIES;
   if(scan.MemoryCut())
      Record().truncated |= LFTP_API_FS_TRUNC_MEMORY;
   if(Info().kind == LFTP_API_FS_DU)
      Record().byte_count = du_total;
   const long ok = Record().entry_count - Record().items_failed;
   Record().items_ok = ok > 0 ? ok : 0;
}

void FsWalkOperation::Tick()
{
   ApiStatus err;
   fs_poll_t r = scan.Poll(&err);
   if(r == FS_PENDING)
      return;
   FinishWalk();
   Finish(r == FS_FAILED ? err : ApiStatus::Ok());
}

} // namespace lftp_api
