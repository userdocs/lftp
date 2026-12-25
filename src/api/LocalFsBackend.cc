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
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "api/LocalFsBackend.h"
#include "api/ConfinedDir.h"
#include "api/ApiText.h"
#include "api/FsPath.h"
#include "IdNameCache.h"

namespace lftp_api {

// Entries read per Poll(): keeps one listing from starving the event loop.
static const int entries_per_poll = 256;

// What is left of a typed path after dropping trailing slashes and "/." parts.
static void strip_trailing(xstring &path)
{
   for(;;) {
      size_t len = path.length();
      const char *s = path.get();
      if((len > 1 && s[len - 1] == '/') || (len > 2 && s[len - 1] == '.' && s[len - 2] == '/'))
         path.truncate(len - 1);
      else
         return;
   }
}

// A FileInfo with every field the local file system has. Other kinds of file
// than directory, regular file and symlink get no type: the lister of lftp
// drops them, the API reports them as "other".
static FileInfo *make_info(const char *info_name, const struct stat &st, int dir_fd, const char *entry_name)
{
   FileInfo *fi = new FileInfo(info_name);
   fi->SetSize(st.st_size);
   fi->SetDate(st.st_mtime, 0);
   fi->SetMode(st.st_mode & 07777);
   fi->SetNlink(static_cast<int>(st.st_nlink));
   fi->SetUser(PasswdCache::LookupS(static_cast<int>(st.st_uid)));
   fi->SetGroup(GroupCache::LookupS(static_cast<int>(st.st_gid)));
   if(S_ISDIR(st.st_mode)) {
      fi->SetType(FileInfo::DIRECTORY);
   } else if(S_ISREG(st.st_mode)) {
      fi->SetType(FileInfo::NORMAL);
   } else if(S_ISLNK(st.st_mode)) {
      fi->SetType(FileInfo::SYMLINK);
      char target[4097];
      ssize_t n = dir_fd >= 0 ? readlinkat(dir_fd, entry_name, target, sizeof(target) - 1) : -1;
      if(n >= 0) {
         target[n] = 0;
         fi->SetSymlink(target);
      }
   }
   return fi;
}

LocalFsBackend::LocalFsBackend(const ApiPolicy &pol, const char *session_cwd)
   : policy(pol), cwd(session_cwd), state(IDLE), list_itself(false), is_directory(false), dir(0), read_fd(-1), read_pos(0), set(0),
     next_max_entries(0), next_max_bytes(0), next_overhead(0),
     scan_max_entries(0), scan_max_bytes(0), scan_overhead(0), scan_count(0), scan_bytes(0),
     scan_cut(false), scan_cut_bytes(false), canonical_cwd(false)
{
}

LocalFsBackend::~LocalFsBackend()
{
   Reset();
}

void LocalFsBackend::Reset()
{
   if(dir)
      closedir(dir);
   dir = 0;
   if(read_fd >= 0)
      close(read_fd);
   read_fd = -1;
   read_pos = 0;
   delete set;
   set = 0;
   path.unset();
   list_itself = false;
   is_directory = false;
   last_error = ApiStatus::Ok();
   scan_max_entries = 0;
   scan_max_bytes = 0;
   scan_overhead = 0;
   scan_count = 0;
   scan_bytes = 0;
   scan_cut = false;
   scan_cut_bytes = false;
   mut.path.unset();
   mut.path2.unset();
   state = IDLE;
}

void LocalFsBackend::SetScanLimit(long max_entries, long long max_bytes, long long entry_overhead)
{
   next_max_entries = max_entries > 0 ? max_entries : 0;
   next_max_bytes = max_bytes > 0 ? max_bytes : 0;
   next_overhead = entry_overhead > 0 ? entry_overhead : 0;
}

// True once the entries held are more than the limits allow: the scan stops there.
bool LocalFsBackend::ScanFull() const
{
   return (scan_max_entries > 0 && scan_count > scan_max_entries)
       || (scan_max_bytes > 0 && scan_bytes > scan_max_bytes);
}

bool LocalFsBackend::ScanWasCut(bool *by_bytes) const
{
   if(by_bytes)
      *by_bytes = scan_cut && scan_cut_bytes;
   return scan_cut;
}

void LocalFsBackend::Abort()
{
   Reset();
}

void LocalFsBackend::GetLocation(xstring_c *cwd_out, xstring_c *home) const
{
   if(cwd_out)
      cwd_out->set(cwd);
   if(home) {
      // What "~" expands to: $HOME, made canonical when that is possible.
      home->set("");
      const char *h = getenv("HOME");
      if(h && h[0] == '/') {
         char *real = realpath(h, 0);
         home->set(real ? real : h);
         free(real);
      }
   }
}

ApiStatus LocalFsBackend::CheckCwd() const
{
   if(!canonical_cwd)
      return ApiStatus::Ok();
   const ApiStatus denied = ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED,
      "the given directory is not a canonical path: it is relative or reached through a link", "cwd");
   const char *dir_text = api_nz(cwd.get());
   if(dir_text[0] != '/')
      return denied;
   bool gone = false;
   // `p` is at the "/" before each component; "/" itself has none
   for(const char *p = dir_text; p[0] && dir_text[1];) {
      const char *name = p + 1;
      const size_t len = strcspn(name, "/");
      if(len == 0 || (len <= 2 && strspn(name, ".") >= len))
         return denied;
      p = name + len;
      if(gone)
         continue;
      xstring prefix;
      prefix.nset(dir_text, static_cast<int>(p - dir_text));
      struct stat sb;
      if(lstat(prefix, &sb) != 0) {
         // only a directory that is not there is left to the operand
         if(errno != ENOENT && errno != ENOTDIR)
            return denied;
         gone = true;
      } else if(S_ISLNK(sb.st_mode)) {
         return denied;
      }
   }
   return ApiStatus::Ok();
}

