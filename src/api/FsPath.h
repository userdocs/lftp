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

#ifndef API_FS_PATH_H
#define API_FS_PATH_H

#include "api/ApiStatus.h"
#include "xstring.h"

namespace lftp_api {

// Pure rules for the operands and names of the filesystem operations. They look
// at text only: no file system, no network, no lftp state.

// False for an empty name, ".", "..", a name with '/', and (remote only) a name
// with a control character: FTP and FISH would pass it on as a second command.
bool fs_name_is_operable(const char *name, bool local);

// dir + "/" + name. With an empty dir the name stays as it is, except that a
// name starting with '~' becomes "./name", so that no server reads it as a
// home directory.
void fs_join(const char *dir, const char *name, xstring &out);

// The last component and the directory before it; trailing slashes are ignored.
// "a" gives parent "" and leaf "a"; "/a" gives "/" and "a"; "/" gives "/" and "".
void fs_split(const char *path, xstring &parent, xstring &leaf);

// A client operand: not empty, at most 4096 bytes, not in URL form (bm:, slot:,
// file:, scheme://), and, for a remote session, without control characters.
// '%' is an ordinary character.
ApiStatus fs_check_operand(const char *path, bool local, const char *field);

// Refuses what rm, rmdir, chmod and the source of mv must never act on: the
// root, the home directory, "~user", any ".." component, and the session's cwd
// or any ancestor of it (INVALID_ARGUMENT). `cwd` and `home` may be empty. When
// the target cannot be compared with the cwd because the home directory is not
// known (one is "~..." and the other absolute), the result is CONFLICT.
ApiStatus fs_check_mutation_target(const char *path, const char *cwd, const char *home, const char *field);

} // namespace lftp_api

#endif // API_FS_PATH_H
