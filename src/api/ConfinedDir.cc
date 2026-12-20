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
#include "api/ConfinedDir.h"
#include "xstring.h"

#ifndef O_CLOEXEC
# define O_CLOEXEC 0
#endif
// gnulib defines a flag the system lacks as 0. Without these two a symlink
// cannot be refused, so there is no fallback.
#if !O_NOFOLLOW || !O_DIRECTORY
# error "O_NOFOLLOW and O_DIRECTORY are required: the confined walk cannot work without them"
#endif

// O_PATH is an optimisation: a descriptor that only serves as a starting point
// for *at() calls. Without it the directory is opened for reading.
#ifdef O_PATH
# define LFTP_API_O_PATHISH O_PATH
#else
# define LFTP_API_O_PATHISH O_RDONLY
#endif

namespace lftp_api {

ApiStatus fs_errno_status(int err, const char *what, const char *field)
{
   lftp_api_err_t code;
   switch(err) {
   case ENOENT:
      code = LFTP_API_ERR_NOT_FOUND;
      break;
   case EACCES:
   case EPERM:
   case EROFS:
   case ELOOP:
      code = LFTP_API_ERR_POLICY_DENIED;
      break;
   case EEXIST:
   case ENOTEMPTY:
   case EBUSY:
      code = LFTP_API_ERR_CONFLICT;
      break;
   case ENOTDIR:
   case EISDIR:
   case EINVAL:
   case ENAMETOOLONG:
      code = LFTP_API_ERR_INVALID_ARGUMENT;
      break;
   default:
      code = LFTP_API_ERR_INTERNAL;
      break;
   }
   return ApiStatus::Error(code, what, field, err);
}

int fs_open_dir_step(int parent_fd, const char *name, int access, int *err)
{
   int fd = openat(parent_fd, name, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | access);
   if(fd >= 0)
      return fd;
   *err = errno;
   // O_DIRECTORY | O_NOFOLLOW on a symlink fails with ENOTDIR on some systems
   // (and always with O_PATH), with ELOOP on others, and the name can change
   // between the failure and now: look at what is there. A link is ELOOP, and
   // so is a directory after ENOTDIR (it was a link a moment ago).
   if(*err != ENOENT) {
      struct stat st;
      if(fstatat(parent_fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0
      && (S_ISLNK(st.st_mode) || (*err == ENOTDIR && S_ISDIR(st.st_mode))))
         *err = ELOOP;
   }
   return -1;
}

ConfinedDir::ConfinedDir()
   : fd(-1)
{
}

ConfinedDir::~ConfinedDir()
{
   Close();
}

void ConfinedDir::Close()
{
   if(fd >= 0)
      close(fd);
   fd = -1;
}

int ConfinedDir::Release()
{
   int r = fd;
   fd = -1;
   return r;
}

ApiStatus ConfinedDir::Open(const ApiPolicy &policy, const char *canonical, bool for_reading)
{
   Close();
   if(!canonical || canonical[0] != '/')
      return ApiStatus::Error(LFTP_API_ERR_INVALID_ARGUMENT, "local path is not absolute", "path");

   const char *root = policy.ContainingRoot(canonical);
   if(!root)
      return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "local path is outside allowed directories", "path");

   const int last_access = for_reading ? O_RDONLY : LFTP_API_O_PATHISH;
   const int dir_flags = O_DIRECTORY | O_CLOEXEC;

   // What is left of the path below the root. The root is trusted (it was made
   // canonical when it was allowed), so it is the one place a link is not
   // refused.
   const char *p = canonical + strlen(root);
   while(*p == '/')
      p++;

   int cur = open(root, dir_flags | (*p ? LFTP_API_O_PATHISH : last_access));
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

      if(!strcmp(comp.get(), ".") || !strcmp(comp.get(), "..")) {
         close(cur);
         return ApiStatus::Error(LFTP_API_ERR_POLICY_DENIED, "parent directory traversal is not allowed", "path");
      }

      int err = 0;
      int next = fs_open_dir_step(cur, comp.get(), *p ? LFTP_API_O_PATHISH : last_access, &err);
      if(next < 0) {
         close(cur);
         if(err == ELOOP)
            return fs_errno_status(err, "a symbolic link was found in the path", "path");
         return fs_errno_status(err, "cannot open directory", "path");
      }
      close(cur);
      cur = next;
   }

   fd = cur;
   return ApiStatus::Ok();
}

} // namespace lftp_api