ApiStatus LocalFsBackend::Resolve(const char *operand, bool follow_leaf, xstring *resolved)
{
   const ApiStatus st = ResolveOperand(operand, follow_leaf, resolved);
   // Checked after the resolution has read the directory, so that a link put in its place
   // before that is seen. What is resolved by then is walked later without following links.
   const ApiStatus given = CheckCwd();
   return given.ok() ? st : given;
}

ApiStatus LocalFsBackend::ResolveOperand(const char *operand, bool follow_leaf, xstring *resolved) const
{
   ApiStatus st = fs_check_operand(operand, true, "path");
   if(!st.ok())
      return st;

   // "~" and "~/..." through $HOME as `cd` does, "~name" and "./~" as plain
   // names, a relative operand below the session cwd (never the process cwd).
   xstring joined;
   st = api_join_local(cwd, operand, "path", joined);
   if(!st.ok())
      return st;
   if(fs_has_dotdot_component(joined))
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "parent directory traversal is not allowed", "path");
   strip_trailing(joined);

   xstring parent, leaf;
   fs_split(joined, parent, leaf);
   xstring_c canon;
   // A name of a folder stands for the folder, also inside another one: the name
   // by its text, or by the real directory above it and its last component.
   const char *folder = policy.FolderOfName(joined);
   if(!folder && policy.HasFolderNames() && leaf.length() && strcmp(leaf, ".") != 0
   && policy.ValidateLocalPath(parent, &canon).ok()) {
      xstring at;
      fs_join(canon, leaf, at);
      folder = policy.FolderOfName(at);
   }
   if(folder) {
      joined.set(folder);
      fs_split(joined, parent, leaf);
   }
   if(follow_leaf || !leaf.length() || !strcmp(leaf, ".")) {
      st = policy.ValidateLocalPath(joined, &canon);
      if(!st.ok())
         return st;
      resolved->set(canon);
      return ApiStatus::Ok();
   }

   // The last component stays as typed: a symlink there is acted on, never
   // followed. Only its parent is made canonical.
   st = policy.ValidateLocalPath(parent.length() ? parent.get() : ".", &canon);
   if(st.ok()) {
      resolved->set(canon);
      if(!resolved->ends_with("/"))
         resolved->append('/');
      resolved->append(leaf);
      return ApiStatus::Ok();
   }
   if(st.code != LFTP_API_ERR_POLICY_DENIED)
      return st;

   // An allowed root has no parent inside the roots. It is accepted when the
   // whole path names that root itself, as a directory: by its real path or by a
   // text it was added by, not by another link.
   ApiStatus whole = policy.ValidateLocalPath(joined, &canon);
   struct stat sb;
   if(whole.ok() && policy.IsAllowedDirName(joined, canon)
   && lstat(canon, &sb) == 0 && S_ISDIR(sb.st_mode)) {
      resolved->set(canon);
      return ApiStatus::Ok();
   }
   return st;
}

