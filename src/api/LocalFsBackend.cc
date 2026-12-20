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
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "api/LocalFsBackend.h"
#include "api/ConfinedDir.h"
#include "api/FsPath.h"
#include "IdNameCache.h"

#ifndef O_CLOEXEC
# define O_CLOEXEC 0
#endif
#ifndef O_DIRECTORY
# define O_DIRECTORY 0
#endif
#ifndef O_NOFOLLOW
# define O_NOFOLLOW 0
#endif

namespace lftp_api {

// Entries read per Poll(): keeps one listing from starving the event loop.
static const int entries_per_poll = 256;

static bool has_dotdot_component(const char *path)
{
   const char *p = path;
   while(*p) {
      while(*p == '/')
         p++;
      const char *end = strchr(p, '/');
      size_t len = end ? static_cast<size_t>(end - p) : strlen(p);
      if(len == 2 && p[0] == '.' && p[1] == '.')
         return true;
      p += len;
   }
   return false;
}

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

// Opens a subdirectory without following a symlink. On failure returns -1 with
// *err set; a link met under O_NOFOLLOW is ELOOP whatever the system reports.
static int open_subdir(int parent_fd, const char *name, int *err)
{
   int fd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
   if(fd >= 0)
      return fd;
   *err = errno;
   if(*err == ENOTDIR) {
      struct stat st;
      if(fstatat(parent_fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode))
         *err = ELOOP;
   }
   return -1;
}

LocalFsBackend::LocalFsBackend(const ApiPolicy &pol, const char *session_cwd)
   : policy(pol), cwd(session_cwd), state(IDLE), list_itself(false), is_directory(false), dir(0), set(0)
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
   delete set;
   set = 0;
   path.unset();
   list_itself = false;
   is_directory = false;
   last_error = ApiStatus::Ok();
   state = IDLE;
}

void LocalFsBackend::Abort()
{
   Reset();
}

void LocalFsBackend::GetLocation(xstring_c *cwd_out, xstring_c *home) const
{
   if(cwd_out)
      cwd_out->set(cwd);
   if(home)
      home->set("");
}

ApiStatus LocalFsBackend::Resolve(const char *operand, bool follow_leaf, xstring *resolved)
{
   ApiStatus st = fs_check_operand(operand, true, "path");
   if(!st.ok())
      return st;

   xstring joined;
   if(operand[0] == '/' || !cwd || !*cwd)
      joined.set(operand);
   else
      fs_join(cwd, operand, joined);
   if(has_dotdot_component(joined))
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "parent directory traversal is not allowed", "path");
   strip_trailing(joined);

   xstring parent, leaf;
   fs_split(joined, parent, leaf);
   xstring_c canon;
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
   // whole path is that root and is not a symlink.
   ApiStatus whole = policy.ValidateLocalPath(joined, &canon);
   struct stat sb;
   if(whole.ok() && policy.ContainingRoot(canon) && !strcmp(policy.ContainingRoot(canon), canon)
   && lstat(joined, &sb) == 0 && S_ISDIR(sb.st_mode)) {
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
   (void)resolved;
   (void)offset;
   Reset();
   return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "not implemented");
}

ApiStatus LocalFsBackend::StartMutation(const FsMutation &m)
{
   (void)m;
   Reset();
   return ApiStatus::Error(LFTP_API_ERR_INTERNAL, "not implemented");
}

fs_poll_t LocalFsBackend::Fail(const ApiStatus &st)
{
   if(dir)
      closedir(dir);
   dir = 0;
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
   case READY:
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
   int fd = open_subdir(pd.Fd(), leaf, &err);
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
         return Fail(fs_errno_status(errno, "cannot inspect directory entry", "path"));
      }
      set->Add(make_info(e->d_name, sb, dir_fd, e->d_name));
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
   (void)buf;
   (void)size;
   if(eof)
      *eof = false;
   return -1;
}

} // namespace lftp_api
