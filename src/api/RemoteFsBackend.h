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

#ifndef API_REMOTE_FS_BACKEND_H
#define API_REMOTE_FS_BACKEND_H

#include "api/ApiStatus.h"
#include "api/FsBackend.h"
#include "FileAccess.h"
#include "GetFileInfo.h"
#include "Ref.h"
#include "SMTask.h"

namespace lftp_api {

// The backend of an FTP, HTTP, SFTP or FISH session. It owns a clone of the
// session's FileAccess (so it never refers to the session itself) and lists
// through GetFileInfo, the way "cls" does. Redirects found in a listing are not
// followed outside the session's own site (FileAccess::RestrictRedirects).
//
// Member order matters: `info` is released first. Its PrepareToDie() uses the
// session, and `ref` only points at `fa` without owning it.
class RemoteFsBackend : public FsBackend {
   enum state_t { IDLE, LISTING, READY, FAILED };

   SMTaskRef<FileAccess> fa;
   FileAccessRefS ref;
   SMTaskRef<GetFileInfo> info;
   FileAccess::Path origin;     // the clone's directory when the operation started
   state_t state;
   ApiStatus last_error;
   Ref<FileSet> result;
   bool was_dir;

   RemoteFsBackend(const RemoteFsBackend &);
   RemoteFsBackend &operator=(const RemoteFsBackend &);

public:
   // Takes ownership of `access` (a clone that no one else refers to).
   explicit RemoteFsBackend(FileAccess *access);
   ~RemoteFsBackend();

   bool IsLocal() const { return false; }
   // Nothing is looked up here: the operand goes to the server as typed, relative
   // to the clone's directory. An empty operand is ".".
   ApiStatus Resolve(const char *operand, bool follow_leaf, xstring *resolved);
   ApiStatus StartList(const char *resolved, bool itself, bool refresh, unsigned need);
   ApiStatus StartRead(const char *resolved, long long offset);
   ApiStatus StartMutation(const FsMutation &m);
   fs_poll_t Poll(ApiStatus *error);
   // Names without lftp's "./" in front of a name that starts with "~".
   FileSet *TakeList(bool *was_directory);
   int Read(char *buf, int size, bool *eof);
   void Abort();
   void GetLocation(xstring_c *cwd, xstring_c *home) const;
   // Aborts and closes the operation, and hands the connection over.
   FileAccess *TakeAccess();
};

} // namespace lftp_api

#endif // API_REMOTE_FS_BACKEND_H