ApiStatus LocalFsBackend::StartList(const char *resolved, bool only_itself, bool refresh, unsigned need)
{
   (void)refresh;   // local listings are never cached
   (void)need;      // every field is always filled
   Reset();
   scan_max_entries = next_max_entries;
   scan_max_bytes = next_max_bytes;
   scan_overhead = next_overhead;
   next_max_entries = 0;
   next_max_bytes = 0;
   next_overhead = 0;
   if(!resolved || resolved[0] != '/')
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "local path is not absolute", "path");
   if(!policy.ContainingRoot(resolved))
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "local path is outside allowed directories", "path");
   // Nothing is opened yet: the path is walked again, from the root, on the
   // first Poll(), so that no earlier check can be raced.
   path.set(resolved);
   list_itself = only_itself;
   state = LIST_START;
   return ApiStatus::Ok();
}

ApiStatus LocalFsBackend::StartRead(const char *resolved, long long offset)
{
   Reset();
   if(!resolved || resolved[0] != '/')
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "local path is not absolute", "path");
   if(offset < 0)
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "offset is negative", "offset");
   if(!policy.ContainingRoot(resolved))
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "local path is outside allowed directories", "path");
   // As for a listing, nothing is opened yet: the path is walked from the root
   // on the first Poll(), so that no earlier check can be raced.
   path.set(resolved);
   read_pos = offset;
   state = READ_START;
   return ApiStatus::Ok();
}

ApiStatus LocalFsBackend::StartMutation(const FsMutation &m)
{
   Reset();
   // The change is made on the first Poll(), by *at() calls below a directory that
   // the walk from the root opened then: nothing is opened or looked at here.
   mut.kind = m.kind;
   mut.path.set(m.path);
   mut.path2.set(m.path2);
   mut.parents = m.parents;
   mut.mode = m.mode;
   const bool two = m.kind == FsMutation::RENAME || m.kind == FsMutation::HARD_LINK || m.kind == FsMutation::SYM_LINK;
   if(!api_has(m.path) || (two && !api_has(m.path2)))
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "path is empty", "path");
   // A symbolic link's target is text; every other path is where something is changed.
   if(m.kind != FsMutation::SYM_LINK && m.path[0] != '/')
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "local path is not absolute", "path");
   if(two && m.path2[0] != '/')
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "local path is not absolute", "path");
   state = MUTATE;
   return ApiStatus::Ok();
}

// The directory that holds the last component of `abs_path`, opened from the
// outermost allowed root without following a symlink. An allowed directory itself
// is never changed (a mutation needs a parent inside the root), nor is a name
// that no listing could return.
ApiStatus LocalFsBackend::OpenParent(const char *abs_path, ConfinedDir &parent_dir, xstring &leaf) const
{
   const char *root = policy.ContainingRoot(abs_path);
   if(!root)
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "local path is outside allowed directories", "path");
   for(int i = 0; i < policy.UnchangeableCount(); i++) {
      if(!strcmp(policy.UnchangeableAt(i), abs_path))
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "an allowed directory itself cannot be changed", "path");
   }
   xstring parent;
   fs_split(abs_path, parent, leaf);
   if(!fs_name_is_operable(leaf, true))
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "path has no usable last component", "path");
   return parent_dir.Open(policy, parent, false);
}

