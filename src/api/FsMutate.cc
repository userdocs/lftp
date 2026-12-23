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
#include "api/FsMutate.h"
#include "api/ApiText.h"
#include "api/FsPath.h"

namespace lftp_api {

// Local changes made in one tick (design D2).
static const int mutations_per_tick = 64;

static bool proto_is_http(const char *p)
{
   return !strcmp(p, "http") || !strcmp(p, "https") || !strcmp(p, "hftp");
}

static bool proto_is_ftp(const char *p)
{
   return !strncmp(p, "ftp", 3);
}

static bool proto_is_fish(const char *p)
{
   return !strcmp(p, "fish");
}

// The listing that was waited for proves nothing: see fs_check_listing().
bool FsMutateOperation::ParentListingRefused()
{
   const ApiStatus st = fs_check_listing(Backend()->Protocol(), *look_set, true);
   if(st.ok())
      return false;
   ItemFail(st);
   return true;
}

// A server answers the listing of a file with the file itself: what was to be the parent of
// the path is none, and holds no entry. True: the item has failed.
bool FsMutateOperation::ParentIsNoDirectory(const char *param)
{
   if(look_was_directory)
      return false;
   ItemFail(ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such file", param));
   return true;
}

// Protocols whose mkdir takes a "create the parents too" flag that works.
static bool proto_makes_parents(const char *p)
{
   return proto_is_ftp(p) || !strcmp(p, "sftp");
}

FsMutateOperation::FsMutateOperation(FsBackend *be, lftp_api_fs_op_kind_t kind, const char *op_id,
                                     const char *session_id, const FsLimits &lim, long long *ctx_bytes,
                                     long long ctx_cap)
   : FsOperation(be, kind, op_id, session_id, lim, ctx_bytes, ctx_cap),
     cur(0), stage(ST_START), need_location(false), ftp(false), chmod_spec(0), tick_items(0),
     look_started(false), look_ok(false), run_started(false), in_listing(false), in_listing_file(false),
     comps_absolute(false), ci(0), comp_probe(false), failed(false),
     scan_mode(false), recursive(false), overwrite(false), relative_mode(false), absolute_mode(0),
     walk_is_pattern(false), in_matches(false), operand_at(0), match_at(0), match_count(0),
     scanned_total(0), tick_scanned(0), plan_cut(false), plan_bytes(0), check_at(0), look_was_directory(false)
{
}

FsMutateOperation::~FsMutateOperation()
{
   ReleasePlan();   // the walk gives back what it holds through this object, still whole here
   free(chmod_spec);
}

void FsMutateOperation::SetModeChange(struct mode_change *spec)
{
   free(chmod_spec);
   chmod_spec = spec;
}

FsMutateItem *FsMutateOperation::Append(const FsMutation &m)
{
   FsMutateItem *it = new FsMutateItem;
   it->m.kind = m.kind;
   it->m.path.set(m.path);
   it->m.path2.set(m.path2);
   it->m.parents = m.parents;
   it->m.mode = m.mode;
   items.append(it);
   return it;
}

void FsMutateOperation::DropPendingWork()
{
   ReleasePlan();
   look_set.unset();
   stage = ST_END;
}

// "~name" as "/~name": over HTTP both are the entry "~name" at the root, while
// fs_check_mutation_target() reads the first as a user's home.
static void root_tilde_name(xstring &path)
{
   if(path[0] == '~' && path[1] && path[1] != '/')
      path.set_substr(0, 0, "/");
}

// Whether the target may be changed, by the rules of fs_check_mutation_target()
// (and, on FTP, of fs_check_ftp_alias()); the session's own directory, where it is
// another one than the cwd, is guarded by the same rules, and so is the one of
// AlsoProtected() when the cwd was given to the operation. True: the answer cannot
// be given before the cwd and the home are known (a CONFLICT for that reason, or an
// acceptance with no home); the caller asks again after a listing has connected.
// With final_pass nothing is deferred: what the check says now stands.
bool FsMutateOperation::CheckProtect(const char *typed, const char *param, const char *cwd, const char *home,
                                     bool final_pass, ApiStatus *st) const
{
   *st = fs_check_mutation_target(typed, cwd, home, param);
   if(st->ok() && Backend()->SessionCwd()) {
      // `typed` counts from the cwd, so it is compared as an absolute path
      xstring target, own(Backend()->SessionCwd());
      PathKey(typed, target);
      root_tilde_name(target);
      root_tilde_name(own);
      *st = fs_check_mutation_target(target, own, home, param);
   }
   const char *also = Backend()->AlsoProtected();
   if(st->ok() && also) {
      xstring given(cwd), held(also);
      if(proto_is_http(Backend()->Protocol())) {
         root_tilde_name(given);
         root_tilde_name(held);
      }
      *st = fs_check_mutation_target(typed, given, home, param, held);
   }
   if(!final_pass && (st->code == LFTP_API_ERR_CONFLICT || (st->ok() && !api_has(home))))
      return true;
   if(!st->ok())
      return false;
   if(ftp)
      *st = fs_check_ftp_alias(typed, cwd, home, param, also);
   return false;
}

ApiStatus FsMutateOperation::Begin()
{
   ftp = proto_is_ftp(Backend()->Protocol());
   if(Backend()->IsLocal())
      return ApiStatus::Ok();   // nothing is learned later: the caller has checked with what it knows
   xstring_c cwd, home;
   Backend()->GetLocation(&cwd, &home);
   // A scan checks everything again once it has connected; what is refused already
   // does not start.
   for(int i = 0; i < operands.count(); i++) {
      const FsScanOperand &o = *operands[i];
      if(api_has(o.rest))
         continue;
      ApiStatus st;
      if(!CheckProtect(o.typed, field, api_nz(cwd), api_nz(home), false, &st) && !st.ok())
         return st;
   }
   for(int i = 0; i < items.count(); i++) {
      const FsMutateItem &it = *items[i];
      if(!it.protect)
         continue;
      ApiStatus st;
      if(CheckProtect(it.typed, it.field, api_nz(cwd), api_nz(home), false, &st))
         need_location = true;
      else if(!st.ok())
         return st;
   }
   return ApiStatus::Ok();
}

// ---------------------------------------------------------------------------
// Waiting for a listing
// ---------------------------------------------------------------------------

// Always a fresh listing: a cached one could hide a change, and would not connect.
// from_server: the name is asked about on the server, not read from its parent's index.
ApiStatus FsMutateOperation::StartLook(const char *path, bool itself, unsigned need, bool from_server)
{
   look_set.unset();
   look_ok = false;
   if(from_server)
      Backend()->SetNameFromServer();
   ApiStatus st = Backend()->StartList(path, itself, true, need);
   if(st.ok())
      look_started = true;
   return st;
}

// True when the listing has ended (look_ok says whether it worked).
bool FsMutateOperation::PollLook()
{
   ApiStatus err;
   fs_poll_t r = Backend()->Poll(&err);
   if(r == FS_PENDING)
      return false;
   look_started = false;
   if(r == FS_FAILED) {
      look_ok = false;
      look_err = err;
      return true;
   }
   look_was_directory = false;
   look_set = Backend()->TakeList(&look_was_directory);
   look_ok = look_set.get() != 0;
   if(!look_ok)
      look_err = ApiStatus::Error(LFTP_API_ERR_INTERNAL, "the listing has no result");
   return true;
}

static bool entry_is(const FileInfo &fi, FileInfo::type t)
{
   return fi.Has(FileInfo::TYPE) && fi.filetype == t;
}

// An existing part of a mkdir -p path. The last part must be a directory; an earlier one
// a directory or a link, and the next mkdir proves which. Anything else, a file, a
// redirect, a part of unknown type, blocks the path. On HTTP a name the index lists
// without a "/" may still be a collection: PART_ASK says the server must be asked.
enum part_t { PART_OK, PART_ASK, PART_BAD };

static part_t judge_part(const FileInfo &fi, bool last, bool may_ask)
{
   if(entry_is(fi, FileInfo::DIRECTORY))
      return PART_OK;
   if(entry_is(fi, FileInfo::SYMLINK) && !last)
      return PART_OK;
   if(entry_is(fi, FileInfo::NORMAL) && may_ask)
      return PART_ASK;
   return PART_BAD;
}

static ApiStatus part_blocked()
{
   return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "a part of the path exists and is not a directory", "path");
}

// ---------------------------------------------------------------------------
// Items
// ---------------------------------------------------------------------------

void FsMutateOperation::NextItem()
{
   cur++;
   tick_items++;
   stage = ST_ITEM;
   run_started = false;
   look_started = false;
   look_set.unset();
}

void FsMutateOperation::ItemOk()
{
   Record().items_ok++;
   NextItem();
}

void FsMutateOperation::ItemFail(const ApiStatus &st)
{
   if(Cur().planned)
      BlockAbove(Cur().key, false);
   AddItemError(Cur().label, st);
   if(!failed) {
      failed = true;
      first_error = st;
   }
   NextItem();
}

// One poll of the change that is running. True when it has ended, in either way.
bool FsMutateOperation::PollRun()
{
   ApiStatus err;
   fs_poll_t r = Backend()->Poll(&err);
   if(r == FS_PENDING)
      return false;
   run_started = false;
   if(r == FS_READY) {
      ItemOk();
      return true;
   }
   // A mkdir that the server refused: perhaps the directory is there already.
   if(Cur().m.kind == FsMutation::MAKE_DIR && !Backend()->IsLocal()) {
      run_error = err;
      stage = ST_AFTER_MKDIR;
      look_started = false;
      return true;
   }
   ItemFail(err);
   return true;
}

// Takes a change that has ended; starts nothing (a paused operation relies on that).
void FsMutateOperation::Settle()
{
   if(!IsRunning() || !run_started)
      return;
   if(stage == ST_RUN)
      PollRun();
   else if(stage == ST_COMP_RUN)
      PollComp();
}

// Learns the cwd and home with a listing of the first target, which connects.
bool FsMutateOperation::StageStart()
{
   if(scan_mode) {
      stage = api_has(dest_resolved) ? ST_DEST : ST_SCAN_OPERAND;   // the scan connects
      return true;
   }
   if(!need_location) {
      stage = ST_ITEM;
      return true;
   }
   for(int i = 0; i < items.count(); i++) {
      if(!items[i]->protect)
         continue;
      ApiStatus st = StartLook(items[i]->m.path, true, 0);
      if(!st.ok()) {
         Finish(st);
         return false;
      }
      stage = ST_LOCATE;
      return true;
   }
   stage = ST_ITEM;
   return true;
}

// The home is known now (if the server tells): every target is checked again,
// before the first change.
bool FsMutateOperation::StageLocate()
{
   if(!PollLook())
      return false;
   look_set.unset();
   xstring_c cwd, home;
   Backend()->GetLocation(&cwd, &home);
   for(int i = 0; i < items.count(); i++) {
      const FsMutateItem &it = *items[i];
      if(!it.protect)
         continue;
      ApiStatus st;
      CheckProtect(it.typed, it.field, api_nz(cwd), api_nz(home), true, &st);
      if(!st.ok()) {
         Finish(st);
         return false;
      }
   }
   // A listing that failed, and left the home unknown, did not even connect; a missing
   // target is no reason to stop (the item reports it in its turn).
   if(!look_ok && !api_has(home) && look_err.code != LFTP_API_ERR_NOT_FOUND) {
      Finish(look_err);
      return false;
   }
   stage = ST_ITEM;
   return true;
}

static void add_components(const char *path, StringSet &out_prefixes, StringSet &out_names, bool *absolute)
{
   *absolute = path[0] == '/';
   xstring prefix(*absolute ? "/" : "");
   const char *p = path;
   while(*p) {
      while(*p == '/')
         p++;
      if(!*p)
         break;
      const char *end = strchr(p, '/');
      size_t len = end ? static_cast<size_t>(end - p) : strlen(p);
      xstring name;
      name.nset(p, static_cast<int>(len));
      p += len;
      if(!strcmp(name, "."))
         continue;
      xstring next;
      fs_join(prefix, name, next);
      out_prefixes.Append(next);
      out_names.Append(name);
      prefix.set(next);
   }
}

bool FsMutateOperation::StageItem()
{
   if(cur >= items.count()) {
      stage = ST_END;
      return true;
   }
   FsMutateItem &it = Cur();
   const bool local = Backend()->IsLocal();
   const char *proto = Backend()->Protocol();
   run_started = false;
   look_started = false;
   in_listing = false;
   in_listing_file = false;
   if(it.planned)
      return StagePlanned();
   switch(it.m.kind) {
   case FsMutation::CHANGE_MODE:
      // A server's chmod follows a symlink: every remote change looks at the item first, in
      // the listing of the directory that holds it.
      stage = local ? (it.relative_mode ? ST_PRELIST : ST_RUN) : ST_CHM_PARENT;
      break;
   case FsMutation::REMOVE_FILE:
      // HTTP would delete a directory (and what is below it) for a plain DELETE, and
      // FISH `rm -f` succeeds for a name that is not there: ask first.
      stage = (!local && (proto_is_http(proto) || proto_is_fish(proto))) ? ST_PRELIST : ST_RUN;
      break;
   case FsMutation::RENAME:
   case FsMutation::HARD_LINK:
   case FsMutation::SYM_LINK:
      stage = !it.target_absent ? ST_RUN : (local ? ST_TGT_LOOK : ST_TGT_PARENT);
      break;
   case FsMutation::MAKE_DIR:
      if(!local && it.m.parents && !proto_makes_parents(proto)) {
         comps.Empty();
         comp_names.Empty();
         add_components(it.m.path, comps, comp_names, &comps_absolute);
         ci = 0;
         comp_probe = false;
         stage = comps.Count() > 0 ? ST_COMP : ST_RUN;
      } else {
         stage = ST_RUN;
      }
      break;
   default:
      stage = ST_RUN;
      break;
   }
   return true;
}

// An entry of a scan: the listing that showed it is where its type comes from, so
// nothing about it is looked up again. HTTP is the exception (an index shows a collection
// or a redirect as a plain name): the server is asked before a DELETE of a "file".
bool FsMutateOperation::StagePlanned()
{
   FsMutateItem &it = Cur();
   if(!it.refused.ok()) {
      ItemFail(it.refused);
      return true;
   }
   if(it.directory && blocked.exists(xstring::get_tmp(it.key))) {
      ItemFail(ApiStatus::Error(LFTP_API_ERR_CONFLICT, "not attempted: an entry below it failed", "path"));
      return true;
   }
   switch(it.m.kind) {
   case FsMutation::REMOVE_FILE:
      stage = proto_is_http(Backend()->Protocol()) ? ST_PRELIST : ST_RUN;
      break;
   case FsMutation::CHANGE_MODE:
      if(it.relative_mode)
         return PlanMode(it.directory, it.has_mode, it.old_mode);
      stage = ST_RUN;
      break;
   case FsMutation::RENAME:
      return StageRename();
   default:
      stage = ST_RUN;
      break;
   }
   return true;
}

// mmv: the rules that hold before the target is looked up.
bool FsMutateOperation::StageRename()
{
   FsMutateItem &it = Cur();
   xstring parent, leaf, target_key, dest_key;
   fs_split(it.m.path2, parent, leaf);
   PathKey(it.m.path2, target_key);
   PathKey(dest_resolved, dest_key);
   const char *key = it.key;
   const size_t len = strlen(key);
   if(!strcmp(dest_key, key)
      || (!strncmp(dest_key, key, len) && (dest_key[static_cast<int>(len)] == '/' || !strcmp(key, "/")))) {
      ItemFail(ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "the match is the destination or holds it", "patterns"));
      return true;
   }
   if(!strcmp(target_key, key)) {
      ItemFail(ApiStatus::Error(LFTP_API_ERR_CONFLICT, "the source is the target", "dest_dir"));
      return true;
   }
   if(taken.exists(leaf)) {
      ItemFail(ApiStatus::Error(LFTP_API_ERR_CONFLICT, "another match has been moved to this name", "dest_dir"));
      return true;
   }
   // The destination's listing stands for the listing of the target's parent; the
   // target itself is still looked up now.
   const int there = static_cast<unsigned char>(dest_names.lookup(leaf));
   in_listing = there != 0;
   in_listing_file = there == 2;
   // On HTTP an index lists a redirect as a plain name: the source is asked about first.
   stage = proto_is_http(Backend()->Protocol()) ? ST_PRELIST : ST_TGT_LOOK;
   return true;
}

