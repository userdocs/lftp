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
#include "FileSet.h"
#include "Ref.h"
#include "StringSet.h"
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
   FsMutateItem() : protect(false), overwrite(false), target_absent(false), relative_mode(false), no_special_bits(false) {}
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
class FsMutateOperation : public FsOperation {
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
      ST_END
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

   FsMutateItem &Cur() { return *items[cur].get_non_const(); }
   void DropPendingWork();
   ApiStatus StartLook(const char *path, bool itself, unsigned need, bool from_server = false);
   bool PollLook();
   bool CheckProtect(const FsMutateItem &it, const char *cwd, const char *home, bool final_pass, ApiStatus *st) const;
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
   bool ParentListingRefused();
   bool PlanChmod(const FileInfo &fi);
   bool StageTargetParent();
   bool StageTargetLook();
   bool StageRun();
   bool StageAfterMkdir();
   bool StageComp();
   bool StageCompParent();
   bool StageCompRun();
   void StageEnd();

public:
   FsMutateOperation(FsBackend *be, lftp_api_fs_op_kind_t kind, const char *op_id, const char *session_id,
                     const FsLimits &lim, long long *ctx_bytes, long long ctx_cap);
   ~FsMutateOperation();
   // Adds a change (copied). The item's fields are set by the caller.
   FsMutateItem *Append(const FsMutation &m);
   // chmod: the compiled mode string for the relative items; owned from now on.
   void SetModeChange(struct mode_change *spec);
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
