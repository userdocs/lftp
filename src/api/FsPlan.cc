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

// The first phase of rm -r, mrm, mmv and chmod -R (FsMutateOperation): the operands
// are turned into the list of changes. Nothing here changes anything.

#include <config.h>
#include <string.h>
#include "api/FsMutate.h"
#include "api/ApiText.h"
#include "api/FsPath.h"

namespace lftp_api {

// Targets checked against the cwd, home and roots in one tick; entries after which
// the scan waits for the next tick.
static const int checks_per_tick = 256;
static const long scanned_per_tick = 256;

static bool proto_is_http(const char *p)
{
   return !strcmp(p, "http") || !strcmp(p, "https") || !strcmp(p, "hftp");
}

static ApiStatus plan_too_large()
{
   return ApiStatus::Error(LFTP_API_ERR_PAYLOAD_TOO_LARGE, "a limit was reached: nothing has been changed", "limits");
}

static ApiStatus not_attempted()
{
   return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "not attempted: an entry below it failed", "path");
}

static ApiStatus vms_name()
{
   return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "an entry has a name that a VMS server reads as a directory", "path");
}

static long long text_size(const char *s)
{
   return static_cast<long long>(strlen(api_nz(s))) + 1;
}

void FsMutateOperation::SetScan(bool recurse, bool overwrite_files, FsTargetRules *target_rules, const char *param)
{
   scan_mode = true;
   recursive = recurse;
   overwrite = overwrite_files;
   rules = target_rules;
   field.set(param);
}

void FsMutateOperation::SetScanMode(bool relative, mode_t absolute)
{
   relative_mode = relative;
   absolute_mode = absolute;
}

void FsMutateOperation::SetDestination(const char *typed, const char *resolved)
{
   dest_typed.set(typed);
   dest_resolved.set(resolved);
}

void FsMutateOperation::AddOperand(const FsScanOperand &operand)
{
   FsScanOperand *o = new FsScanOperand;
   o->typed.set(operand.typed);
   o->resolved.set(operand.resolved);
   o->rest.set(operand.rest);
   o->dirs_only = operand.dirs_only;
   operands.append(o);
}

// The plan and what it needed goes: the walk first (it gives back its listings).
void FsMutateOperation::ReleasePlan()
{
   if(!scan_mode)
      return;
   if(walk.get()) {
      walk->Abandon();
      walk.unset();
   }
   items.truncate();
   planned.empty();
   blocked.empty();
   dest_names.empty();
   taken.empty();
   checks.truncate();
   match_dirs.truncate();
   Uncharge(plan_bytes);
   plan_bytes = 0;
}

// Ends the operation before anything has been changed. The caller returns false.
void FsMutateOperation::Stop(const ApiStatus &st)
{
   const ApiStatus why = st;   // st may belong to what is released here
   ReleasePlan();
   look_set.unset();
   stage = ST_END;
   Finish(why);
}

bool FsMutateOperation::TakePlanMemory(long long bytes)
{
   if(plan_cut || !Charge(bytes)) {
      plan_cut = true;
      return false;
   }
   plan_bytes += bytes;
   return true;
}

// A path as text that is the same for every way of writing it: absolute where the cwd
// (and, for "~", the home) is known, without "." and empty components. Only compared,
// never sent.
void FsMutateOperation::PathKey(const char *path, xstring &out) const
{
   path = api_nz(path);
   xstring full;
   if(path[0] == '/') {
      full.set(path);
   } else {
      xstring_c cwd, home;
      Backend()->GetLocation(&cwd, &home);
      if((path[0] == '~' && (!path[1] || path[1] == '/')) || !api_has(cwd)) {
         full.set(path);
      } else {
         full.set(cwd);
         full.append('/');
         full.append(path);
      }
      const char *f = full.get();
      if(f[0] == '~' && (!f[1] || f[1] == '/') && api_has(home) && home.get()[0] == '/') {
         xstring expanded;
         expanded.set(home);
         expanded.append(f + 1);
         full.set(expanded);
      }
   }
   out.set(full.get()[0] == '/' ? "/" : "");
   const char *p = full.get();
   while(*p) {
      while(*p == '/')
         p++;
      if(!*p)
         break;
      const char *end = strchr(p, '/');
      const size_t len = end ? static_cast<size_t>(end - p) : strlen(p);
      if(!(len == 1 && p[0] == '.')) {
         if(out.length() > 0 && !out.ends_with("/"))
            out.append('/');
         out.append(p, len);
      }
      p += len;
   }
}

