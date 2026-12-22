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

#ifndef API_FS_MUTATE_H
#define API_FS_MUTATE_H

#include "api/FsOperation.h"
#include "api/FsTree.h"
#include "FileSet.h"
#include "Ref.h"
#include "StringSet.h"
#include "xmap.h"
#include "xstring.h"

struct mode_change;   // modechange.h

namespace lftp_api {

// One change of a FsMutateOperation and what has to be true before it is made.
struct FsMutateItem {
   FsMutation m;           // what the backend gets, in its resolved form
   xstring_c label;        // what an item error names: the operand as typed
   xstring_c typed;        // `protect`: the operand as typed, which fs_check_mutation_target() reads
   xstring_c field;        // the parameter that operand came from
   bool protect;           // rm, rmdir, chmod and the source of mv: never the cwd, the home or a parent of one
   bool overwrite;         // RENAME: an existing file (nothing else) at path2 may be replaced
   bool target_absent;     // RENAME and links: path2 must not exist; with `overwrite` a file may
   bool relative_mode;     // CHANGE_MODE: the new mode follows the old one, which is listed first
   bool no_special_bits;   // CHANGE_MODE: refuse to add the setuid or setgid bit
   // The rest is for an entry that a scan has planned (rm -r, mrm, mmv, chmod -R).
   bool planned;
   bool directory;         // changed only when nothing below it has failed
   ApiStatus refused;      // not ok: never sent, a failed item
   xstring_c key;          // the entry as a normalised path: duplicates and blocked parents
   bool has_mode;          // the mode the listing showed
   unsigned old_mode;
   FsMutateItem()
      : protect(false), overwrite(false), target_absent(false), relative_mode(false), no_special_bits(false),
        planned(false), directory(false), has_mode(false), old_mode(0) {}
};

// What a local target must satisfy, checked once everything has been scanned.
class FsTargetRules {
public:
   virtual ~FsTargetRules() {}
   // `typed` names the entry as an operand; `resolved` is what the backend gets.
   virtual ApiStatus Check(const char *typed, const char *resolved, const char *field) const = 0;
};

// One operand of a scan.
struct FsScanOperand {
   xstring_c typed;        // the operand, or the pattern's base as typed ("" for the session's directory)
   xstring_c resolved;     // the same for the backend
   xstring_c rest;         // "" for a plain name; else the pattern from its first wildcard on
   bool dirs_only;         // the pattern ends in '/': directories only, never a link
   FsScanOperand() : dirs_only(false) {}
};

// A list of changes, made one after the other under the rules of design D6:
// every target of rm, rmdir, chmod and mv is checked against the working and home
// directory before the first change, after the connection has told where they
// are; a target counts as absent only when a successful listing of its parent
// does not hold it and a lookup of the target itself does not find it (a local
// lookup is exact and needs no listing); an item that fails does not stop the
// others. The operation ends FAILED with the first failed item's code, items_ok
// and items_failed, and one item error per failure.
//
// A tick takes the result of a change already sent (Settle()) before the timeout
// is looked at, so that items_ok never misses a confirmed change.
//
// With SetScan() (rm -r, mrm, mmv, chmod -R) the changes are not appended: they are
// planned first (FsPlan.cc). Every operand is looked up, every pattern expanded and
// every tree walked before anything is changed; a limit, an operand that cannot be
// scanned, a pattern without a match or a refused target ends the operation with
// nothing sent. The plan lists what a directory holds before the directory, which is
// then changed only if everything below it was read, can be named and was changed.
class FsMutateOperation : public FsOperation, private FsScanSink {
   enum stage_t {
      ST_START,        // before the first change: learn the cwd and home if they are not known
      ST_LOCATE,       // ... waiting for the listing that connects
      ST_ITEM,         // begin the current item
      ST_PRELIST,      // the item itself is looked up (its type, or its old mode)
      ST_CHM_PARENT,   // remote chmod: the parent is listed (the type and the old mode come only from it)
      ST_CHM_LOOK,     // ... the name is not listed: is it there at all?
      ST_TGT_PARENT,   // the target's parent directory is listed
      ST_TGT_LOOK,     // the target itself is looked up
      ST_RUN,          // the change is running
      ST_AFTER_MKDIR,  // a mkdir failed: is the directory there?
      ST_COMP,         // mkdir -p one by one: look up the next component
      ST_COMP_PARENT,  // ... list its parent
      ST_COMP_RUN,     // ... create it
      ST_DEST,         // mmv: list the destination
      ST_SCAN_OPERAND, // the next operand
      ST_SCAN_ITSELF,  // ... a plain name, looked up by itself (file: and HTTP)
      ST_SCAN_PARENT,  // ... a plain name, looked up in its parent's listing
      ST_SCAN_MISSING, // ... the listing lacks it: is it there at all?
      ST_SCAN_WALK,    // ... a pattern or a tree is being walked
      ST_SCAN_MATCH,   // ... the next directory a pattern matched
      ST_CHECK,        // every operand and match against the cwd, the home and the roots
      ST_END
   };

   // What fs_check_mutation_target() and the local rules still have to see.
   struct Check {
      xstring_c typed, resolved;
   };

