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
#include "buffer.h"
#include "Ref.h"
#include "SMTask.h"

namespace lftp_api {

// The backend of an FTP, HTTP, SFTP or FISH session. It owns a clone of the
// session's FileAccess (so it never refers to the session itself) and lists
// through GetFileInfo, the way "cls" does. Redirects found in a listing are not
// followed outside the session's own site (FileAccess::RestrictRedirects).
//
// A file is read with Open(RETRIEVE) through an IOBufferFileAccess that holds at
// most 64 KiB, in the directory of its parent. Nothing from the server is
// followed: a redirect is an error (REMOTE_PROTOCOL).
//
// Member order matters: `info` and `body` are released first. Its PrepareToDie() uses the
// session, and `ref` only points at `fa` without owning it.
class RemoteFsBackend : public FsBackend {
   enum state_t { IDLE, LISTING, READY, READING, CHANGING, CHANGED, FAILED };

   SMTaskRef<FileAccess> fa;
   FileAccessRefS ref;
   SMTaskRef<GetFileInfo> info;
   SMTaskRef<IOBufferFileAccess> body;   // the file of a StartRead(); released before `fa`, like `info`
   FileAccess::Path origin;     // the clone's directory when the operation started; on HTTP never a "file"
   xstring session_cwd;         // see SessionCwd(); null when it is `origin`
   state_t state;
   ApiStatus last_error;
   Ref<FileSet> result;
   bool was_dir;
   bool name_from_server;   // see SetNameFromServer()
   bool redirected;         // see ListWasRedirected()
   bool change_next, enter_next;   // see SetListForChange()
   bool distrust;                  // of the running listing: TakeList() marks ambiguous entries

   RemoteFsBackend(const RemoteFsBackend &);
   RemoteFsBackend &operator=(const RemoteFsBackend &);

   // The error of a failed read: the buffer's text, redacted, and the session's code.
   void FailRead();

public:
   // Takes ownership of `access` (a clone that no one else refers to).
   explicit RemoteFsBackend(FileAccess *access);
   ~RemoteFsBackend();

   bool IsLocal() const { return false; }
   const char *Protocol() const { return fa->GetProto(); }
   // HTTP, HTTPS and HFTP: core sends a path that starts with "/~" without it
   // (Http::DirFile), so "/~" would be the root and "/~/x" would be "/x". A path
   // that leads there is INVALID_ARGUMENT; StartList, StartRead and StartMutation
   // ask before anything is sent.
   ApiStatus CheckAddressable(const char *path, const char *field) const;
   // Nothing is looked up here: the operand goes to the server as typed, relative
   // to the clone's directory (on HTTP, for a session opened as "http://host/dir" without
   // the final "/", the one that holds "dir"). An empty operand is ".".
   ApiStatus Resolve(const char *operand, bool follow_leaf, xstring *resolved);
   ApiStatus StartList(const char *resolved, bool itself, bool refresh, unsigned need);
   bool ListWasRedirected() const { return redirected; }
   void SetNameFromServer() { name_from_server = true; }
   void SetListForChange(bool entering) { change_next = true; enter_next = entering; }
   ApiStatus StartRead(const char *resolved, long long offset);
   // The change is one FileAccess request in the directory the operation started
   // in. A name that starts with "~" (or is in URL form) goes as "./name". The error
   // text is read before the request is closed.
   ApiStatus StartMutation(const FsMutation &m);
   fs_poll_t Poll(ApiStatus *error);
   // A listing or change without its answer, or a read that core's buffer still has room for.
   bool Busy() const;
   // Names without lftp's "./" in front of a name that starts with "~".
   FileSet *TakeList(bool *was_directory);
   int Read(char *buf, int size, bool *eof);
   void Abort();
   void GetLocation(xstring_c *cwd, xstring_c *home) const;
   // "/dir" for an HTTP session opened as "http://host/dir" without the final "/".
   const char *SessionCwd() const { return session_cwd.get(); }
   // Aborts and closes the operation, and hands the connection over.
   FileAccess *TakeAccess();
   const FileAccess *Access() const { return fa.get(); }
};

} // namespace lftp_api

#endif // API_REMOTE_FS_BACKEND_H