// Something below these directories has failed: none of them is changed.
void FsMutateOperation::BlockAbove(const char *key, bool with_itself)
{
   xstring p;
   p.set(key);
   if(with_itself)
      blocked.add(p, 1);
   for(;;) {
      const char *slash = strrchr(p.get(), '/');
      if(!slash)
         return;
      if(slash == p.get()) {
         if(p.length() <= 1)
            return;
         p.truncate(1);
      } else {
         p.truncate(static_cast<size_t>(slash - p.get()));
      }
      if(blocked.exists(p))
         return;
      blocked.add(p, 1);
   }
}

// Takes `it`. An entry that is planned already is kept in its place, and takes over a
// failure that the second way to it found.
void FsMutateOperation::AddPlanned(FsMutateItem *it)
{
   xstring key;
   key.set(it->key);
   if(planned.exists(key)) {
      FsMutateItem *have = items[planned.lookup(key) - 1].get_non_const();
      if(!it->refused.ok() && have->refused.ok())
         have->refused = it->refused;
      if(it->directory)
         have->directory = true;
      if(!have->refused.ok())
         BlockAbove(key, false);
      delete it;
      return;
   }
   // The entry, its texts, and the key once more in the table of duplicates.
   const long long bytes = static_cast<long long>(sizeof(FsMutateItem)) + text_size(it->m.path)
                         + text_size(it->m.path2) + text_size(it->label) + 2 * text_size(it->key);
   if(!TakePlanMemory(bytes)) {
      delete it;
      return;
   }
   items.append(it);
   planned.add(key, items.count());
   if(!it->refused.ok())
      BlockAbove(key, false);
}

// One entry of the plan. `not_whole` is not Ok for a directory that was not read
// completely or holds something that cannot be changed.
void FsMutateOperation::PlanEntry(const FsScanNode &node, const ApiStatus &not_whole, bool is_operand)
{
   if(plan_cut)
      return;
   const lftp_api_fs_op_kind_t op = Record().kind;
   const bool local = Backend()->IsLocal();
   xstring key;
   if(!node.operable) {
      // Never sent. The item error names the directory that holds it, not the name.
      FsMutateItem *it = new FsMutateItem;
      it->planned = true;
      it->m.kind = FsMutation::REMOVE_FILE;
      it->label.set(node.holder_path);
      PathKey(node.holder_resolved, key);
      BlockAbove(key, true);
      key.append('\n');
      key.append(node.raw_name);
      it->key.set(key);
      it->refused = fs_name_is_operable(node.raw_name, local)
         ? vms_name()
         : ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "an entry has a name that cannot be sent", "path");
      AddPlanned(it);
      return;
   }
   const bool directory = node.type == LFTP_API_FS_TYPE_DIRECTORY;
   if(op == LFTP_API_FS_CHMOD && node.type == LFTP_API_FS_TYPE_SYMLINK && !is_operand)
      return;   // a link below an operand is left alone
   FsMutateItem *it = new FsMutateItem;
   it->planned = true;
   it->field.set(field);
   it->label.set(node.path);
   it->m.path.set(node.resolved);
   PathKey(node.resolved, key);
   it->key.set(key);
   if(node.type == LFTP_API_FS_TYPE_REDIRECT) {
      it->refused = ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT,
                                     "the server redirects this path: it is not a plain file", "path");
   } else if(node.type == LFTP_API_FS_TYPE_UNKNOWN) {
      it->refused = ApiStatus::Error(LFTP_API_ERR_REMOTE_PROTOCOL, "the server does not report the type of the path",
                                     "path");
   }
   if(op == LFTP_API_FS_MMV) {
      it->m.kind = FsMutation::RENAME;
      xstring parent, leaf, to;
      fs_split(node.resolved, parent, leaf);
      fs_join(dest_resolved, leaf, to);
      it->m.path2.set(to);
      it->overwrite = overwrite;
      it->target_absent = true;
   } else if(op == LFTP_API_FS_CHMOD) {
      it->m.kind = FsMutation::CHANGE_MODE;
      it->m.mode = absolute_mode;
      it->relative_mode = relative_mode;
      it->no_special_bits = local;
      it->has_mode = node.has_mode;
      it->old_mode = node.mode;
      it->directory = directory;
      if(node.type == LFTP_API_FS_TYPE_SYMLINK) {
         it->refused = ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT,
            "the path is not a file or a directory: a symbolic link is not changed", "path");
      }
   } else if(directory && recursive) {
      it->m.kind = FsMutation::REMOVE_DIR;
      it->directory = true;
   } else {
      it->m.kind = FsMutation::REMOVE_FILE;
      if(directory) {
         it->refused = ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT,
                                        "the path is a directory: it is removed only with recursive", "path");
      }
   }
   if(it->refused.ok() && !not_whole.ok())
      it->refused = not_whole;
   AddPlanned(it);
}