   RefArray<FsMutateItem> items;
   int cur;
   stage_t stage;
   bool need_location;
   bool ftp;
   struct mode_change *chmod_spec;
   int tick_items;
   // a listing that is being waited for, and its result
   bool look_started;
   bool look_ok;
   ApiStatus look_err;
   Ref<FileSet> look_set;
   // the current item
   bool run_started;
   ApiStatus run_error;
   bool in_listing;
   bool in_listing_file;
   StringSet comps;
   StringSet comp_names;
   bool comps_absolute;
   int ci;
   bool comp_probe;   // the part is asked about on the server itself (HTTP)
   // the outcome
   bool failed;
   ApiStatus first_error;

   // the plan (FsPlan.cc)
   bool scan_mode;
   bool recursive;
   bool overwrite;
   bool relative_mode;
   mode_t absolute_mode;
   xstring_c field;            // the parameter the operands came from
   Ref<FsTargetRules> rules;   // file: only
   RefArray<FsScanOperand> operands;
   xstring_c dest_typed, dest_resolved;   // mmv
   Ref<FsTreeScan> walk;
   bool walk_is_pattern;
   bool in_matches;            // the walk is of a directory a pattern matched
   int operand_at;
   int match_at;
   long match_count;
   RefArray<FsScanNode> match_dirs;   // directories a pattern matched, to be walked
   ApiStatus pattern_error;    // the first directory of this pattern that was not read
   long scanned_total;
   long tick_scanned;
   bool plan_cut;              // the plan does not fit in the result memory
   long long plan_bytes;       // charged for the plan, and given back with it
   RefArray<Check> checks;
   int check_at;
   xmap<int> planned;          // key -> index in `items` + 1
   xmap<char> blocked;         // keys of directories with a failed entry below them
   xmap<char> dest_names;      // the destination's listing: 2 a plain file, 1 anything else
   xmap<char> taken;           // names that a rename has been sent to
   bool look_was_directory;

   FsMutateItem &Cur() { return *items[cur].get_non_const(); }
   void DropPendingWork();
   ApiStatus StartLook(const char *path, bool itself, unsigned need, bool from_server = false);
   bool PollLook();
   bool CheckProtect(const char *typed, const char *param, const char *cwd, const char *home, bool final_pass,
                     ApiStatus *st) const;
   void ItemOk();
   void ItemFail(const ApiStatus &st);
   void NextItem();
   bool PollRun();
   bool StageStart();
   bool StageLocate();
   bool StageItem();
   bool StagePrelist();
   bool StageChmodParent();
   bool StageChmodLook();
   bool ParentIsNoDirectory(const char *param);
   bool ParentListingRefused();
   bool PlanChmod(const FileInfo &fi);
   bool PlanMode(bool is_directory, bool mode_known, unsigned old_mode);
   bool PollComp();
   bool StagePlanned();
   bool StageRename();
   bool StageTargetParent();
   bool StageTargetLook();
   bool StageRun();
   bool StageAfterMkdir();
   bool StageComp();
   bool StageCompParent();
   bool StageCompRun();
   void StageEnd();

   // FsPlan.cc
   bool StageDest();
   bool StageScanOperand();
   bool StageScanItself();
   bool StageScanParent();
   bool StageScanMissing();
   bool StageScanWalk();
   bool StageScanMatch();
   bool StageCheck();
   void PlanOperand(const FileInfo &fi, bool was_directory);
   void StartWalk(bool pattern);
   void Stop(const ApiStatus &st);
   void ReleasePlan();
   bool TakePlanMemory(long long bytes);
   bool AddCheck(const FsScanNode &node);
   void PathKey(const char *path, xstring &out) const;
   void BlockAbove(const char *key, bool with_itself);
   void PlanEntry(const FsScanNode &node, const ApiStatus &not_whole, bool is_operand);
   void AddPlanned(FsMutateItem *it);
   // FsScanSink
   bool Visit(const FileInfo &fi, const FsScanNode &node);
   void Leave(const FsScanNode &dir, bool whole);
   void Failed(const FsScanNode &node, const ApiStatus &st);
   long long BudgetBytes() { return BudgetLeft(); }
   bool Hold(long long bytes) { return HoldBytes(bytes); }
   void Unhold(long long bytes) { ReleaseHeld(bytes); }
   bool Usable(const char *name);
   void Unfollowed(const FsScanNode &node);

public:
   FsMutateOperation(FsBackend *be, lftp_api_fs_op_kind_t kind, const char *op_id, const char *session_id,
                     const FsLimits &lim, long long *ctx_bytes, long long ctx_cap);
   ~FsMutateOperation();
   // Adds a change (copied). The item's fields are set by the caller.
   FsMutateItem *Append(const FsMutation &m);
   // chmod: the compiled mode string for the relative items; owned from now on.
   void SetModeChange(struct mode_change *spec);
   // The changes are planned from a scan of the operands. recurse: directories with
   // their contents. overwrite_files: mmv may replace a plain file. target_rules: for a
   // file: session, owned from now on; 0 for a remote one.
   void SetScan(bool recurse, bool overwrite_files, FsTargetRules *target_rules, const char *param);
   // chmod -R: whether the mode string depends on the old mode, and what it gives when not.
   void SetScanMode(bool relative, mode_t absolute);
   // mmv: the directory everything is moved into.
   void SetDestination(const char *typed, const char *resolved);
   // Copied.
   void AddOperand(const FsScanOperand &operand);
   // After the last Append(): checks every `protect` item against the cwd and home
   // the backend reports now. A refusal is returned and the operation must be
   // dropped. Where the home is not known yet the check is repeated by the
   // operation itself once its first listing has connected.
   ApiStatus Begin();
   void Settle();
   void Tick();
};

} // namespace lftp_api

#endif // API_FS_MUTATE_H
