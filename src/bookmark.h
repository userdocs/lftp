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
   time_t stamp;       // mtime and size of the file as it was last read
   long stamp_ns;
   off_t stamp_size;
   bool damaged;       // the rewrite failed after the file was touched
   const char *note;   // see FailureNote()

   // All of these give 0 or an errno value. With command_line a held lock is
   // waited for and failures are printed; without it nothing waits or is
   // printed, and EAGAIN means that another process holds the file.
   int Load(bool command_line);
   void ForgetStamp();
   int Refresh(bool command_line);
   int Lock(int type,bool wait);
   int PreModify(bool command_line);
   int PostModify();
   int Store();
   int KeepLeftover(const char *copy,const char *saved);
   void SetDamaged(const char *saved);
   void ReportWriteFailure(int err) const;
   int Change(const char *id,const char *value,bool command_line);
   void Close();
   void AutoSync() { (void)Sync(true); }
public:
   // For tests only, all called while the write lock is held: once a change has
   // read the file, and in place of fsync (for the copy and for the rewritten
   // file) and of link.
   static void (*read_for_change)();
   static int (*sync_file)(int fd);
   static int (*link_file)(const char *from,const char *to);

   // Reads the file anew if its time or size has changed (with bmk:auto-sync);
   // Add and Remove read it in any case. No call which
   // only reads leaves the file open, so none leaves it locked.
   int Sync(bool command_line);
   // A change which fails leaves both the file and the memory as they were,
   // unless the rewrite failed after the file was touched: see FailureNote().
   int Add(const char *id,const char *value,bool command_line=true) { return Change(id,value,command_line); }
   int Remove(const char *id,bool command_line=true) { return Change(id,0,command_line); }
   const char *Lookup(const char *id);
   char *Format();
   char *FormatHidePasswords();
   int UserLoad();
   int UserSave();
   // What there is to say beyond the errno text after a failed Add, Remove or
   // UserSave, or NULL: where the copy of the new text is if the file may be
   // damaged, or which copy of an earlier change stops this one. No paths.
   const char *FailureNote() const { return note; }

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
