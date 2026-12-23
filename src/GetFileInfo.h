/*
 * lftp - file transfer program
 *
 * Copyright (c) 1996-2012 by Alexander V. Lukyanov (lav@yars.free.net)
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

#ifndef GETFILEINFO_H
#define GETFILEINFO_H

#include "trio.h"

#include "SMTask.h"
#include "FileAccess.h"

class GetFileInfo : public ListInfo
{
   const FileAccessRef& session;

   SMTaskRef<ListInfo> li;

   /* file or dir we're listing: */
   xstring_c dir;

   /* directory we've actually listed: */
   xstring_c path_to_prefix;

   /* directory we started in: */
   FileAccess::Path origdir;

   /* In showdir mode, we make sure the path actually exists; this is
    * the filename to look for. */
   xstring verify_fn;
   /* the resolved directory has a "/" before its last component */
   bool verify_in_dir;

   bool showdir;

   enum state_t { INITIAL, CHANGE_DIR, CHANGING_DIR, GETTING_LIST, GETTING_INFO_ARRAY, DONE } state;
   /* whether we've tried to cd to the whole dir (treating it as a dir): */
   bool tried_dir;
   /* and whether we've tried to cd to the basename (treating it as a file): */
   bool tried_file;
   /* and the last-ditch GetInfoArray */
   bool tried_info;
   /* whether we found out the file type from cache */
   bool from_cache;
   /* whether the given path was a file or directory. */
   bool was_directory;
   /* if true, prepend the appropriate relative path to the result */
   bool prepend_path;
   /* see SeeSpecial() */
   bool see_special;
   /* see MarkDoubtful() */
   bool mark_doubtful;
   bool parent_rejected;   // the name is missing in a listing with rejected lines

   xstring_c saved_error_text;
   // FileAccess::status values behind saved_error_text and the final error.
   int saved_error_code;

   FileSet get_info;

   void PrepareToDie();

   void MakeVerifyFileName();
   static const xstring& TildeName(const char *name);
   int ListErrorCode();

public:
   GetFileInfo(const FileAccessRef& a, const char *path, bool showdir);
   virtual ~GetFileInfo();

   int Do();
   const char *Status();
   bool WasDirectory() const { return was_directory; }
   void DontPrependPath() { prepend_path=false; }
   /* For the API: a name may be a special entry of the listing (FileSet::
    * GetSpecial), which the command line does not find; and the server is asked
    * for the size as well as the date, and any answer says that the name is
    * there. Before the first Do(). */
   void SeeSpecial() { see_special=true; }
   /* Do not take the name from the index of its parent directory: ask the server
    * about the name itself, as for a name the index does not hold (a directory
    * first, then a file). Only for showdir, and before the first Do(). */
   void NameFromServer() { if(showdir) tried_file=true; }
   /* FileSet::MarkDoubtful() on a listing, before an entry is picked from it.
    * For a job which changes what it finds. Before the first Do(). */
   void MarkDoubtful() { mark_doubtful=true; }
};

#endif /* GETFILEINFO_H */