bool FsMutateOperation::StagePrelist()
{
   FsMutateItem &it = Cur();
   if(!look_started) {
      // On HTTP an index lists a collection or a redirect as a plain name: the item is
      // asked about before a DELETE (which takes a collection with all below it) and
      // before the MOVE of a planned rename.
      const bool from_server = (it.m.kind == FsMutation::REMOVE_FILE || it.m.kind == FsMutation::RENAME)
                               && proto_is_http(Backend()->Protocol());
      const unsigned need = it.m.kind == FsMutation::CHANGE_MODE ? static_cast<unsigned>(FileInfo::MODE) : 0u;
      ApiStatus st = StartLook(it.m.path, true, need, from_server);
      if(!st.ok()) {
         ItemFail(st);
         return true;
      }
   }
   if(!PollLook())
      return false;
   if(!look_ok) {
      if((it.m.kind == FsMutation::REMOVE_FILE || it.m.kind == FsMutation::RENAME)
         && proto_is_http(Backend()->Protocol()) && Backend()->ListWasRedirected()) {
         // A redirect is no plain file (a link, or a collection under another name).
         ItemFail(ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "the server redirects this path: it is not a plain file",
                                   "path"));
         return true;
      }
      ItemFail(look_err);
      return true;
   }
   FileInfo *fi = look_set->count() > 0 ? (*look_set)[0] : 0;
   if(!fi) {
      ItemFail(ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such file", "path"));
      return true;
   }
   if(it.m.kind == FsMutation::REMOVE_FILE) {
      const char *proto = Backend()->Protocol();
      if(proto_is_http(proto) && it.planned && recursive && entry_is(*fi, FileInfo::DIRECTORY)) {
         // The listing showed a file, so the walk did not go in.
         ItemFail(ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT,
            "the server's index lists this collection as a file: it was not walked, and nothing of it is removed", "path"));
         return true;
      }
      if(proto_is_http(proto) && !entry_is(*fi, FileInfo::NORMAL)) {
         // Only a plain file: a DELETE of anything else may take a whole tree with it.
         ItemFail(ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT,
                                   "the path is not a plain file: a directory is removed with rm and recursive", "path"));
         return true;
      }
      if(entry_is(*fi, FileInfo::DIRECTORY)) {
         ItemFail(ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "the path is a directory: use rmdir", "path"));
         return true;
      }
      stage = ST_RUN;
      return true;
   }
   if(it.m.kind == FsMutation::RENAME) {
      // A file, or a collection, which is moved whole.
      if(!entry_is(*fi, FileInfo::NORMAL) && !entry_is(*fi, FileInfo::DIRECTORY)) {
         ItemFail(ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT,
                                   "the path is not a plain file or a directory", "path"));
         return true;
      }
      stage = ST_TGT_LOOK;
      return true;
   }
   // CHANGE_MODE, local with a relative mode: the old mode is needed.
   return PlanChmod(*fi);
}