bool FsMutateOperation::AddCheck(const FsScanNode &node)
{
   if(!TakePlanMemory(static_cast<long long>(sizeof(Check)) + text_size(node.path) + text_size(node.resolved)))
      return false;
   Check *c = new Check;
   c->typed.set(node.path);
   c->resolved.set(node.resolved);
   checks.append(c);
   return true;
}

// ---------------------------------------------------------------------------
// What a walk reports
// ---------------------------------------------------------------------------

bool FsMutateOperation::Visit(const FileInfo &fi, const FsScanNode &node)
{
   const bool directory = node.operable && node.type == LFTP_API_FS_TYPE_DIRECTORY;
   if(walk_is_pattern) {
      // A pattern that ends in '/' takes directories, and never a link to one.
      if(operands[operand_at]->dirs_only && node.operable
         && (node.type == LFTP_API_FS_TYPE_FILE || node.type == LFTP_API_FS_TYPE_SYMLINK
             || node.type == LFTP_API_FS_TYPE_OTHER))
         return true;
      match_count++;
      if(node.operable && !AddCheck(node))
         return false;
      if(directory && !Usable(fi.name)) {
         // Not entered either; StageCheck() ends the operation for this match.
         PlanEntry(node, vms_name(), false);
      } else if(directory && recursive) {
         // walked when the pattern has been expanded
         if(!TakePlanMemory(static_cast<long long>(sizeof(FsScanNode)) + text_size(node.path) + text_size(node.resolved)))
            return false;
         FsScanNode *m = new FsScanNode;
         fs_copy_node(*m, node);
         match_dirs.append(m);
      } else {
         PlanEntry(node, ApiStatus::Ok(), false);
      }
   } else if(!directory) {
      PlanEntry(node, ApiStatus::Ok(), false);   // a directory is planned by Leave()
   }
   return !plan_cut;
}

void FsMutateOperation::Leave(const FsScanNode &dir, bool whole)
{
   if(!dir.operable)
      return;   // counted when it was visited
   PlanEntry(dir, whole ? ApiStatus::Ok() : not_attempted(), false);
}