// mkdir -p: from the root down, one component at a time, never through a symlink.
// A component that is there must be a directory, and none is made where an
// allowed directory or a name of one belongs.
ApiStatus LocalFsBackend::MakeDirs(const char *abs_path) const
{
   const char *root = policy.ContainingRoot(abs_path);
   if(!root)
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "local path is outside allowed directories", "path");
   const char *p = abs_path + strlen(root);
   while(*p == '/')
      p++;
   if(!*p)
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "an allowed directory itself cannot be changed", "path");
   int cur = open(root, O_DIRECTORY | O_CLOEXEC | O_RDONLY);
   if(cur < 0)
      return fs_errno_status(errno, "cannot open allowed directory", "path");
   while(*p) {
      const char *end = strchr(p, '/');
      size_t len = end ? static_cast<size_t>(end - p) : strlen(p);
      xstring comp;
      comp.nset(p, static_cast<int>(len));
      p += len;
      while(*p == '/')
         p++;
      if(!fs_name_is_operable(comp, true)) {
         close(cur);
         return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "path has no usable name", "path");
      }
      int err = 0;
      int next = fs_open_dir_step(cur, comp, O_RDONLY, &err);
      if(next < 0 && err == ENOENT) {
         xstring made;
         made.nset(abs_path, static_cast<int>(end ? end - abs_path : strlen(abs_path)));
         for(int i = 0; i < policy.UnchangeableCount(); i++) {
            if(!strcmp(policy.UnchangeableAt(i), made)) {
               close(cur);
               return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "an allowed directory itself cannot be changed",
                                       "path");
            }
         }
         if(mkdirat(cur, comp, 0777) != 0 && errno != EEXIST) {
            int e = errno;
            close(cur);
            return fs_errno_status(e, "cannot create directory", "path");
         }
         next = fs_open_dir_step(cur, comp, O_RDONLY, &err);
      }
      close(cur);
      if(next < 0) {
         if(err == ENOTDIR)
            return ApiStatus::Error(LFTP_API_ERR_CONFLICT, "a part of the path exists and is not a directory", "path", err);
         return fs_errno_status(err, err == ELOOP ? "a symbolic link was found in the path" : "cannot open directory",
                                "path");
      }
      cur = next;
   }
   close(cur);
   return ApiStatus::Ok();
}

// fchmodat() does not change a symlink: where the system cannot refuse to follow one,
// the file is opened without following it and fchmod() is called on the descriptor.
ApiStatus LocalFsBackend::ChangeMode(int dir_fd, const char *leaf, mode_t mode) const
{
   struct stat sb;
   if(fstatat(dir_fd, leaf, &sb, AT_SYMLINK_NOFOLLOW) != 0)
      return fs_errno_status(errno, "cannot inspect path", "path");
   if(S_ISLNK(sb.st_mode))
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "the mode of a symbolic link cannot be changed", "path");
   int e;
   if(mode & 06000) {
      // The caller worked the mode out from an earlier look at the file, and a different file may
      // be here now. A setuid or setgid bit that the file does not have is never added: the file
      // is opened once, inspected, and changed by that same descriptor, with no second walk.
      int sflags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK;
#ifdef O_CLOEXEC
      sflags |= O_CLOEXEC;
#endif
      int sfd = openat(dir_fd, leaf, sflags);
      if(sfd < 0) {
         e = errno;
         if(e == ELOOP)
            return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "the mode of a symbolic link cannot be changed", "path", e);
         return fs_errno_status(e, "cannot change the mode", "path");
      }
      struct stat ssb;
      if(fstat(sfd, &ssb) != 0) {
         e = errno;
         close(sfd);
         return fs_errno_status(e, "cannot change the mode", "path");
      }
      if(S_ISLNK(ssb.st_mode)) {
         close(sfd);
         return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "the mode of a symbolic link cannot be changed", "path");
      }
      if(mode & 06000 & ~ssb.st_mode) {
         close(sfd);
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "the setuid and setgid bits cannot be set", "mode");
      }
      if(fchmod(sfd, mode) != 0) {
         e = errno;
         close(sfd);
         return fs_errno_status(e, "cannot change the mode", "path");
      }
      close(sfd);
      return ApiStatus::Ok();
   }
   if(fchmodat(dir_fd, leaf, mode, AT_SYMLINK_NOFOLLOW) == 0)
      return ApiStatus::Ok();
   e = errno;
   if(e != ENOTSUP && e != EOPNOTSUPP && e != EINVAL)
      return fs_errno_status(e, "cannot change the mode", "path");
   int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK;
#ifdef O_CLOEXEC
   flags |= O_CLOEXEC;
