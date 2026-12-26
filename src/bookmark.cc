/*
 * lftp - file transfer program
 *
 * Copyright (c) 1996-2013 by Alexander V. Lukyanov (lav@yars.free.net)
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

#include <config.h>
#include "bookmark.h"
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <stddef.h>
#include <errno.h>
#include "trio.h"
#include "ResMgr.h"
#include "misc.h"
#include "url.h"

#define super KeyValueDB

Bookmark lftp_bookmarks;
void (*Bookmark::read_for_change)();
int (*Bookmark::sync_file)(int)=fsync;
int (*Bookmark::link_file)(const char *,const char *)=link;

ResDecl res_auto_sync("bmk:auto-sync","yes",ResMgr::BoolValidate,ResMgr::NoClosure);

Bookmark::Bookmark()
{
   const char *home=get_lftp_data_dir();
   if(home)
      bm_file.vset(home,"/bookmarks",NULL);
   bm_fd=-1;
   ForgetStamp();
   damaged=false;
   note=0;
}

Bookmark::~Bookmark()
{
   Close();
}

int Bookmark::Lock(int type,bool wait)
{
   if(KeyValueDB::Lock(bm_fd,type,wait)!=-1)
      return 0;
   if(!wait && (errno==EACCES || E_RETRY(errno)))
      return EAGAIN;
   return errno;
}

void Bookmark::ForgetStamp()
{
   stamp=(time_t)-1;
   stamp_ns=0;
   stamp_size=-1;
}

static long mtime_ns(const struct stat &st)
{
#if defined HAVE_STRUCT_STAT_ST_ATIM_TV_NSEC
   return st.st_mtim.tv_nsec;
#elif defined HAVE_STRUCT_STAT_ST_ATIMESPEC_TV_NSEC
   return st.st_mtimespec.tv_nsec;
#else
   (void)st;
   return 0;
#endif
}

// For reading alone: a change reads the file in any case, as two writes can
// leave the same time and size.
int Bookmark::Refresh(bool command_line)
{
   if(!bm_file)
      return 0;
   struct stat st;
   if((bm_fd==-1 ? stat(bm_file,&st) : fstat(bm_fd,&st)) == -1)
      return (errno==ENOENT || errno==ENOTDIR) ? 0 : errno;
   if(st.st_mtime==stamp && mtime_ns(st)==stamp_ns && st.st_size==stamp_size)
      return 0;
   return Load(command_line);
}

// A file which is opened here, to be read alone, is closed again on every way
// out, as an open one keeps its lock. PreModify opens the file for a change
// before, and keeps it.
int Bookmark::Load(bool command_line)
{
   if(!bm_file)
   {
      super::Empty();
      return 0;
   }
   const bool only_reading=(bm_fd==-1);
   if(only_reading)
   {
      bm_fd=open(bm_file,O_RDONLY);
      if(bm_fd==-1)
      {
	 if(errno!=ENOENT && errno!=ENOTDIR)
	    return errno;
	 super::Empty();
	 ForgetStamp();
	 return 0;
      }
      fcntl(bm_fd,F_SETFD,FD_CLOEXEC);
      int err=Lock(F_RDLCK,command_line);
      if(err)
      {
	 if(!command_line)
	 {
	    Close();
	    return err;
	 }
	 fprintf(stderr,"%s: lock for reading failed, trying to read anyway\n",bm_file.get());
      }
   }
   int err=0;
   struct stat st;
   if(fstat(bm_fd,&st)==-1 || lseek(bm_fd,0,SEEK_SET)==-1 || ReadFrom(bm_fd,true)==-1)
      err=errno;
   else
   {
      stamp=st.st_mtime;
      stamp_ns=mtime_ns(st);
      stamp_size=st.st_size;
   }
   if(only_reading)
      Close();
   return err;
}

// Opens and locks the file for a change, and reads what it holds now.
int Bookmark::PreModify(bool command_line)
{
   Close();
   bm_fd=open(bm_file,O_RDWR|O_CREAT,0600);
   if(bm_fd==-1)
      return errno;
   fcntl(bm_fd,F_SETFD,FD_CLOEXEC);
   int err=Lock(F_WRLCK,command_line);
   if(err)
   {
      if(command_line)
      {
	 fprintf(stderr,"%s: lock for writing failed\n",bm_file.get());
	 err=EAGAIN;	// reported
      }
   }
   else
      err=Load(command_line);
   if(!err && read_for_change)
      read_for_change();
   if(err)
      Close();
   return err;
}

static int write_all(int fd,const char *data,size_t len)
{
   while(len>0)
   {
      ssize_t n=write(fd,data,len);
      if(n<0 && errno==EINTR)
	 continue;
      if(n<=0)
	 return n<0 ? errno : ENOSPC;
      data+=n;
      len-=n;
   }
   return 0;
}

// Puts what was written on the disk. EINVAL and ENOTSUP: there is no such call
// here.
static int put_on_disk(int fd)
{
   while(Bookmark::sync_file(fd)==-1)
   {
      if(errno!=EINTR)
	 return (errno==EINVAL || errno==ENOTSUP) ? 0 : errno;
   }
   return 0;
}

// A copy which an earlier change left behind may be the only good one, so it is
// not deleted but moved to "bookmarks.saved", and never over what is there
// under that name: then nothing is changed, as it is not known which of the two
// is good. link() cannot put one file over another, with or without the lock
// (which some file systems do not have). One file under both names, as a
// process leaves it which is stopped between link() and unlink(), needs only
// the first name removed. What is no regular file of ours is left alone.
int Bookmark::KeepLeftover(const char *copy,const char *saved)
{
   struct stat st;
   if(lstat(copy,&st)==-1)
      return errno==ENOENT ? 0 : errno;
   if(!S_ISREG(st.st_mode) || st.st_uid!=geteuid())
   {
      note="bookmarks.new beside the bookmark file is in the way and may be a good copy: look at it first, then move it away";
      return EEXIST;
   }
   if(link_file(copy,saved)==0)
      return unlink(copy)==-1 ? errno : 0;
   const bool name_taken=(errno==EEXIST);
   struct stat other;
   if(lstat(saved,&other)==0)
   {
      if(other.st_dev==st.st_dev && other.st_ino==st.st_ino)
	 return unlink(copy)==-1 ? errno : 0;
   }
   else if(!name_taken)
   {
      // there are no hard links here: looking first is as good as the lock
      if(errno!=ENOENT)
	 return errno;
      return rename(copy,saved)==-1 ? errno : 0;
   }
   note="bookmarks.new and bookmarks.saved are both there beside the bookmark file: move one of the two away or remove it (a good copy is brought back by moving it over bookmarks)";
   return EEXIST;
}

// The rewrite failed after the file was touched: the copy stays, and the note
// says where it is.
void Bookmark::SetDamaged(const char *saved)
{
   struct stat st;
   damaged=true;
   note=lstat(saved,&st)==0
      ? "the bookmark file may be damaged, a full copy is in bookmarks.new beside it; bookmarks.saved is there too: move one of the two away or remove it (a good copy is brought back by moving it over bookmarks), till then changes are refused"
      : "the bookmark file may be damaged, a full copy is in bookmarks.new beside it (bookmarks.saved after the next change); moving it over bookmarks brings it back";
}

// Writes the memory into the locked file. The file cannot be replaced by a new
// one, as the lock is on the old one, so it is rewritten in place. The new text
// is first written completely beside it: that shows that there is room, and it
// stays there if the file itself may have been damaged.
int Bookmark::Store()
{
   xstring text;
   FormatFile(text);
   const size_t len=text.length();
   struct stat st;
   if(fstat(bm_fd,&st)==-1)
      return errno;
   if(!S_ISREG(st.st_mode))   // a link to /dev/null, say: nothing to keep
      return write_all(bm_fd,text.get(),len);

   const xstring_c copy(xstring::cat(bm_file.get(),".new",NULL));
   const xstring_c saved(xstring::cat(bm_file.get(),".saved",NULL));
   int err=KeepLeftover(copy,saved);   // only done while the lock is held
   if(err)
      return err;
   int fd=open(copy,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600);
   if(fd==-1)
      return errno;
   err=write_all(fd,text.get(),len);
   // on the disk before the file is touched
   if(!err)
      err=put_on_disk(fd);
   if(close(fd)==-1 && !err)
      err=errno;
   if(err)
   {
      (void)unlink(copy);
      return err;
   }

   const size_t old_len=st.st_size;
   if(len>old_len)
   {
      // what makes the file longer goes first: if that fails, cut it off again
      if(lseek(bm_fd,old_len,SEEK_SET)==-1)
	 err=errno;
      else
	 err=write_all(bm_fd,text.get()+old_len,len-old_len);
      if(err)
      {
	 if(ftruncate(bm_fd,old_len)==0)
	    (void)unlink(copy);
	 else
	    SetDamaged(saved);
	 return err;
      }
   }
   // from here on a failure can leave old and new text mixed
   if(lseek(bm_fd,0,SEEK_SET)==-1)
      err=errno;
   else
      err=write_all(bm_fd,text.get(),len<old_len ? len : old_len);
   if(!err && ftruncate(bm_fd,len)==-1)
      err=errno;
   // The copy goes only when the new text is on the disk, as some file systems
   // report a full disk or a lost server late.
   if(!err)
      err=put_on_disk(bm_fd);
   if(err)
   {
      SetDamaged(saved);
      return err;
   }
   (void)unlink(copy);
   return 0;
}

void Bookmark::ReportWriteFailure(int err) const
{
   fprintf(stderr,"%s: writing failed: %s%s%s\n",
      damaged ? basename_ptr(bm_file.get()) : bm_file.get(),strerror(err),
      note ? "; " : "",note ? note : "");
}

int Bookmark::PostModify()
{
   int err=Store();
   if(close(bm_fd)==-1 && !err)
      err=errno;
   bm_fd=-1;
   return err;
}

int Bookmark::Change(const char *id,const char *value,bool command_line)
{
   // copies: reading the file again replaces the pairs
   const xstring_c name(id);
   // blanks only would give a line with a name and no value: as empty
   const char *first=value ? value+strspn(value," \t") : 0;
   const xstring_c new_value(first && (!*first || *first=='\n') ? "\"\"" : value);
   const bool sync=bm_file && ResMgr::QueryBool("bmk:auto-sync",0);
   damaged=false;
   note=0;

   int err=sync ? PreModify(command_line) : 0;
   if(!err)
   {
      const char *v=KeyValueDB::Lookup(name);
      const bool had=(v!=0);
      const xstring_c old_value(v);
      if(value)
	 super::Add(name,new_value);
      else
	 super::Remove(name);
      if(sync)
	 err=PostModify();
      if(err)
      {
	 if(had)
	    super::Add(name,old_value);
	 else
	    super::Remove(name);
      }
   }
   // EAGAIN of a file left untouched has been reported by PreModify
   if(err && (note || err!=EAGAIN) && command_line)
      ReportWriteFailure(err);
   return err;
}

int Bookmark::UserLoad()
{
   return Load(true);
}

int Bookmark::UserSave()
{
   if(!bm_file)
      return 0;
   Close();
   damaged=false;
   note=0;
   int err=0;
   bm_fd=open(bm_file,O_RDWR|O_CREAT,0600);
   if(bm_fd==-1)
      err=errno;
   else
   {
      fcntl(bm_fd,F_SETFD,FD_CLOEXEC);
      if(Lock(F_WRLCK,true))
      {
	 fprintf(stderr,"%s: lock for writing failed\n",bm_file.get());
	 Close();
	 return EAGAIN;
      }
      err=PostModify();
   }
   if(err)
      ReportWriteFailure(err);
   return err;
}

void Bookmark::Close()
{
   if(bm_fd!=-1)
   {
      close(bm_fd);
      bm_fd=-1;
   }
}

int Bookmark::Sync(bool command_line)
{
   if(!ResMgr::QueryBool("bmk:auto-sync",0))
      return 0;
   return Refresh(command_line);
}

const char *Bookmark::Lookup(const char *key)
{
   AutoSync();
   return super::Lookup(key);
}

#if 0
void Bookmark::List()
{
   Refresh(true);
   Close();
   super::Write(dup(0));
}
#endif

char *Bookmark::Format()
{
   AutoSync();
   return super::Format();
}

char *Bookmark::FormatHidePasswords()
{
   AutoSync();
   return super::Format(url::hide_password);
}
