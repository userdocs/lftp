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

#ifndef API_FS_TREE_H
#define API_FS_TREE_H

#include "lftp/api.h"
#include "api/ApiStatus.h"
#include "api/FsBackend.h"
#include "api/FsOperation.h"
#include "FileSet.h"
#include "Ref.h"
#include "xarray.h"
#include "xstring.h"

namespace lftp_api {

// One entry met by a walk.
struct FsScanNode {
   xstring_c path;          // the operand that names it; "" when !operable
   xstring_c resolved;      // the same for the backend, as the walk resolved it: use this one,
                            // not a new Resolve() of `path`, which could follow a link swapped in
                            // since; "" when !operable
   lftp_api_fs_type_t type;
   bool operable;           // false: a name that must never be sent to a server (it is data)
   bool has_mode;
   unsigned mode;
   int depth;               // the start path is 0
   // The directory that holds the entry, as an operand ("." for the session's) and for
   // the backend. Set for an entry of a listing, not for a start path.
   xstring_c holder_path;
   xstring_c holder_resolved;
   xstring_c raw_name;      // !operable: the name as received; never send it
   FsScanNode() : type(LFTP_API_FS_TYPE_UNKNOWN), operable(true), has_mode(false), mode(0), depth(0) {}
};

void fs_copy_node(FsScanNode &dst, const FsScanNode &src);

// What a walk reports to. Called from FsTreeScan::Poll() only.
class FsScanSink {
public:
   virtual ~FsScanSink() {}
   // An entry. False: stop the walk, a limit was reached.
   virtual bool Visit(const FileInfo &fi, const FsScanNode &node) = 0;
   // After the last child of a directory that Visit() was called for (at once
   // when it is not entered). Not called for a pattern walk, nor after a stop.
   //
   // `whole` is true only when ALL of this holds: the directory was entered; its
   // listing was complete and not cut; every child was visited (none excluded or
   // dropped by a cut); every child is operable, of a known type and without a
   // Failed() call; and `whole` was true for every child directory. A problem
   // anywhere below makes it false for every directory up to the start, and for
   // no sibling: a directory read completely before the problem keeps true.
   // Nothing but `whole` says that everything below a directory was seen.
   virtual void Leave(const FsScanNode &dir, bool whole) = 0;
   // A directory, or an entry that could not be inspected, could not be read.
   virtual void Failed(const FsScanNode &node, const ApiStatus &st) = 0;
   // The result memory still free, for the next listing (at least 1).
   virtual long long BudgetBytes() = 0;
   // The walk keeps a directory listing in memory until it has gone through it.
   // Hold() takes `bytes` for it from the context's memory; false when that does
   // not fit (the listing is then dropped and the walk is cut for memory).
   // Unhold() gives the same number back.
   virtual bool Hold(long long /*bytes*/) { return true; }
   virtual void Unhold(long long /*bytes*/) {}
   // True for an entry that is skipped altogether: not reported, not entered.
   virtual bool Excluded(const FileInfo & /*fi*/) { return false; }
   // False: the sink's caller can never send this name, so the entry is treated as
   // not operable. Not asked for the last component of a pattern.
   virtual bool Usable(const char * /*name*/) { return true; }
   // Pattern walks: an entry on the way that might lead on and is not followed, because
   // its name is not operable or its type is not known.
   virtual void Unfollowed(const FsScanNode & /*node*/) {}
};

// A FISH listing that succeeded holds "." (`ls -la`). When the server refuses to read
// the directory the error goes to stderr and the listing is empty, yet successful: it
// proves nothing about the names in it. Returns an error for such a listing, Ok for
// every other one and every other protocol. `strict`, for a caller that changes
// something: also refused when "." only appears with leading spaces (a uutils `ls`
// indents every name when one of them has a quote, so the names are not the real ones).
ApiStatus fs_check_listing(const char *protocol, const FileSet &set, bool strict);

// The walk of find, du and glob (and, in Task 8, of the scan before a recursive
// delete): one directory is listed at a time, one FileSet is kept per level, a
// symlink is never entered, and a name that is not operable is reported and never
// opened. Every Poll() does a bounded amount of work.
//
// What a caller may rely on, and what it may not:
// - WasCut(): the walk was stopped short by a limit (entries, memory, depth cap)
//   or by the sink. What it reported is then a prefix, not the whole tree. An
//   entry that failed or is not operable is NOT a cut: the walk goes on past it.
// - Complete(): true only when the walk ended (Poll() returned FS_READY) and it
//   saw everything: no cut, no Failed() call, no visited entry that is not
//   operable or of unknown type, no directory left unentered because of
//   max_depth (and none because of the cap or a cut, which WasCut() covers).
//   A caller that acts on what the walk reports (a recursive delete) must act on
//   a directory only when Complete(), or when Leave() said `whole` for it, and
//   may treat nothing else as "all of it".
// - Complete() is meant for a finished walk: while the walk runs, and after
//   Abandon() before the end, it is false.
//
// Limits: every entry that a listing returns counts (reported or not) towards
// max_entries, and the start path counts too. When a listing holds more than
// what is left, the walk reads no further directory: the entries it already holds
// are still reported, and EntriesCut() is true. The same holds for the result
// memory (MemoryCut()). A directory that lies at depth_cap is not entered
// (DepthWasCut()); one that lies at max_depth is not entered either, and that is
// not a cut.
class FsTreeScan {
   struct Frame {
      xstring_c resolved;     // path of the directory for the backend
      xstring_c typed;        // path of the directory as an operand ("" for none)
      int depth;
      int comp_pos;           // pattern walks: offset of the component matched here
      Ref<FileSet> set;
      int next;
      int limit;              // entries of `set` to process
      bool listed;
      bool listing_started;
      bool is_start;
      bool whole;             // see FsScanSink::Leave()
      long long held;         // charged to the sink for `set`
      FsScanNode node;        // the directory (tree walks), for Leave()
      Frame()
         : depth(0), comp_pos(0), next(0), limit(0), listed(false), listing_started(false), is_start(false),
           whole(true), held(0) {}
   };
   enum phase_t { IDLE, START_ITSELF, WALK, FINISHED };