void FsMutateOperation::Failed(const FsScanNode &node, const ApiStatus &st)
{
   if(walk_is_pattern && pattern_error.ok())
      pattern_error = st;
   if(plan_cut || !node.operable)
      return;
   FsMutateItem *it = new FsMutateItem;
   it->planned = true;
   it->m.kind = FsMutation::REMOVE_FILE;   // never sent
   it->label.set(node.path);
   it->m.path.set(node.resolved);
   xstring key;
   PathKey(node.resolved, key);
   it->key.set(key);
   it->refused = st;
   // The reason why an entry could not be read is better than what was said of it before.
   if(planned.exists(key)) {
      items[planned.lookup(key) - 1].get_non_const()->refused = st;
      BlockAbove(key, false);
      delete it;
      return;
   }
   AddPlanned(it);
}

bool FsMutateOperation::Usable(const char *name)
{
   return !(ftp && fs_ftp_name_is_vms(name));
}

void FsMutateOperation::Unfollowed(const FsScanNode &node)
{
   if(pattern_error.ok()) {
      pattern_error = ApiStatus::Error(node.operable ? LFTP_API_ERR_REMOTE_PROTOCOL : LFTP_API_ERR_INVALID_ARGUMENT,
                                       "a directory on the way of a pattern cannot be entered", "path");
   }
   PlanEntry(node, ApiStatus::Ok(), false);
}

// ---------------------------------------------------------------------------
// Stages
// ---------------------------------------------------------------------------

// mmv: the destination has to list as a directory. Its names are kept.
bool FsMutateOperation::StageDest()
{
   if(!look_started) {
      Backend()->SetListForChange(false);
      ApiStatus st = StartLook(dest_resolved, false, 0);
      if(!st.ok()) {
         Stop(st);
         return false;
      }
   }
   if(!PollLook())
      return false;
   if(!look_ok) {
      Stop(look_err);
      return false;
   }
   if(!look_was_directory) {
      Stop(ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "dest_dir is not a directory", "dest_dir"));
      return false;
   }
   ApiStatus st = fs_check_listing(Backend()->Protocol(), *look_set, true);
   if(!st.ok()) {
      Stop(st);
      return false;
   }
   for(int i = 0; i < look_set->count(); i++) {
      const FileInfo &fi = *(*look_set)[i];
      if(!fi.name || !strcmp(fi.name, ".") || !strcmp(fi.name, ".."))
         continue;
      if(!TakePlanMemory(64 + text_size(fi.name))) {
         Stop(plan_too_large());
         return false;
      }
      dest_names.add(fi.name, fi.Has(FileInfo::TYPE) && fi.filetype == FileInfo::NORMAL ? 2 : 1);
   }
   look_set.unset();
   tick_items++;
   stage = ST_SCAN_OPERAND;
   return true;
}

bool FsMutateOperation::StageScanOperand()
{
   if(operand_at >= operands.count()) {
      check_at = 0;
      stage = ST_CHECK;
      return true;
   }
   const FsScanOperand &o = *operands[operand_at];
   look_started = false;
   if(api_has(o.rest)) {
      StartWalk(true);
      match_count = 0;
      match_at = 0;
      pattern_error = ApiStatus::Ok();
      ApiStatus st = walk->StartPattern(o.resolved, o.typed, o.rest, LFTP_API_FS_GLOB_ANY);
      if(!st.ok()) {
         Stop(st);
         return false;
      }
      stage = ST_SCAN_WALK;
      return true;
   }
   // Where a lookup follows links (FTP, FISH, SFTP), only the listing of the parent
   // tells what the name itself is.
   stage = (Backend()->IsLocal() || proto_is_http(Backend()->Protocol())) ? ST_SCAN_ITSELF : ST_SCAN_PARENT;
   return true;
}

