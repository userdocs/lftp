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

#ifndef API_FS_BACKEND_H
#define API_FS_BACKEND_H

#include <sys/types.h>
#include "api/ApiStatus.h"
#include "FileSet.h"
#include "xstring.h"

class FileAccess;

namespace lftp_api {

enum fs_poll_t { FS_PENDING, FS_READY, FS_FAILED };

// One change to the file system, in the resolved form the backends take.
struct FsMutation {
   enum kind_t { MAKE_DIR, REMOVE_FILE, REMOVE_DIR, RENAME, HARD_LINK, SYM_LINK, CHANGE_MODE };
   kind_t kind;
   xstring_c path;    // resolved; for links the target (text as given for SYM_LINK)
   xstring_c path2;   // resolved; RENAME, HARD_LINK and SYM_LINK: the new name
   bool parents;
   bool replace;       // RENAME: a plain file at path2 may be replaced
   mode_t mode;
   FsMutation() : kind(MAKE_DIR), parents(false), replace(false), mode(0) {}
};

// What the filesystem operations need from a file system, local or remote. One
// operation at a time: a Start* call replaces whatever ran before, and Poll
// advances it a little without blocking.
class FsBackend {
   xstring_c also_protected;   // see SetAlsoProtected()
public:
   virtual ~FsBackend() {}
   virtual bool IsLocal() const = 0;
   // The protocol of the file system ("file", "ftp", "ftps", "sftp", "fish", "http", "https", "hftp").
   virtual const char *Protocol() const { return "file"; }
   // follow_leaf: reads that may act on a symlink's target. No network access.
   virtual ApiStatus Resolve(const char *operand, bool follow_leaf, xstring *resolved) = 0;
   // Not Ok for a resolved path that no request of this backend can name; the Start
   // calls refuse it with the same status. Ok by default.
   virtual ApiStatus CheckAddressable(const char * /*resolved*/, const char * /*field*/) const
   {
      return ApiStatus::Ok();
   }
   // need: FileInfo bits the caller cannot do without; the backend may ask the server for each missing one
   virtual ApiStatus StartList(const char *resolved, bool itself, bool refresh, unsigned need) = 0;
   // Bounds what the next StartList of a directory reads (0: no limit); the next
   // StartList takes the values and clears them. A backend that can stop early
   // does so once it holds max_entries + 1 entries, or once the entries it holds
   // add up to more than max_bytes, each counted as entry_overhead plus twice
   // its name with the terminator (a lower bound of what the operation charges
   // for it, so that the operation's own check still sets the truncation flag).
   // A list stopped this way holds the first entries in directory order, sorted
   // by name; the rest is never read. The overhead is passed as a number so that
   // the backend needs no service types. Does nothing by default.
   virtual void SetScanLimit(long /*max_entries*/, long long /*max_bytes*/, long long /*entry_overhead*/) {}
   // After FS_READY of a list: true when that listing stopped at its scan limit,
   // so that entries of the directory were not read. *by_bytes tells which limit
   // it was (the byte limit; else the entry limit). A directory that holds exactly
   // the entry limit is not cut. The caller must not trust its own comparison with
   // a limit it reads later: the room left may have changed since the scan began.
   // False by default (a backend that never stops early).
   virtual bool ScanWasCut(bool *by_bytes) const
   {
      if(by_bytes)
         *by_bytes = false;
      return false;
   }
   // For the next StartList() with `itself`: the answer comes from the server asking
   // about the name itself, not from the index of its parent directory, which can list a
   // directory or a redirect as a plain name (HTTP). The next StartList takes the request
   // and clears it. Does nothing by default.
   virtual void SetNameFromServer() {}
   // After a list has failed: true when the server answered with a redirect, false for
   // any other error (refused, not allowed, connection lost). False by default.
   virtual bool ListWasRedirected() const { return false; }
   // For the next StartList(), which takes the request and clears it: a change will
   // be decided from this listing. It is read from the server, never from the cache,
   // and over FTP and FISH an entry that the text of the listing is ambiguous about
   // has an unknown type: a name that is there twice as two kinds of thing; anything
   // but a link with " -> " in its name; a link without a target that has " -> " in its
   // name, and the entry named like the part before such an arrow; anything whose name
   // ends in " ->"; a directory whose name starts with a space.
   // `entering`: the change goes into this directory on the word of an earlier
   // listing, so over FISH the server is asked first and a symbolic link is not
   // listed (the listing is then empty, without "."). Does nothing by default.
   virtual void SetListForChange(bool /*entering*/) {}
   // A regular file from `offset` on. Poll() gives FS_READY once the file is open
   // (and refused or missing otherwise); Read() then delivers its bytes. A local
   // backend opens and checks the file on the first Poll(); a remote one asks
   // the server at once and learns of an error while reading. Never follows a
   // redirect or a symlink below the root.
   virtual ApiStatus StartRead(const char *resolved, long long offset) = 0;
   // Starts one change; Poll() then tells when it is done (FS_READY) or why it
   // failed. Whether the target may be changed was decided before: nothing here
   // protects the working or home directory. A local backend still refuses what
   // lies outside the allowed directories, the allowed directories themselves, and
   // follows no symlink. For FsMutation::MAKE_DIR with parents the backend creates
   // the missing parents (the remote backends leave that to the caller unless the
   // protocol does it, see Protocol()).
   virtual ApiStatus StartMutation(const FsMutation &m) = 0;
   virtual fs_poll_t Poll(ApiStatus *error) = 0;
   // True while a request is on its way and no answer has arrived: it goes on by itself,
   // without Poll() or Read(). False when the answer waits to be taken, and when nothing
   // moves until the next call here (a local backend does everything inside its calls).
   virtual bool Busy() const { return false; }
   // After FS_READY of a list: the caller owns the set (0 when there is none).
   // Names are raw, without lftp's "./". *was_directory tells whether the listed
   // path itself is a directory (a symlink is not one when listed as itself).
   // A FileInfo with neither TYPE nor MODE is an entry that could not be
   // inspected: only its name is known. The reason (the errno) comes from listing
   // that path with `itself`. A FIFO, socket or device has no TYPE: a local one
   // has a MODE, a remote one has FileInfo::special set. HasRejectedLines() of the
   // set tells that an FTP listing had lines which its parser rejected, also when
   // it came from the cache: names may be missing and an entry may be forged, so
   // nothing is to be removed or changed on its word.
   virtual FileSet *TakeList(bool *was_directory) = 0;
   // Bytes copied to buf (at most size); 0 with *eof false means "nothing yet", 0
   // with *eof true the end of the file. -1: the read failed, and Poll() says why.
   virtual int Read(char *buf, int size, bool *eof) = 0;
   virtual void Abort() = 0;
   // Current cwd and home; home is "" while unknown.
   virtual void GetLocation(xstring_c *cwd, xstring_c *home) const = 0;
   // The directory the session itself has, when GetLocation() gives another one that
   // relative paths are read from (HTTP); no change may remove or move it either. 0: none.
   virtual const char *SessionCwd() const { return 0; }
   // The session's own directory, when the operation was given another one to act in: no
   // change may remove or move it either. 0: none.
   void SetAlsoProtected(const char *dir) { also_protected.set(dir); }
   const char *AlsoProtected() const { return also_protected.get(); }
   // Aborts and hands the connection to the caller, who owns it; 0 for backends without one.
   virtual FileAccess *TakeAccess() { return 0; }
   // The object that has the connection, for a reader of its state; 0 for backends without one.
   virtual const FileAccess *Access() const { return 0; }
};

} // namespace lftp_api

#endif // API_FS_BACKEND_H