// The change of a mode, planned from the entry that is to be changed: a remote one only
// from the entry of the parent's listing. A symbolic link is not changed (a server's chmod
// passes it on to what it points at).
bool FsMutateOperation::PlanChmod(const FileInfo &fi)
{
   FsMutateItem &it = Cur();
   // A FIFO, socket or device is changed like a file: it has no type of lftp's.
   if(!Backend()->IsLocal() && fs_entry_type(fi, false) != LFTP_API_FS_TYPE_OTHER) {
      if(!fi.Has(FileInfo::TYPE) || fi.filetype == FileInfo::UNKNOWN) {
         ItemFail(ApiStatus::Error(LFTP_API_ERR_REMOTE_PROTOCOL, "the server does not report the type of the path",
                                   "path"));
         return true;
      }
      if(fi.filetype != FileInfo::NORMAL && fi.filetype != FileInfo::DIRECTORY) {
         ItemFail(ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT,
                                   "the path is not a file or a directory: a symbolic link is not changed", "path"));
         return true;
      }
      if(!it.relative_mode) {
         stage = ST_RUN;
         return true;
      }
   }
   return PlanMode(entry_is(fi, FileInfo::DIRECTORY), fi.Has(FileInfo::MODE),
                   fi.Has(FileInfo::MODE) ? static_cast<unsigned>(fi.mode & 07777) : 0);
}