#endif
   int fd = openat(dir_fd, leaf, flags);
   if(fd < 0) {
      e = errno;
      if(e == ELOOP)
         return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "the mode of a symbolic link cannot be changed", "path", e);
      return fs_errno_status(e, "cannot change the mode", "path");
   }
   struct stat fsb;
   if(fstat(fd, &fsb) != 0 || S_ISLNK(fsb.st_mode) || fchmod(fd, mode) != 0) {
      e = errno;
      close(fd);
      return fs_errno_status(e, "cannot change the mode", "path");
   }
   close(fd);
   return ApiStatus::Ok();
}

fs_poll_t LocalFsBackend::Mutate()
{
   ConfinedDir pd, pd2;
   xstring leaf, leaf2;
   ApiStatus st;
   switch(mut.kind) {
   case FsMutation::MAKE_DIR:
      if(mut.parents) {
         st = MakeDirs(mut.path);
         break;
      }
      st = OpenParent(mut.path, pd, leaf);
      if(st.ok() && mkdirat(pd.Fd(), leaf, 0777) != 0)
         st = fs_errno_status(errno, "cannot create directory", "path");
      break;
   case FsMutation::REMOVE_FILE:
   case FsMutation::REMOVE_DIR: {
      st = OpenParent(mut.path, pd, leaf);
      if(!st.ok())
         break;
      struct stat sb;
      if(fstatat(pd.Fd(), leaf, &sb, AT_SYMLINK_NOFOLLOW) != 0) {
         st = fs_errno_status(errno, "cannot inspect path", "path");
         break;
      }
      // The type is read to give the caller a better word than the system's; the
      // call below never follows a symlink and fails for the wrong type anyway.
      if(mut.kind == FsMutation::REMOVE_FILE && S_ISDIR(sb.st_mode)) {
         st = ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "the path is a directory: use rmdir", "path");
      } else if(mut.kind == FsMutation::REMOVE_DIR && !S_ISDIR(sb.st_mode)) {
         st = ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "the path is not a directory", "path");
      } else if(unlinkat(pd.Fd(), leaf, mut.kind == FsMutation::REMOVE_DIR ? AT_REMOVEDIR : 0) != 0) {
         int e = errno;
         // POSIX lets a system answer a non-empty directory with EEXIST: the same conflict.
         st = fs_errno_status(e, e == ENOTEMPTY || e == EEXIST ? "the directory is not empty" : "cannot remove the path",
                              "path");
      }
      break;
   }
   case FsMutation::RENAME:
      st = OpenParent(mut.path, pd, leaf);
      if(st.ok())
         st = OpenParent(mut.path2, pd2, leaf2);
      if(st.ok() && renameat(pd.Fd(), leaf, pd2.Fd(), leaf2) != 0)
         st = fs_errno_status(errno, "cannot rename the path", "path");
      break;
   case FsMutation::HARD_LINK:
      st = OpenParent(mut.path, pd, leaf);
      if(st.ok())
         st = OpenParent(mut.path2, pd2, leaf2);
      if(st.ok() && linkat(pd.Fd(), leaf, pd2.Fd(), leaf2, 0) != 0)
         st = fs_errno_status(errno, "cannot create the link", "link_path");
      break;
   case FsMutation::SYM_LINK: {
      // The target is text that a later reader resolves from the link's directory.
      // It may not leave the allowed directories: relative without "..", or an
      // absolute path that the policy accepts.
      const char *target = mut.path;
      if(target[0] == '/') {
         st = policy.ValidateLocalPath(target);
      } else if(fs_has_dotdot_component(target)) {
         st = ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "a symbolic link may not point out of its directory", "target");
      }
      if(st.ok())
         st = OpenParent(mut.path2, pd2, leaf2);
      if(st.ok() && symlinkat(target, pd2.Fd(), leaf2) != 0)
         st = fs_errno_status(errno, "cannot create the link", "link_path");
      break;
   }
   case FsMutation::CHANGE_MODE:
      st = OpenParent(mut.path, pd, leaf);
      if(st.ok())
         st = ChangeMode(pd.Fd(), leaf, mut.mode);
      break;
   default:
      st = ApiStatus::Error(LFTP_API_ERR_INTERNAL, "unknown change");
      break;
   }
   if(!st.ok())
      return Fail(st);
   state = READY;
   return FS_READY;
}

