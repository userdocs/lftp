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

#ifndef API_LOCAL_FS_BACKEND_H
#define API_LOCAL_FS_BACKEND_H

#include <dirent.h>
#include "api/ApiPolicy.h"
#include "api/ConfinedDir.h"
#include "api/FsBackend.h"

namespace lftp_api {

// The `file:` backend. It never uses LocalAccess, which works on path strings
// and chdir()s. Every access starts at the outermost allowed root and walks down
// with ConfinedDir, so a component swapped for a symlink after Resolve() is
// refused (POLICY_DENIED) and never followed. A listing is read at most 256
// entries per Poll(). A file is opened when the first Poll() of its StartRead()
// runs, through the same walk, with O_NOFOLLOW | O_NONBLOCK, and is read only if
// fstat() says it is a regular file (a FIFO or a directory is INVALID_ARGUMENT).
class LocalFsBackend : public FsBackend {
   enum state_t { IDLE, LIST_START, LIST_READ, READY, READ_START, READING, MUTATE, FAILED };

   const ApiPolicy &policy;
   xstring_c cwd;
   state_t state;
   xstring_c path;       // resolved path of the running listing
   bool list_itself;
   bool is_directory;
   DIR *dir;
   int read_fd;              // the file of a StartRead(), once opened
   long long read_pos;       // where the next Read() starts
   FileSet *set;
   FsMutation mut;           // the change of a StartMutation()
   ApiStatus last_error;
   // Set by SetScanLimit() for the next StartList(), then in force for that scan.
   long next_max_entries;
   long long next_max_bytes, next_overhead;
   long scan_max_entries;
   long long scan_max_bytes, scan_overhead;
   long scan_count;          // entries held
   long long scan_bytes;     // what they add up to, as SetScanLimit() counts
   bool scan_cut;            // the last listing stopped at its limit
   bool scan_cut_bytes;      // ... at the byte limit
   bool canonical_cwd;       // see RequireCanonicalCwd()

   LocalFsBackend(const LocalFsBackend &);
   LocalFsBackend &operator=(const LocalFsBackend &);

   void Reset();
   ApiStatus ResolveOperand(const char *operand, bool follow_leaf, xstring *resolved) const;
   bool ScanFull() const;
   fs_poll_t Fail(const ApiStatus &st);
   fs_poll_t OpenList();
   fs_poll_t OpenRead();
   fs_poll_t ReadEntries();
   fs_poll_t Mutate();
   ApiStatus OpenParent(const char *abs_path, ConfinedDir &parent_dir, xstring &leaf) const;
   ApiStatus MakeDirs(const char *abs_path) const;
   ApiStatus ChangeMode(int dir_fd, const char *leaf, mode_t mode) const;

public:
   LocalFsBackend(const ApiPolicy &pol, const char *session_cwd);
   ~LocalFsBackend();

   // For a directory that the caller remembered: it must still be its own canonical form.
   // CheckCwd() then refuses one that is relative, holds "." or "..", or is reached through a
   // link, and Resolve() checks it again after each resolution. A directory that is gone passes.
   void RequireCanonicalCwd() { canonical_cwd = true; }
   ApiStatus CheckCwd() const;
   bool IsLocal() const { return true; }
   ApiStatus Resolve(const char *operand, bool follow_leaf, xstring *resolved);
   ApiStatus StartList(const char *resolved, bool only_itself, bool refresh, unsigned need);
   void SetScanLimit(long max_entries, long long max_bytes, long long entry_overhead);
   bool ScanWasCut(bool *by_bytes) const;
   ApiStatus StartRead(const char *resolved, long long offset);
   ApiStatus StartMutation(const FsMutation &m);
   fs_poll_t Poll(ApiStatus *err);
   FileSet *TakeList(bool *was_directory);
   int Read(char *buf, int size, bool *eof);
   void Abort();
   // The home is what "~" expands to: $HOME when it is absolute, made canonical
   // when that works; "" when HOME is unset or not absolute.
   void GetLocation(xstring_c *cwd, xstring_c *home) const;
};

} // namespace lftp_api

#endif // API_LOCAL_FS_BACKEND_H
