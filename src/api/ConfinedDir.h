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

#ifndef API_CONFINED_DIR_H
#define API_CONFINED_DIR_H

#include "api/ApiPolicy.h"
#include "api/ApiStatus.h"

namespace lftp_api {

// One open directory below an allowed root, reached without following a
// symlink. Every Open() starts again at the outermost allowed root that
// contains the path and walks down one component at a time with
// openat(O_DIRECTORY | O_NOFOLLOW), so a component swapped for a symlink after
// the path was checked is refused (POLICY_DENIED) and never followed, even when
// the link points to another place inside the root.
class ConfinedDir {
   int fd;

   ConfinedDir(const ConfinedDir &);
   ConfinedDir &operator=(const ConfinedDir &);

public:
   ConfinedDir();
   ~ConfinedDir();

   // `canonical` comes from ApiPolicy::ValidateLocalPath. Closes a directory
   // that is already open. for_reading asks for a descriptor whose entries can
   // be read (fdopendir); without it the descriptor is only good for *at()
   // calls and fstat, and may be an O_PATH descriptor.
   ApiStatus Open(const ApiPolicy &policy, const char *canonical, bool for_reading);
   // -1 when nothing is open.
   int Fd() const { return fd; }
   // The caller owns the descriptor; this object is empty afterwards.
   int Release();
   void Close();
};

// errno to API status; sys_errno is always set. ENOENT is NOT_FOUND; EACCES,
// EPERM, EROFS and ELOOP (a symlink met under O_NOFOLLOW) POLICY_DENIED; EEXIST,
// ENOTEMPTY and EBUSY CONFLICT; ENOTDIR, EISDIR, EINVAL and ENAMETOOLONG
// INVALID_ARGUMENT; anything else INTERNAL.
ApiStatus fs_errno_status(int err, const char *what, const char *field);

// Opens the directory `name` below parent_fd without following a symlink:
// openat(O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | access), access being O_RDONLY
// or O_PATH. Returns the descriptor, or -1 with *err set. After any failure but
// ENOENT the name is looked at again: a symlink is ELOOP whatever the system
// reported, and so is a directory that is there after an ENOTDIR (it was a
// link when the call failed).
int fs_open_dir_step(int parent_fd, const char *name, int access, int *err);

} // namespace lftp_api

#endif // API_CONFINED_DIR_H
