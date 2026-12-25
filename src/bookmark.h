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

   // All of these give 0 or an errno value. With command_line a held lock is
   // waited for and failures are printed; without it nothing waits or is
   // printed, and EAGAIN means that another process holds the file.
   int Load(bool command_line);
   int Refresh(bool command_line);
   int Lock(int type,bool wait);
   int PreModify(bool command_line);
   int PostModify();
   int Store();
   int Change(const char *id,const char *value,bool command_line);
   void Close();
   void AutoSync() { (void)Sync(true); }
public:
   // Reads the file anew if it has changed (with bmk:auto-sync).
   int Sync(bool command_line);
   // A change which fails leaves both the file and the memory as they were.
   int Add(const char *id,const char *value,bool command_line=true) { return Change(id,value,command_line); }
   int Remove(const char *id,bool command_line=true) { return Change(id,0,command_line); }
   const char *Lookup(const char *id);
   char *Format();
   char *FormatHidePasswords();
   int UserLoad();
   int UserSave();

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