bool FsMutateOperation::StageScanItself()
{
   if(!look_started) {
      ApiStatus st = StartLook(operands[operand_at]->resolved, true,
                               Record().kind == LFTP_API_FS_CHMOD ? static_cast<unsigned>(FileInfo::MODE) : 0u);
      if(!st.ok()) {
         Stop(st);
         return false;
      }
   }
   if(!PollLook())
      return false;
   if(!look_ok) {
      Stop(look_err);
      return false;
   }
   if(look_set->count() < 1) {
      Stop(ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such file", field));
      return false;
   }
   PlanOperand(*(*look_set)[0], look_was_directory);
   return IsRunning();
}

bool FsMutateOperation::StageScanParent()
{
   xstring parent, leaf;
   fs_split(operands[operand_at]->resolved, parent, leaf);
   if(!look_started) {
      Backend()->SetListForChange(false);
      ApiStatus st = StartLook(parent.length() > 0 ? parent.get() : ".", false,
                               Record().kind == LFTP_API_FS_CHMOD ? static_cast<unsigned>(FileInfo::MODE) : 0u);
      if(!st.ok()) {
         Stop(st);
         return false;
      }
   }
   if(!PollLook())
      return false;
   if(!look_ok) {
      Stop(look_err);
      return false;
   }
   if(!look_was_directory) {
      // A server answers the listing of a file with the file: it holds no entry of this name.
      Stop(ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such file", field));
      return false;
   }
   ApiStatus st = fs_check_listing(Backend()->Protocol(), *look_set, true);
   if(!st.ok()) {
      Stop(st);
      return false;
   }
   for(int i = 0; i < look_set->count(); i++) {
      const FileInfo &fi = *(*look_set)[i];
      if(fi.name && !strcmp(fi.name, leaf)) {
         // Such a listing may call a link a directory; chmod follows any link.
         if(look_set->HasRejectedLines()
            && (fi.TypeIs(FileInfo::DIRECTORY) || Record().kind == LFTP_API_FS_CHMOD)) {
            Stop(ApiStatus::Error(LFTP_API_ERR_REMOTE_PROTOCOL,
                                  "the listing has lines which were not understood: nothing is changed", field));
            return false;
         }
         PlanOperand(fi, false);
         return IsRunning();
      }
   }
   stage = ST_SCAN_MISSING;
   return true;
}

// The parent's listing lacks the name: "not there", or "there, and of no known type".
bool FsMutateOperation::StageScanMissing()
{
   if(!look_started) {
      ApiStatus st = StartLook(operands[operand_at]->resolved, true, 0);
      if(!st.ok()) {
         Stop(st);
         return false;
      }
   }
   if(!PollLook())
      return false;
   if(look_ok && look_set->count() > 0) {
      Stop(ApiStatus::Error(LFTP_API_ERR_REMOTE_PROTOCOL,
                            "the server does not list this path, so its type is not known", field));
   } else if(look_ok || look_err.code == LFTP_API_ERR_NOT_FOUND) {
      Stop(ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no such file", field));
   } else {
      Stop(look_err);
   }
   return false;
}

// A plain operand whose entry is known: planned, or its tree is walked.
void FsMutateOperation::PlanOperand(const FileInfo &fi, bool was_directory)
{
   const FsScanOperand &o = *operands[operand_at];
   FsScanNode node;
   node.path.set(o.typed);
   node.resolved.set(o.resolved);
   node.type = fs_entry_type(fi, Backend()->IsLocal());
   if(node.type == LFTP_API_FS_TYPE_UNKNOWN && was_directory)
      node.type = LFTP_API_FS_TYPE_DIRECTORY;
   node.has_mode = fi.Has(FileInfo::MODE);
   node.mode = node.has_mode ? static_cast<unsigned>(fi.mode & 07777) : 0;
   look_set.unset();   // fi is gone
   tick_items++;
   if(scanned_total >= Limits().max_entries || !AddCheck(node)) {
      Stop(plan_too_large());
      return;
   }
   scanned_total++;
   operand_at++;
   xstring parent, leaf;
   fs_split(node.resolved, parent, leaf);
   const bool usable = Usable(leaf);   // else not entered; StageCheck() ends the operation
   if(recursive && node.type == LFTP_API_FS_TYPE_DIRECTORY && usable) {
      StartWalk(false);
      in_matches = false;
      ApiStatus st = walk->StartDirectory(node);
      if(!st.ok()) {
         Stop(st);
         return;
      }
      stage = ST_SCAN_WALK;
      return;
   }
   PlanEntry(node, usable ? ApiStatus::Ok() : vms_name(), true);
   if(plan_cut) {
      Stop(plan_too_large());
      return;
   }
   stage = ST_SCAN_OPERAND;
}

// The limits hold for the whole operation: a walk gets what is left.
void FsMutateOperation::StartWalk(bool pattern)
{
   walk = new FsTreeScan(*Backend(), *this, -1, true);
   const long left = Limits().max_entries - scanned_total;
   walk->SetLimits(Limits().depth_cap, left > 0 ? left : 0, static_cast<long long>(sizeof(FsMutateItem)));
   walk->SetStrictListing();
   if(Record().kind == LFTP_API_FS_CHMOD)
      walk->SetNeed(FileInfo::MODE);
   walk_is_pattern = pattern;
}

bool FsMutateOperation::StageScanWalk()
{
   ApiStatus err;
   fs_poll_t r = walk->Poll(&err);
   if(r == FS_PENDING)
      return false;
   if(r == FS_FAILED) {
      Stop(err);   // an operand, or a matched directory, that cannot be scanned
      return false;
   }
   scanned_total += walk->Scanned();
   tick_scanned += walk->Scanned();
   tick_items++;
   const bool cut = walk->WasCut() || plan_cut;
   walk.unset();
   if(cut) {
      Stop(plan_too_large());
      return false;
   }
   if(walk_is_pattern) {
      if(match_count == 0) {
         Stop(pattern_error.ok() ? ApiStatus::Error(LFTP_API_ERR_NOT_FOUND, "no match for a pattern", field)
                                 : pattern_error);
         return false;
      }
      stage = ST_SCAN_MATCH;
   } else {
      stage = in_matches ? ST_SCAN_MATCH : ST_SCAN_OPERAND;
   }
   return tick_scanned < scanned_per_tick;
}

bool FsMutateOperation::StageScanMatch()
{
   if(match_at >= match_dirs.count()) {
      match_dirs.truncate();
      match_at = 0;
      operand_at++;
      stage = ST_SCAN_OPERAND;
      return true;
   }
   const FsScanNode &m = *match_dirs[match_at++];
   // A match that no request can name is an item error of its own; a walk that
   // cannot start would end the operation, and the other matches are processed.
   const ApiStatus named = Backend()->CheckAddressable(m.resolved, field);
   if(!named.ok()) {
      Failed(m, named);
      tick_items++;
      if(plan_cut) {
         Stop(plan_too_large());
         return false;
      }
      return true;
   }
   StartWalk(false);
   in_matches = true;
   ApiStatus st = walk->StartDirectory(m);
   if(!st.ok()) {
      Stop(st);
      return false;
   }
   stage = ST_SCAN_WALK;
   return true;
}

// Everything is scanned and the connection has told where it is: every operand and
// every match, as typed (and, for file:, as resolved), before the first change.
bool FsMutateOperation::StageCheck()
{
   xstring_c cwd, home;
   Backend()->GetLocation(&cwd, &home);
   for(int n = 0; n < checks_per_tick && check_at < checks.count(); n++, check_at++) {
      const Check &c = *checks[check_at];
      ApiStatus st;
      if(rules.get())
         st = rules->Check(c.typed, c.resolved, field);
      else if(Backend()->IsLocal())
         st = ApiStatus::Error(LFTP_API_ERR_INTERNAL, "no rules for a local target", field);
      else
         CheckProtect(c.typed, field, api_nz(cwd), api_nz(home), true, &st);
      if(!st.ok()) {
         Stop(st);
         return false;
      }
   }
   if(check_at < checks.count())
      return false;
   cur = 0;
   stage = ST_ITEM;
   return true;
}

} // namespace lftp_api
