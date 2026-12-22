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
// home directory, and so does a name in URL form ("bm:x", "slot:x", "file:x"),
// so that the result is a valid operand.
void fs_join(const char *dir, const char *name, xstring &out);

// The last component and the directory before it; trailing slashes are ignored.
// "a" gives parent "" and leaf "a"; "/a" gives "/" and "a"; "/" gives "/" and "".
void fs_split(const char *path, xstring &parent, xstring &leaf);

// A client operand: not empty, at most 4096 bytes, not in URL form (bm:, slot:,
// file:, scheme://), and, for a remote session, without control characters.
// '%' is an ordinary character.
ApiStatus fs_check_operand(const char *path, bool local, const char *field);

// True when a component of the path is "..". Slashes only separate; NULL has none.
bool fs_has_dotdot_component(const char *path);

// Refuses what rm, rmdir, chmod and the source of mv must never act on: the root,
// the home directory and its parents whatever the cwd, "~user", any ".."
// component, and the session's cwd or any ancestor of it. `cwd` and `home` may be
// empty ("~" and "" in the cwd mean the home directory). The refusals (text only,
// no file system) are INVALID_ARGUMENT; CONFLICT means the target cannot be
// compared and is never accepted either.
//
// The paths are read in one of three modes, chosen once from the cwd, the home
// and the target:
//  - Windows, when any of the three has a drive ("X:", one ASCII letter) as its
//    first component, with or without a leading '/'. All three are reduced to one
//    form: '\' becomes '/', empty and "." components go, a leading '/' and the
//    drive go, trailing dots and spaces of each component go, ASCII letters are
//    lowered, bytes >= 0x80 are all equal, and the ".." scan runs again. So
//    "D:/Users/alice" is the home "C:/Users/alice" too. A relative target is
//    joined to the cwd, "~" and "~/x" to the home. A target component of only
//    dots and spaces is INVALID_ARGUMENT. CONFLICT: a ':' after the drive
//    ("a::$DATA"), "C:name", two leading separators, a short name ("ALICE~1").
//    A plain name such as "a:" is a drive too: it selects this mode and is
//    refused, also on a Unix server. "/srv/a:" works there.
//  - Unix, when the cwd starts with '/', is "~"-based or empty, and the home
//    starts with '/' or is empty. Case matters, and '\' and trailing dots and
//    spaces are ordinary characters.
//  - Unknown, anything else (for example "DISK$USER:[ALICE]"). The cwd and the
//    home as typed are refused; any other target with one of :[]<>\ is CONFLICT.
// A ".." in the cwd or the home is collapsed by text, after "~" is expanded: the
// cwd "~/.." with the home "/home/alice" is "/home". If it climbs above a base
// that is not known ("~/.." without a home, "~bob/.."), every target is CONFLICT.
// The same goes for a Windows cwd or home with a ':' after the drive or with a
// component of only dots and spaces.
// The target is refused when it is empty after reduction, or equals or is an
// ancestor of the cwd or of the home. It gives CONFLICT when its base cannot be
// compared: a "~" target while the home is not known (unless the cwd is "~"-based
// too); an absolute target (leading '/' or a drive) while the cwd is "~"-based
// with an unknown home, is "~user", or the mode is unknown; and a "~" target in
// the unknown mode. An ordinary relative name is accepted in every mode, with
// these exceptions: in the unknown mode, a name with one of :[]<>\ is CONFLICT
// only when the cwd or the home is of a form of its own (it starts with neither
// '/' nor '~'; a "~bob" base is a Unix one, and "a[1].txt" there is a plain name);
// in the Windows mode the spellings listed above are refused.
// Aliases that only the server knows (symlinks, mounts) are not seen here.
// `also` (0: none) is a second directory, for a change that acts in `cwd` while the
// session is in `also`: the target, still counted from `cwd`, may not be it or an
// ancestor of it either. In the unknown mode, when one of the two is of a form of its
// own and they differ, every target is CONFLICT.
ApiStatus fs_check_mutation_target(const char *path, const char *cwd, const char *home, const char *field,
                                   const char *also = 0);

// FTP only, after fs_check_mutation_target() accepted the target: lftp shows the
// paths of some VMS and Windows servers in Unix form, so "/ALICE" can be the home
// directory "/alice". CONFLICT for a target that equals the cwd, the home or an
// ancestor of either when case and trailing dots are ignored, for a target that
// starts with "[" or "NAME:[", and for one that cannot be reduced (a component
// of only dots). A cwd or home that is not known is not compared. `also`: as above.
ApiStatus fs_check_ftp_alias(const char *path, const char *cwd, const char *home, const char *field,
                             const char *also = 0);

// FTP only: a name that a VMS server reads as a directory specification ("[...",
// "NAME:[..."). fs_check_ftp_alias() refuses it at the start of a target and as its
// last component, which is what is sent after a CWD.
bool fs_ftp_name_is_vms(const char *name);

} // namespace lftp_api

#endif // API_FS_PATH_H
