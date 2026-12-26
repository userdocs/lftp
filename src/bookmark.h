/*
 * lftp - file transfer program
 *
 * Copyright (c) 1996-2015 by Alexander V. Lukyanov (lav@yars.free.net)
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

#ifndef BOOKMARK_H
#define BOOKMARK_H

#include <sys/types.h>
#include "keyvalue.h"

class Bookmark : public KeyValueDB
{
   xstring bm_file;
   int bm_fd;
   time_t stamp;
   bool damaged;   // see Damaged()

   // All of these give 0 or an errno value. With command_line a held lock is
   // waited for and failures are printed; without it nothing waits or is
   // printed, and EAGAIN means that another process holds the file.
   int Load(bool command_line);
   int Refresh(bool command_line);
   int Lock(int type,bool wait);
   int PreModify(bool command_line);
   int PostModify();
   int Store();
   void ReportWriteFailure(int err) const;
   int Change(const char *id,const char *value,bool command_line);
   void Close();
   void AutoSync() { (void)Sync(true); }
public:
   // For tests only, both called while the write lock is held: once a change
   // has read the file, and in place of fsync for the rewritten file.
   static void (*read_for_change)();
   static int (*sync_file)(int fd);

   // Reads the file anew if it has changed (with bmk:auto-sync). No call which
   // only reads leaves the file open, so none leaves it locked.
   int Sync(bool command_line);
   // A change which fails leaves both the file and the memory as they were,
   // unless the rewrite failed after the file was touched: see Damaged().
   int Add(const char *id,const char *value,bool command_line=true) { return Change(id,value,command_line); }
   int Remove(const char *id,bool command_line=true) { return Change(id,0,command_line); }
   const char *Lookup(const char *id);
   char *Format();
   char *FormatHidePasswords();
   int UserLoad();
   int UserSave();
   // Whether the last Add, Remove or UserSave failed so that the file may be
   // damaged. A full copy of the new text is then in "bookmarks.new" beside it.
   bool Damaged() const { return damaged; }

   Bookmark();
   ~Bookmark();

   void Rewind()
      {
	 (void)Refresh(true);
	 KeyValueDB::Rewind();
      }

   const xstring& GetFilePath() const { return bm_file; }
};

extern Bookmark lftp_bookmarks;

#endif //BOOKMARK_H