   FsBackend &backend;
   FsScanSink &sink;
   long max_depth;           // -1: no explicit limit
   long depth_cap;
   long max_entries;
   long long entry_overhead;
   unsigned need;
   bool strict_listing;      // see fs_check_listing()
   bool refresh;
   bool pattern_mode;
   phase_t phase;
   long scanned;
   bool cut;                 // no more directories are read; the held entries are still processed
   bool stopped;
   bool entries_cut, memory_cut, depth_cut;
   bool failed_seen;         // Failed() was called
   bool entry_problem;       // a visited entry was not operable or of unknown type
   bool depth_limited;       // a directory was not entered because of max_depth
   bool ready;               // Poll() returned FS_READY
   bool aborted;             // Abandon() before the end
   RefArray<Frame> stack;
   // start of a walk
   xstring_c start_resolved, start_typed;
   bool start_started;
   // pattern walks
   xstring pattern;          // "a*/b?" : components joined with '/', no empty ones
   lftp_api_fs_glob_type_t glob_type;
   // the entry whose attributes could not be read, being asked for why
   bool inspecting;
   FsScanNode inspect_node;

   FsTreeScan(const FsTreeScan &);
   FsTreeScan &operator=(const FsTreeScan &);

   bool Local() const { return backend.IsLocal(); }
   void ChildPaths(const Frame &f, const char *name, xstring &resolved, xstring &typed) const;
   void PushFrame(const char *resolved, const char *typed, int depth, int comp_pos, bool is_start,
                  const FsScanNode *node);
   fs_poll_t PollStart(ApiStatus *error);
   fs_poll_t PollWalk(ApiStatus *error);
   fs_poll_t PollInspect();
   bool BeginListing(Frame &f, ApiStatus *st);
   bool TakeListing(Frame &f, ApiStatus *st);
   bool ProcessEntry(Frame &f, FileInfo *fi, bool *pushed);
   void PopFrame();
   void ReleaseFrames();
   void LeaveNotEntered(Frame &parent, const FsScanNode &dir);
   void ReportFailed(const FsScanNode &node, const ApiStatus &st);
   fs_poll_t PollInner(ApiStatus *error);
   bool ShouldEnter(const FsScanNode &dir);
   bool TypeAllowed(const FileInfo &fi) const;

public:
   // max_depth: the deepest directory that is entered (the start is 0), -1 for no
   // limit but the cap.
   FsTreeScan(FsBackend &be, FsScanSink &snk, long max_depth, bool refresh_cache);
   // The cap (a directory at this depth is not entered, and that is a cut), the
   // entries the walk may scan (the start included), what an entry weighs in the
   // result (for the memory limit) and the FileInfo bits the backend must supply.
   void SetLimits(long depth_cap_value, long max_entries_value, long long entry_overhead_value);
   void SetNeed(unsigned bits) { need = bits; }
   // For a walk whose names are changed: see fs_check_listing() and
   // FsBackend::SetListForChange().
   void SetStrictListing() { strict_listing = true; }
   // Visits the start path, then its tree. `resolved` is for the backend, `typed`
   // names the start as an operand ("" for the session's directory).
   ApiStatus StartTree(const char *resolved, const char *typed);
   // The tree of a path that is already known to be a directory: it is not looked up and
   // not visited (nor counted), only its entries are. Leave() is called for it at the end.
   ApiStatus StartDirectory(const FsScanNode &dir);
   // `pattern` is what follows the base: components separated by single '/', no
   // wildcard-free prefix. Empty: the base itself is the one candidate.
   ApiStatus StartPattern(const char *resolved_base, const char *typed_base, const char *pattern_rest,
                          lftp_api_fs_glob_type_t type);
   // FS_READY: the walk is over (also when it was stopped by a limit). FS_FAILED
   // only when the start itself fails, with *error set.
   fs_poll_t Poll(ApiStatus *error);
   bool DepthWasCut() const { return depth_cut; }
   bool EntriesCut() const { return entries_cut; }
   bool MemoryCut() const { return memory_cut; }
   // An entry, memory or depth cut, or a stop by the sink (see above).
   bool WasCut() const { return entries_cut || memory_cut || depth_cut || stopped; }
   // The walk ended and saw everything (see above).
   bool Complete() const
   {
      return ready && !aborted && !WasCut() && !failed_seen && !entry_problem && !depth_limited;
   }
   // Entries scanned so far.
   long Scanned() const { return scanned; }
   // Drops what the walk holds (the listings of its levels, and their memory); it
   // cannot go on. Complete() stays false unless the walk had ended.
   void Abandon();
};

// Splits a glob into the typed base (leading components without wildcards, with
// the quoting removed) and the rest (from the first component with a wildcard).
// `*`, `?` and `[` are wildcards unless quoted with a backslash. Empty components
// go; a trailing '/' sets *dirs_only. A leading '/' is kept in the base.
void fs_glob_split(const char *pattern, xstring &base, xstring &rest, bool *dirs_only);

// The three operations on a walk.
class FsWalkOperation : public FsOperation, private FsScanSink {
   struct DuDir {
      ApiFsEntry *entry;
      long long size, files;
      int depth;
      DuDir() : entry(0), size(0), files(0), depth(0) {}
      ~DuDir() { delete entry; }
   };
   FsTreeScan scan;
   RefArray<xstring_c> excludes;
   RefArray<DuDir> du_stack;
   long long du_max_depth;       // -1: report every directory
   long long du_total;
   long long block_size;
   bool all_files, separate_dirs;
   bool halted;                  // an entry did not fit