// The new mode of a relative change ("X" and the special bits differ for a directory).
bool FsMutateOperation::PlanMode(bool is_directory, bool mode_known, unsigned old_bits)
{
   FsMutateItem &it = Cur();
   if(!mode_known) {
      ItemFail(ApiStatus::Error(LFTP_API_ERR_REMOTE_PROTOCOL, "the server does not report the old mode", "path"));
      return true;
   }
   const mode_t old_mode = static_cast<mode_t>(old_bits);
   const mode_t new_mode = static_cast<mode_t>(mode_adjust(old_mode, is_directory, 022, chmod_spec, 0) & 07777);
   if(it.no_special_bits && (new_mode & 06000 & ~old_mode)) {
      ItemFail(ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "the setuid and setgid bits cannot be set", "mode"));
      return true;
   }
   it.m.mode = new_mode;
   stage = ST_RUN;
   return true;
}

bool FsMutateOperation::StageChmodParent()
{
   FsMutateItem &it = Cur();
   xstring parent, leaf;
   fs_split(it.m.path, parent, leaf);
   if(!look_started) {
      Backend()->SetListForChange(false);
      ApiStatus st = StartLook(parent.length() > 0 ? parent.get() : ".", false, FileInfo::MODE);
      if(!st.ok()) {
         ItemFail(st);
         return true;
      }
   }
   if(!PollLook())
      return false;
   if(!look_ok) {
      ItemFail(look_err);   // the parent is not listed: the type of the name is not known
      return true;
   }
   if(ParentIsNoDirectory("path") || ParentListingRefused())
      return true;
   // Such a listing may call a link a directory, and chmod follows links.
   if(look_set->HasRejectedLines()) {
      ItemFail(ApiStatus::Error(LFTP_API_ERR_REMOTE_PROTOCOL,
         "the listing has lines which were not understood: the mode is not changed", "path"));
      return true;
   }
   for(int i = 0; i < look_set->count(); i++) {
      const FileInfo &fi = *(*look_set)[i];
      if(fi.name && !strcmp(fi.name, leaf))
         return PlanChmod(fi);
   }
   stage = ST_CHM_LOOK;
   return true;
}