fs_poll_t LocalFsBackend::Fail(const ApiStatus &st)
{
   if(dir)
      closedir(dir);
   dir = 0;
   if(read_fd >= 0)
      close(read_fd);
   read_fd = -1;
   delete set;
   set = 0;
   last_error = st;
   state = FAILED;
   return FS_FAILED;
}

fs_poll_t LocalFsBackend::Poll(ApiStatus *err)
{
   fs_poll_t r;
   switch(state) {
   case LIST_START:
      r = OpenList();
      break;
   case LIST_READ:
      r = ReadEntries();
      break;
   case READ_START:
      r = OpenRead();
      break;
   case MUTATE:
      r = Mutate();
      break;
   case READY:
   case READING:
      r = FS_READY;
      break;
   case FAILED:
      r = FS_FAILED;
      break;
   case IDLE:
   default:
      last_error = ApiStatus::Error(LFTP_API_ERR_INTERNAL, "no operation is running");
      r = FS_FAILED;
      break;
   }
   if(err)
      *err = (r == FS_FAILED) ? last_error : ApiStatus::Ok();
   return r;
}

fs_poll_t LocalFsBackend::OpenList()
{
   const char *root = policy.ContainingRoot(path);
   if(!root)
      return Fail(ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "local path is outside allowed directories", "path"));
   set = new FileSet;

   xstring parent, leaf;
   fs_split(path, parent, leaf);
   const bool is_root = !strcmp(root, path);

   if(is_root) {
      // The root has no parent inside the roots; its own descriptor serves.
      ConfinedDir cd;
      ApiStatus st = cd.Open(policy, path, !list_itself);
      if(!st.ok())
         return Fail(st);
      is_directory = true;
      if(list_itself) {
         struct stat sb;
         if(fstat(cd.Fd(), &sb) != 0)
            return Fail(fs_errno_status(errno, "cannot inspect directory", "path"));
         set->Add(make_info(leaf.length() ? leaf.get() : "/", sb, -1, 0));
         state = READY;
         return FS_READY;
      }
      int fd = cd.Release();
      dir = fdopendir(fd);
      if(!dir) {
         int e = errno;
         close(fd);
         return Fail(fs_errno_status(e, "cannot read directory", "path"));
      }
      state = LIST_READ;
      return ReadEntries();
   }

   if(!fs_name_is_operable(leaf, true))
      return Fail(ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "path has no usable last component", "path"));
   ConfinedDir pd;
   ApiStatus st = pd.Open(policy, parent, false);
   if(!st.ok())
      return Fail(st);
   struct stat sb;
   if(fstatat(pd.Fd(), leaf, &sb, AT_SYMLINK_NOFOLLOW) != 0)
      return Fail(fs_errno_status(errno, "cannot inspect path", "path"));

   if(list_itself || (!S_ISDIR(sb.st_mode) && !S_ISLNK(sb.st_mode))) {
      is_directory = S_ISDIR(sb.st_mode);
      set->Add(make_info(leaf, sb, pd.Fd(), leaf));
      state = READY;
      return FS_READY;
   }
   if(S_ISLNK(sb.st_mode))
      return Fail(fs_errno_status(ELOOP, "a symbolic link was found in the path", "path"));

   int err = 0;
   int fd = fs_open_dir_step(pd.Fd(), leaf, O_RDONLY, &err);
   if(fd < 0)
      return Fail(fs_errno_status(err, err == ELOOP ? "a symbolic link was found in the path" : "cannot open directory", "path"));
   is_directory = true;
   dir = fdopendir(fd);
   if(!dir) {
      int e = errno;
      close(fd);
      return Fail(fs_errno_status(e, "cannot read directory", "path"));
   }
   state = LIST_READ;
   return ReadEntries();
}

fs_poll_t LocalFsBackend::OpenRead()
{
   const char *root = policy.ContainingRoot(path);
   if(!root)
      return Fail(ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "local path is outside allowed directories", "path"));
   if(!strcmp(root, path))   // a root is a directory
      return Fail(ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "the path is not a regular file", "path"));
   xstring parent, leaf;
   fs_split(path, parent, leaf);
   if(!fs_name_is_operable(leaf, true))
      return Fail(ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "path has no usable last component", "path"));
   ConfinedDir pd;
   ApiStatus st = pd.Open(policy, parent, false);
   if(!st.ok())
      return Fail(st);
   // Never a symlink (the walk found the real file; a swap since is refused) and
   // never blocking on a FIFO: a file that is not regular is refused below.
   int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK;