   void DropPendingWork();
   void FinishWalk();
   bool VisitDu(const FileInfo &fi, const FsScanNode &node);
   void LeaveDu();
   // FsScanSink
   bool Visit(const FileInfo &fi, const FsScanNode &node);
   void Leave(const FsScanNode &dir, bool whole);
   void Failed(const FsScanNode &node, const ApiStatus &st);
   long long BudgetBytes() { return BudgetLeft(); }
   bool Hold(long long bytes) { return HoldBytes(bytes); }
   void Unhold(long long bytes) { ReleaseHeld(bytes); }
   bool Excluded(const FileInfo &fi);

public:
   FsWalkOperation(FsBackend *be, lftp_api_fs_op_kind_t kind, const char *op_id, const char *session_id,
                   const FsLimits &lim, long long *ctx_bytes, long long ctx_cap, long walk_max_depth, bool refresh_cache);
   ~FsWalkOperation();
   // find: `operand` as typed ("" for the session's directory), `resolved` from Resolve().
   ApiStatus BeginFind(const char *operand, const char *resolved);
   // du; exclude_globs are copied.
   // report_depth: the deepest directory reported (-1: all); every level is counted.
   ApiStatus BeginDu(const char *operand, const char *resolved, long report_depth, bool report_files, bool separate,
                     long long block, const char *const *exclude_globs, size_t exclude_count);
   // glob; `base_typed` and `rest` from fs_glob_split(), `resolved_base` from Resolve().
   ApiStatus BeginGlob(const char *base_typed, const char *resolved_base, const char *rest,
                       lftp_api_fs_glob_type_t type);
   void Tick();
};

} // namespace lftp_api

#endif // API_FS_TREE_H