// The listing of the parent lacks the name. A lookup of the path describes what a link points
// at (CWD, `ls -lLd`, STAT), so it may only tell "not there" from "there, and not known".
bool FsMutateOperation::StageChmodLook()
{
   FsMutateItem &it = Cur();
   if(!look_started) {
      ApiStatus st = StartLook(it.m.path, true, 0);
      if(!st.ok()) {
         ItemFail(st);
         return true;
      }
   }
   if(!PollLook())
      return false;
   if(look_ok && look_set->count() > 0) {
      ItemFail(ApiStatus::Error(LFTP_API_ERR_REMOTE_PROTOCOL,
                                "the server does not list this path, so its type is not known", "path"));
   } else if(look_ok || look_err.code == LFTP_API_ERR_NOT_FOUND) {
      ItemFail(ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such file", "path"));
   } else {
      ItemFail(look_err);
   }
   return true;
}

// The target's parent must list, and must not hold the name.
bool FsMutateOperation::StageTargetParent()
{
   FsMutateItem &it = Cur();
   xstring parent, leaf;
   fs_split(it.m.path2, parent, leaf);
   if(!look_started) {
      Backend()->SetListForChange(false);
      ApiStatus st = StartLook(parent.length() > 0 ? parent.get() : ".", false, 0);
      if(!st.ok()) {
         ItemFail(st);
         return true;
      }
   }
   if(!PollLook())
      return false;
   if(!look_ok) {
      ItemFail(look_err);   // not listed: nothing proves that the target is not there
      return true;
   }
   if(ParentIsNoDirectory("to") || ParentListingRefused())
      return true;
   for(int i = 0; i < look_set->count(); i++) {
      const FileInfo &fi = *(*look_set)[i];
      if(fi.name && !strcmp(fi.name, leaf)) {
         in_listing = true;
         in_listing_file = entry_is(fi, FileInfo::NORMAL);
      }
   }
   stage = ST_TGT_LOOK;
   return true;
}

bool FsMutateOperation::StageTargetLook()
{
   FsMutateItem &it = Cur();
   // On HTTP an index lists a collection or a redirect as a plain name, and a MOVE that
   // replaces the target takes a collection with all below it: the server is asked.
   const bool replace_http = proto_is_http(Backend()->Protocol()) && it.overwrite && it.m.kind == FsMutation::RENAME;
   if(!look_started) {
      ApiStatus st = StartLook(it.m.path2, true, 0, replace_http);
      if(!st.ok()) {
         ItemFail(st);
         return true;
      }
   }
   if(!PollLook())
      return false;
   bool exists = false, is_file = false;
   if(look_ok && look_set->count() > 0) {
      exists = true;
      is_file = entry_is(*(*look_set)[0], FileInfo::NORMAL);
   } else if(!look_ok && replace_http && Backend()->ListWasRedirected()) {
      exists = true;   // a redirect: something is there, and it is no plain file
   } else if(!look_ok && look_err.code != LFTP_API_ERR_NOT_FOUND) {
      ItemFail(look_err);   // refused, or the connection failed: absent is not proved
      return true;
   }
   if(!exists && in_listing) {
      exists = true;
      is_file = in_listing_file && !replace_http;   // the index alone does not prove a plain file
   }
   const char *tproto = Backend()->Protocol();
   if(exists && is_file && !Backend()->IsLocal() && (proto_is_ftp(tproto) || proto_is_fish(tproto)) && !in_listing_file) {
      // CWD and `ls -lLd` describe what a link points at: only the listing of the parent shows a
      // plain file, and a name that listing leaves out is not replaced.
      is_file = false;
   }
   if(exists && !(it.overwrite && it.m.kind == FsMutation::RENAME && is_file)) {
      ItemFail(ApiStatus::Error(LFTP_API_ERR_CONFLICT, "the target exists", "to"));
      return true;
   }
   if(exists && !strcmp(Backend()->Protocol(), "sftp")) {
      // The rename is sent without the overwrite flag (a version below 5 has none, and
      // the only other way is to delete the target first, which would lose it if the
      // rename then failed): the server would refuse, so do not send it.
      ItemFail(ApiStatus::Error(LFTP_API_ERR_REMOTE_PROTOCOL, "SFTP cannot replace an existing file", "to"));
      return true;
   }
   stage = ST_RUN;
   return true;
}

bool FsMutateOperation::StageRun()
{
   FsMutateItem &it = Cur();
   if(!run_started) {
      // Everything has been checked: this is the first thing that is sent.
      it.m.replace = it.overwrite;
      ApiStatus st = Backend()->StartMutation(it.m);
      if(!st.ok()) {
         ItemFail(st);
         return true;
      }
      run_started = true;
      if(it.planned && it.m.kind == FsMutation::RENAME) {
         xstring parent, leaf;
         fs_split(it.m.path2, parent, leaf);
         taken.add(leaf, 1);
      }
   }
   if(!PollRun())
      return false;
   return true;
}

bool FsMutateOperation::StageAfterMkdir()
{
   FsMutateItem &it = Cur();
   if(!look_started) {
      ApiStatus st = StartLook(it.m.path, true, 0);
      if(!st.ok()) {
         ItemFail(run_error);
         return true;
      }
   }
   if(!PollLook())
      return false;
   if(look_ok && look_set->count() > 0) {
      if(entry_is(*(*look_set)[0], FileInfo::DIRECTORY) && it.m.parents)
         ItemOk();
      else if(entry_is(*(*look_set)[0], FileInfo::DIRECTORY))
         ItemFail(ApiStatus::Error(LFTP_API_ERR_CONFLICT, "the directory exists", "path"));
      else
         ItemFail(ApiStatus::Error(LFTP_API_ERR_CONFLICT, "the path exists and is not a directory", "path"));
      return true;
   }
   ItemFail(run_error);   // not there: the first answer was the real one
   return true;
}

// mkdir -p where the protocol cannot do it (FISH, HTTP): the components one by one.
bool FsMutateOperation::StageComp()
{
   if(ci >= comps.Count()) {
      ItemOk();
      return true;
   }
   const bool http = proto_is_http(Backend()->Protocol());
   if(!look_started) {
      ApiStatus st = StartLook(comps[ci], true, 0, comp_probe);
      if(!st.ok()) {
         ItemFail(st);
         return true;
      }
   }
   if(!PollLook())
      return false;
   if(look_ok && look_set->count() > 0) {
      switch(judge_part(*(*look_set)[0], ci + 1 >= comps.Count(), http && !comp_probe)) {
      case PART_OK:
         ci++;   // there (a directory, or a link that may lead to one)
         comp_probe = false;
         break;
      case PART_ASK:
         comp_probe = true;   // the same part again, asked of the server itself
         break;
      default:
         ItemFail(part_blocked());
         break;
      }
      return true;
   }
   if(!look_ok && comp_probe && Backend()->ListWasRedirected()) {
      ItemFail(part_blocked());   // a redirect: something else than a directory is there
      return true;
   }
   if(!look_ok && look_err.code != LFTP_API_ERR_NOT_FOUND) {
      ItemFail(look_err);
      return true;
   }
   // Not found, which a refusal also looks like: the parent has to list without it.
   stage = ST_COMP_PARENT;
   return true;
}

bool FsMutateOperation::StageCompParent()
{
   if(!look_started) {
      const char *parent = ci > 0 ? comps[ci - 1] : (comps_absolute ? "/" : ".");
      ApiStatus st = StartLook(parent, false, 0);
      if(!st.ok()) {
         ItemFail(st);
         return true;
      }
   }
   if(!PollLook())
      return false;
   if(!look_ok) {
      ItemFail(look_err);
      return true;
   }
   if(ParentListingRefused())
      return true;
   for(int i = 0; i < look_set->count(); i++) {
      const FileInfo &fi = *(*look_set)[i];
      if(fi.name && !strcmp(fi.name, comp_names[ci])) {
         // listed after all
         const part_t v = judge_part(fi, ci + 1 >= comps.Count(),
                                     proto_is_http(Backend()->Protocol()) && !comp_probe);
         if(v == PART_BAD) {
            ItemFail(part_blocked());
            return true;
         }
         if(v == PART_OK) {
            ci++;
            comp_probe = false;
         } else {
            comp_probe = true;
         }
         stage = ST_COMP;
         return true;
      }
   }
   stage = ST_COMP_RUN;
   return true;
}

bool FsMutateOperation::StageCompRun()
{
   if(!run_started) {
      FsMutation m;
      m.kind = FsMutation::MAKE_DIR;
      m.path.set(comps[ci]);
      m.parents = false;
      ApiStatus st = Backend()->StartMutation(m);
      if(!st.ok()) {
         ItemFail(st);
         return true;
      }
      run_started = true;
   }
   return PollComp();
}

// One poll of the mkdir of a component. The last one that is made finishes the item.
bool FsMutateOperation::PollComp()
{
   ApiStatus err;
   fs_poll_t r = Backend()->Poll(&err);
   if(r == FS_PENDING)
      return false;
   run_started = false;
   if(r == FS_FAILED) {
      ItemFail(err);
      return true;
   }
   ci++;
   comp_probe = false;
   stage = ST_COMP;
   if(ci >= comps.Count())
      ItemOk();
   return true;
}

void FsMutateOperation::StageEnd()
{
   ReleasePlan();
   if(failed)
      Finish(first_error);
   else
      Finish(ApiStatus::Ok());
}

void FsMutateOperation::Tick()
{
   tick_items = 0;
   tick_scanned = 0;
   for(;;) {
      if(!IsRunning() || !Backend())
         return;
      if(tick_items >= mutations_per_tick)
         return;   // the next tick goes on
      bool go = true;
      switch(stage) {
      case ST_START:
         go = StageStart();
         break;
      case ST_LOCATE:
         go = StageLocate();
         break;
      case ST_ITEM:
         go = StageItem();
         break;
      case ST_PRELIST:
         go = StagePrelist();
         break;
      case ST_CHM_PARENT:
         go = StageChmodParent();
         break;
      case ST_CHM_LOOK:
         go = StageChmodLook();
         break;
      case ST_TGT_PARENT:
         go = StageTargetParent();
         break;
      case ST_TGT_LOOK:
         go = StageTargetLook();
         break;
      case ST_RUN:
         go = StageRun();
         break;
      case ST_AFTER_MKDIR:
         go = StageAfterMkdir();
         break;
      case ST_COMP:
         go = StageComp();
         break;
      case ST_COMP_PARENT:
         go = StageCompParent();
         break;
      case ST_COMP_RUN:
         go = StageCompRun();
         break;
      case ST_DEST:
         go = StageDest();
         break;
      case ST_SCAN_OPERAND:
         go = StageScanOperand();
         break;
      case ST_SCAN_ITSELF:
         go = StageScanItself();
         break;
      case ST_SCAN_PARENT:
         go = StageScanParent();
         break;
      case ST_SCAN_MISSING:
         go = StageScanMissing();
         break;
      case ST_SCAN_WALK:
         go = StageScanWalk();
         break;
      case ST_SCAN_MATCH:
         go = StageScanMatch();
         break;
      case ST_CHECK:
         go = StageCheck();
         break;
      case ST_END:
      default:
         StageEnd();
         return;
      }
      if(!go)
         return;
   }
}

} // namespace lftp_api