#ifdef O_CLOEXEC
   flags |= O_CLOEXEC;
#endif
   int fd = openat(pd.Fd(), leaf, flags);
   if(fd < 0) {
      int e = errno;
      struct stat sb;
      // A symlink is ELOOP whatever the system reported (EMLINK, ENOTDIR, EFTYPE).
      if(e != ENOENT && fstatat(pd.Fd(), leaf, &sb, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(sb.st_mode))
         e = ELOOP;
      return Fail(fs_errno_status(e, e == ELOOP ? "a symbolic link was found in the path" : "cannot open file", "path"));
   }
   struct stat fsb;
   if(fstat(fd, &fsb) != 0) {
      int e = errno;
      close(fd);
      return Fail(fs_errno_status(e, "cannot inspect file", "path"));
   }
   if(!S_ISREG(fsb.st_mode)) {
      close(fd);
      return Fail(ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "the path is not a regular file", "path"));
   }
   read_fd = fd;
   state = READING;
   return FS_READY;
}

fs_poll_t LocalFsBackend::ReadEntries()
{
   const int dir_fd = dirfd(dir);
   if(dir_fd < 0)
      return Fail(fs_errno_status(errno, "cannot read directory", "path"));
   for(int n = 0; n < entries_per_poll; n++) {
      errno = 0;
      struct dirent *e = readdir(dir);
      if(!e) {
         if(errno != 0)
            return Fail(fs_errno_status(errno, "cannot read directory", "path"));
         closedir(dir);
         dir = 0;
         state = READY;
         return FS_READY;
      }
      if(!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
         continue;
      struct stat sb;
      if(fstatat(dir_fd, e->d_name, &sb, AT_SYMLINK_NOFOLLOW) != 0) {
         if(errno == ENOENT)   // removed since it was read
            continue;
         // Not inspectable: the name alone. One such entry must not discard the
         // rest; the reason comes from listing the entry itself.
         set->Add(new FileInfo(e->d_name));
      } else {
         set->Add(make_info(e->d_name, sb, dir_fd, e->d_name));
      }
      scan_count++;
      scan_bytes += scan_overhead + 2 * (static_cast<long long>(strlen(e->d_name)) + 1);
      if(ScanFull()) {
         // More than the caller can keep: the rest of the directory is not read.
         scan_cut = true;
         scan_cut_bytes = !(scan_max_entries > 0 && scan_count > scan_max_entries);
         closedir(dir);
         dir = 0;
         state = READY;
         return FS_READY;
      }
   }
   return FS_PENDING;
}

FileSet *LocalFsBackend::TakeList(bool *was_directory)
{
   if(was_directory)
      *was_directory = false;
   if(state != READY || !set)
      return 0;
   FileSet *result = set;
   set = 0;
   if(was_directory)
      *was_directory = is_directory;
   return result;
}

int LocalFsBackend::Read(char *buf, int size, bool *eof)
{
   if(eof)
      *eof = false;
   if(state != READING || read_fd < 0 || size <= 0) {
      if(state != FAILED) {
         last_error = ApiStatus::Error(LFTP_API_ERR_INTERNAL, "no file is open");
         state = FAILED;
      }
      return -1;
   }
   // An offset this far out is past the end of any file we are asked for, and
   // must not overflow off_t when the bytes read are added.
   if(read_pos > (1LL << 62)) {
      if(eof)
         *eof = true;
      return 0;
   }
   ssize_t n;
   do {
      n = pread(read_fd, buf, static_cast<size_t>(size), static_cast<off_t>(read_pos));
   } while(n < 0 && errno == EINTR);
   if(n < 0) {
      Fail(fs_errno_status(errno, "cannot read file", "path"));
      return -1;
   }
   if(n == 0) {
      if(eof)
         *eof = true;
      return 0;
   }
   read_pos += n;
   return static_cast<int>(n);
}

} // namespace lftp_api
